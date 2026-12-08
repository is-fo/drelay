// ============================================================================
//  Gate1Probe.cpp -- the Gate 1 torture harness.
//
//  WHY THIS EXISTS
//  ---------------
//  N1Probe answers "which native API is called per frame, from where".  Gate 1
//  asks a different question: if OUR code is on the stack *inside a native
//  transition* at 56 Hz, can the AOT collector start and finish a collection
//  without killing the process?  N1 deliberately never touches game state, so it
//  cannot answer that; this DLL can.
//
//  It is a second DLL on purpose (GATE1-GC-ROUTE.md §6.1): the mechanism is copied
//  from N1Probe -- walk the main module's import table by hand, rewrite one 8-byte
//  IAT slot, log return addresses as RVAs, snapshot windowed rates, restore every
//  slot on unload -- because that mechanism is proved and must not be re-invented.
//  What is new is the *body*: it runs once per frame at the configured frame site,
//  and it observes a pluggable "collection predicate" across the call:
//
//      counter on entry -> call the real QueryPerformanceCounter -> counter on exit
//
//  If the counter moved, a collection started or finished while our frame was on
//  the stack, and the call is counted as `callsWithCollectionInFlight`.  That is
//  the actual Gate 1 question, not "did the process survive".
//
//  PREDICATE MODES (ini `predicate`)
//  ---------------------------------
//    none     always 0.  Sanity: reproduces N1Probe's counting exactly.
//    callinframe
//             every `callinframe_every`th matching frame call, the detour body --
//             which runs on a thread the runtime already knows, inside the QPC
//             P/Invoke -- calls `collectrva` as void(*)(void).  The predicate
//             counter moves before and after the call, so the frame that forced
//             the collection is itself counted with a collection in flight.  This
//             is the mode F8 says is the only safe forcing form; `collectrva=0`
//             disables the call and leaves pure observation.  The call is guarded
//             by __try/__except; a fault is recorded and printed, never swallowed.
//             `callinframe_start` skips that many matching frames before the first
//             collection, so forcing can wait until the process has warmed up: the
//             2026-11-10 live runs called it on frame 6, seconds into startup, and
//             the collection never returned (GATE1 §F12).
//    call     a worker thread calls a configured function RVA (`collectrva`) every
//             `collectms` ms, bumping the predicate counter around the call.
//             **MEASURED-UNSAFE for the real collector**: an injected worker thread
//             has no runtime Thread/GC state, so RhpCollect deadlocks in
//             Thread::WaitForGC (hook/work/gc-route/rhpcall/memo.md).  Kept for
//             self-test/history only; the log prints a loud one-time warning.
//    suspend  hook SuspendThread in the same IAT and count a successful suspension
//             of a thread that is not the caller.  **This is the default**, because
//             the game image imports SuspendThread/ResumeThread/GetThreadContext
//             (KERNEL32 IAT 0x16e27b0 / 0x16e2660 / 0x16e27c0) and imports no ETW
//             write entry point at all.  Those three are also counted per window:
//             together they tell "a suspension happened" from "a stack was walked".
//             If the main module does not import it, the log says
//             `predicate=suspend unavailable: not imported` and falls back to none.
//    collectioncount
//             read the collector's own gen0 count from memory -- a 32-bit load from
//             `dynamic_data_table[0].collection_count` at `countrva` -- instead of
//             calling the getter.  Calling RhpCollect/CollectionCount from the
//             detour is what hung the game (F13); a load cannot.  Each window's
//             `collections` is the counter's delta, and the same value is the
//             in-flight epoch.  A wrong/unreadable RVA says so and falls back to
//             none.  This is the operator runner's default; 5.8.4 countrva =
//             0x5821a58 (F14).
//
//  EXTENSION POINT: an ETW-derived predicate goes where PredicateStart/End below
//  are, driven by the same g_epoch counter; nothing else in the hot path changes.
//
//  VARIANTS (ini `variant`, OFF by default)
//  ----------------------------------------
//    alloc     malloc + touch + free inside the detour.
//    callback  call a configured harmless AOT function RVA from inside the detour
//              (default 0x15eaaa0, the QPC P/Invoke wrapper -- a six-instruction
//              pure wrapper).  This is the expected-to-fail variant.
//
//  HOT PATH DISCIPLINE: no allocation (except variant=alloc), no locks, no file
//  I/O, no calls into the game (except variant=callback by design).  The writer
//  thread owns every string and every write.
//
//  CONFIG: <dll dir>\drelay-gate1.ini, one `key = value` per line, `#`/`;` comments.
//  Environment DRELAY_GATE1_<KEY> overrides each key.  Default log path is beside
//  the DLL; DRELAY_GATE1_LOG overrides (as N1Probe does).
// ============================================================================

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <intrin.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_SITES        512
#define SITE_BUCKETS     1024
#define SITE_PRINT_MAX   8
#define FRAME_BAND_MIN   15.0
#define FRAME_BAND_MAX   300.0

// ---------------------------------------------------------------------------
//  Watched imports.  ABI: the enum value indexes g_anchors; append only.
// ---------------------------------------------------------------------------
enum { A_QPC = 0, A_SUSPEND, A_RESUME, A_GETCTX, A_COUNT };
enum { P_NONE = 0, P_CALL, P_SUSPEND, P_CALLINFRAME, P_COUNT };
enum { V_NONE = 0, V_ALLOC, V_CALLBACK };

typedef struct
{
    const char* module;
    const char* symbol;
    const char* label;
    void*       replacement;
    void*       original;
    void**      slot;
    void*       saved;
} Anchor;

typedef struct
{
    unsigned long long rva;
    long long          hits;
} Site;

static Anchor g_anchors[A_COUNT] =
{
    { "KERNEL32.dll", "QueryPerformanceCounter", "qpc",     0, 0, 0, 0 },
    { "KERNEL32.dll", "SuspendThread",           "suspend", 0, 0, 0, 0 },
    // The suspension triple.  Together these distinguish "a suspension happened"
    // from "a stack was actually walked": the collector suspends a thread, then
    // reads its context before walking it.  All three are imported by the game
    // image (KERNEL32 IAT 0x16e27b0 / 0x16e2660 / 0x16e27c0).
    { "KERNEL32.dll", "ResumeThread",            "resume",  0, 0, 0, 0 },
    { "KERNEL32.dll", "GetThreadContext",        "getctx",  0, 0, 0, 0 },
};

// ---------------------------------------------------------------------------
//  State.  Everything the hot path touches is preallocated.
// ---------------------------------------------------------------------------
static volatile LONG   g_running = 0;
static HANDLE          g_writer = NULL;
static HANDLE          g_collector = NULL;
static HANDLE          g_log = INVALID_HANDLE_VALUE;
static HMODULE         g_main = NULL;
static unsigned long long g_base = 0;
static volatile LONG   g_done = 0;
static double          g_qpf = 1.0;

static LONG            g_predMode = P_NONE;
static LONG            g_variant = V_NONE;
static char            g_predName[48] = "none";
static char            g_variantName[32] = "none";
static int             g_frameModeFunction = 0;   // 0 exact RVA, 1 [rva, rva+size)
static unsigned long long g_frameRva   = 0x90476e;
static unsigned long long g_frameRva2  = 0x8ac07e;
static unsigned long long g_frameFnSize = 0x40;
static unsigned long long g_collectRva = 0;
static unsigned long long g_collectMs  = 1000;
static unsigned long long g_callEvery  = 650;   // callinframe: matching frames per collection
static unsigned long long g_callStart  = 0;     // callinframe: matching frames to skip first
static unsigned long long g_windowMs   = 5000;
static unsigned long long g_callbackRva = 0x15eaaa0;

static volatile LONG64 g_calls = 0;
static volatile LONG64 g_callsInFlight = 0;
static volatile LONG64 g_collections = 0;
static volatile LONG64 g_epoch = 0;          // bumped at start AND end of a collection
static volatile LONG64 g_qpcHits = 0;
static volatile LONG64 g_resumes = 0;
static volatile LONG64 g_getctx = 0;
static volatile LONG64 g_unrecorded = 0;
// predicate=collectioncount: the collector's own gen0 count, read from memory.
// A CALL into CollectionCount is what wedged the game (F13); the getter is a load,
// so the probe performs the load itself and never enters the GC.
static unsigned long long g_countRva = 0;
//  Server GC (the 5.9.0 client: System.GC.Server=true) keeps no count in the WKS
//  static dynamic_data_table: the value is behind g_heaps[0].  These three make
//  that read possible without a call into the GC:
//      p = *(u64*)(base + countptrrva);          // the g_heaps array
//      p = *(u64*)p            (countderefs=1)   // heap 0
//      value = *(u32*)(p + countoffset)          // heap0 + gen*0xA8 + 0x628
static unsigned long long g_countPtrRva = 0;
static unsigned long long g_countOffset = 0;
static unsigned long         g_countDerefs = 0;
static volatile LONG64 g_countLast = -1;      // writer: previous absolute reading
static volatile LONG64 g_countValue = -1;     // writer: absolute reading, for the log
static volatile LONG64 g_maxGapTicks = 0;
static volatile LONG64 g_inframeCalls = 0;      // cumulative: matching frames seen
static volatile LONG64 g_collectAttempts = 0;   // cumulative: in-frame collect calls
static volatile LONG64 g_collectFaults = 0;     // cumulative: guarded calls that faulted
static volatile LONG64 g_collectSkipped = 0;    // calls not made after a fault
static volatile LONG   g_faulted = 0;
static volatile LONG64 g_faultAddr = 0;
static volatile LONG   g_faultCode = 0;
static LONG64          g_lastEntryTick = 0;
static volatile LONG   g_haveLastEntry = 0;
static volatile LONG   g_frameThreadId = 0;   // the thread the frame detour runs on
static volatile LONG   g_stallLogged = 0;     // one stack dump per stall
static volatile LONG   g_collectActive = 0;   // a forced collect is on the stack right now

static Site g_sites[MAX_SITES];
static volatile LONG g_used = 0;
static volatile LONG g_bucket[SITE_BUCKETS];   // holds site index + 1; 0 = empty

// ---------------------------------------------------------------------------
//  Site table (copied from N1Probe: the ordering/cap defects it fixed are the
//  reason this is not the naive version).
// ---------------------------------------------------------------------------
static unsigned int SiteHash(unsigned long long rva)
{
    unsigned int h = (unsigned int)(rva ^ (rva >> 32));
    h ^= h >> 15;
    h *= 0x2c1b3c6dU;
    h ^= h >> 12;
    h *= 0x297a2d39U;
    h ^= h >> 15;
    return h % SITE_BUCKETS;
}

static void Note(unsigned long long rva)
{
    unsigned int b = SiteHash(rva);
    unsigned int probe;

    for (probe = 0; probe < SITE_BUCKETS; probe++)
    {
        unsigned int at = b + probe;
        LONG v;
        LONG idx;

        if (at >= SITE_BUCKETS) at -= SITE_BUCKETS;
        v = g_bucket[at];
        if (v == 0)
        {
            LONG slot = InterlockedIncrement(&g_used) - 1;
            if (slot < 0 || slot >= MAX_SITES)
            {
                InterlockedIncrement64(&g_unrecorded);
                return;
            }
            g_sites[slot].rva  = rva;
            g_sites[slot].hits = 1;
            if (InterlockedCompareExchange(&g_bucket[at], slot + 1, 0) != 0)
                InterlockedIncrement64(&g_unrecorded);
            return;
        }
        idx = v - 1;
        if (idx >= 0 && idx < MAX_SITES && g_sites[idx].rva == rva)
        {
            InterlockedIncrement64(&g_sites[idx].hits);
            return;
        }
    }
    InterlockedIncrement64(&g_unrecorded);
}

// ---------------------------------------------------------------------------
//  Predicate.  This is the ONLY route-specific part; an ETW-derived predicate
//  replaces these two calls and the epoch bookkeeping stays as it is.
// ---------------------------------------------------------------------------
static void PredicateBegin(void)
{
    InterlockedIncrement64(&g_epoch);
    InterlockedIncrement64(&g_collections);
}

static void PredicateEnd(void)
{
    InterlockedIncrement64(&g_epoch);
}

// ---------------------------------------------------------------------------
//  predicate=collectioncount.  The AOT collector keeps its per-generation
//  collection count in `dynamic_data_table`; GCHeap::CollectionCount(gen, false)
//  is a single 32-bit load from `table + gen*0xA8 + 0x58` (reference 10.0.13
//  disassembly: 0x5efac in gcapp.exe, and the identical body at the game's
//  0x16420d0).  This predicate performs that load instead of calling the getter,
//  because calling into the GC from the detour is what deadlocked (F13).
//
//  Returns -1 if no RVA is configured or the read faults; the caller treats a
//  faulted pair as "no movement" rather than inventing a collection.
// ---------------------------------------------------------------------------
static LONG64 ReadCollectionCount(void)
{
    LONG value;
    if (!g_countRva && !g_countPtrRva) return -1;
    __try
    {
        if (g_countPtrRva)
        {
            // Server GC: the count is behind a pointer table, not in a static cell.
            ULONG_PTR p = *(volatile ULONG_PTR*)(ULONG_PTR)(g_base + g_countPtrRva);
            for (unsigned long i = 0; i < g_countDerefs; i++)
                p = *(volatile ULONG_PTR*)p;
            value = *(volatile LONG*)(p + (ULONG_PTR)g_countOffset);
        }
        else
        {
            value = *(volatile LONG*)(ULONG_PTR)(g_base + g_countRva);
        }
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return -1;
    }
    return (LONG64)value;
}

static LONG64 PredicateEpoch(void)
{
    if (g_predMode == P_COUNT) return ReadCollectionCount();
    return g_epoch;
}

// The in-frame forcing call.  It runs on the frame thread (a thread the runtime
// knows), inside the QPC detour.  No allocation, no C++ objects, nothing that can
// throw; SEH turns a bad address into a recorded fault instead of a silent death.
// A faulted call is not retried: one fault is evidence, a storm would hide it.
//
// `RhpCollect` is NOT `void(void)` in practice: its prologue reads ecx (generation),
// edx (mode) and r8d (blocking) before it reaches the heap (reference disassembly
// 0x56460: mov ebp,ecx / mov esi,edx / mov ebx,r8d).  Leftover registers after the
// QPC call would make the collection's generation nondeterministic, so the call
// passes the same triple the runtime's own GC.Collect wrapper passes: (0, 2, 1).
typedef void (*FnCollect)(int generation, int mode, int blocking);

__declspec(noinline) static void CallCollectInFrame(void)
{
    FnCollect fn = (FnCollect)(g_base + g_collectRva);

    InterlockedIncrement64(&g_collectAttempts);
    InterlockedIncrement(&g_collectActive);
    PredicateBegin();
    __try
    {
        fn(0, 2, 1);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        InterlockedExchange64(&g_faultAddr, (LONG64)(g_base + g_collectRva));
        InterlockedExchange(&g_faultCode, (LONG)GetExceptionCode());
        InterlockedIncrement64(&g_collectFaults);
        InterlockedExchange(&g_faulted, 1);
    }
    PredicateEnd();
    InterlockedDecrement(&g_collectActive);
}

// ---------------------------------------------------------------------------
//  Trampolines.
// ---------------------------------------------------------------------------
typedef BOOL  (WINAPI *FnQpc)(LARGE_INTEGER*);
typedef DWORD (WINAPI *FnSuspend)(HANDLE);
typedef BOOL  (WINAPI *FnGetCtx)(HANDLE, LPCONTEXT);

static void DoVariant(void)
{
    if (g_variant == V_ALLOC)
    {
        volatile char* p = (volatile char*)malloc(64);
        int i;
        if (!p) return;
        for (i = 0; i < 64; i++) p[i] = (char)i;
        (void)p[0];
        free((void*)p);
    }
    else if (g_variant == V_CALLBACK)
    {
        LARGE_INTEGER scratch;
        scratch.QuadPart = 0;
        // The workbench documents 0x15eaaa0 as a six-instruction pure wrapper for
        // QueryPerformanceCounter; a local scratch value makes it harmless.
        ((BOOL (WINAPI*)(LARGE_INTEGER*))(g_base + g_callbackRva))(&scratch);
    }
}

extern "C" BOOL WINAPI Gate1_Qpc(LARGE_INTEGER* out)
{
    static LONG64 gapScratch;   // never read; keeps the compiler honest about order
    FnQpc  orig = (FnQpc)g_anchors[A_QPC].original;
    void*  ret  = _ReturnAddress();
    unsigned long long rva = 0;
    int    isFrame;
    LARGE_INTEGER now;
    BOOL   ok;

    (void)gapScratch;
    if (g_base && (unsigned long long)ret > g_base)
        rva = (unsigned long long)ret - g_base;

    InterlockedIncrement64(&g_qpcHits);
    Note(rva);

    isFrame = (rva == g_frameRva) || (rva == g_frameRva2) ||
              (g_frameModeFunction && rva >= g_frameRva &&
               rva < g_frameRva + g_frameFnSize);
    if (!isFrame)
        return orig(out);

    {
        LONG64 e0 = PredicateEpoch();
        LONG64 c0 = g_collections;
        LONG64 e1, c1;

        ok = orig(out);
        now = *out;              // the tick this frame just measured
        DoVariant();

        // In-frame forcing: our own frame thread asks for the collection.  The
        // counter is bumped before and after the callee, so this very call is
        // observed as `callsWithCollectionInFlight` (e1/c1 below differ).
        if (g_predMode == P_CALLINFRAME && g_collectRva)
        {
            /* the frame thread: updated every frame, so a stall dump names the thread
               that is actually inside the collect, not a startup thread that was first */
            InterlockedExchange(&g_frameThreadId, (LONG)GetCurrentThreadId());
            LONG64 n = InterlockedIncrement64(&g_inframeCalls);
            if (!g_faulted && g_callEvery && n > (LONG64)g_callStart &&
                (unsigned long long)n % g_callEvery == 0)
                CallCollectInFrame();
            else if (g_faulted)
                InterlockedIncrement64(&g_collectSkipped);
        }

        e1 = PredicateEpoch();
        c1 = g_collections;

        InterlockedIncrement64(&g_calls);
        InterlockedExchange(&g_stallLogged, 0);
        if (e1 != e0 || c1 != c0)
        {
            // A failed count read is not movement.  The suspend/epoch counter can
            // never be negative, so this only guards predicate=collectioncount.
            if (!(g_predMode == P_COUNT && (e0 < 0 || e1 < 0)))
                InterlockedIncrement64(&g_callsInFlight);
        }

        if (ok)
        {
            if (g_haveLastEntry)
            {
                LONG64 gap = now.QuadPart - g_lastEntryTick;
                if (gap > g_maxGapTicks)
                    g_maxGapTicks = gap;
            }
            g_lastEntryTick = now.QuadPart;
            g_haveLastEntry = 1;
        }
    }
    return ok;
}

extern "C" DWORD WINAPI Gate1_Suspend(HANDLE thread)
{
    FnSuspend orig = (FnSuspend)g_anchors[A_SUSPEND].original;
    DWORD r;
    DWORD tid;

    r = orig(thread);
    if (r != 0xFFFFFFFFu)
    {
        tid = GetThreadId(thread);
        // Only a *different* thread being suspended is a collection predicate;
        // suspending ourselves would otherwise count every frame.  Two epoch bumps
        // bracket the suspension: the collector freezes us, so a frozen body cannot
        // observe the middle -- what it can observe is the counter moving.
        if (tid != 0 && tid != GetCurrentThreadId())
        {
            InterlockedIncrement64(&g_epoch);
            InterlockedIncrement64(&g_collections);
        }
    }
    return r;
}

extern "C" DWORD WINAPI Gate1_Resume(HANDLE thread)
{
    FnSuspend orig = (FnSuspend)g_anchors[A_RESUME].original;
    DWORD r = orig(thread);
    if (r != 0xFFFFFFFFu)
    {
        InterlockedIncrement64(&g_epoch);   // the suspended thread is runnable again
        InterlockedIncrement64(&g_resumes);
    }
    return r;
}

// Context reads are not a predicate event, only evidence that the collector walked
// a stack rather than merely suspending a thread.  Counted, never acted on.
extern "C" BOOL WINAPI Gate1_GetCtx(HANDLE thread, LPCONTEXT ctx)
{
    FnGetCtx orig = (FnGetCtx)g_anchors[A_GETCTX].original;
    InterlockedIncrement64(&g_getctx);
    return orig(thread, ctx);
}

// ---------------------------------------------------------------------------
//  IAT rewriting (hand-walk, copied from N1Probe; restore on unload).
// ---------------------------------------------------------------------------
static void HookModuleIat(HMODULE module)
{
    BYTE* base = (BYTE*)module;
    IMAGE_DOS_HEADER* dos = (IMAGE_DOS_HEADER*)base;
    IMAGE_NT_HEADERS* nt;
    IMAGE_DATA_DIRECTORY* dir;
    IMAGE_IMPORT_DESCRIPTOR* desc;
    int i;
    DWORD oldProtect;

    if (!dos || dos->e_magic != IMAGE_DOS_SIGNATURE) return;
    nt = (IMAGE_NT_HEADERS*)(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return;
    dir = &nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!dir->VirtualAddress) return;

    for (desc = (IMAGE_IMPORT_DESCRIPTOR*)(base + dir->VirtualAddress);
         desc->Name; desc++)
    {
        const char* dll = (const char*)(base + desc->Name);
        IMAGE_THUNK_DATA* thunk = (IMAGE_THUNK_DATA*)(base + (desc->OriginalFirstThunk
                                                              ? desc->OriginalFirstThunk
                                                              : desc->FirstThunk));
        IMAGE_THUNK_DATA* iat = (IMAGE_THUNK_DATA*)(base + desc->FirstThunk);

        for (; thunk->u1.AddressOfData; thunk++, iat++)
        {
            const char* symbol;

            if (thunk->u1.Ordinal & IMAGE_ORDINAL_FLAG) continue;
            symbol = (const char*)(base + thunk->u1.AddressOfData) + 2;   // skip hint

            for (i = 0; i < A_COUNT; i++)
            {
                if (g_anchors[i].slot) continue;
                if (_stricmp(dll, g_anchors[i].module) != 0) continue;
                if (strcmp(symbol, g_anchors[i].symbol) != 0) continue;

                g_anchors[i].original = (void*)iat->u1.Function;
                if (!g_anchors[i].original) continue;
                if (VirtualProtect(iat, sizeof(void*), PAGE_READWRITE, &oldProtect))
                {
                    g_anchors[i].slot  = (void**)iat;
                    g_anchors[i].saved = (void*)iat->u1.Function;
                    iat->u1.Function   = (ULONGLONG)g_anchors[i].replacement;
                    VirtualProtect(iat, sizeof(void*), oldProtect, &oldProtect);
                }
            }
        }
    }
}

static void UnhookAll(void)
{
    int i;
    for (i = 0; i < A_COUNT; i++)
    {
        DWORD oldProtect;
        if (!g_anchors[i].slot) continue;
        if (VirtualProtect(g_anchors[i].slot, sizeof(void*), PAGE_READWRITE, &oldProtect))
        {
            *g_anchors[i].slot = g_anchors[i].saved;
            VirtualProtect(g_anchors[i].slot, sizeof(void*), oldProtect, &oldProtect);
        }
        g_anchors[i].slot = NULL;
    }
}

// ---------------------------------------------------------------------------
//  Writer (off the hot path).
// ---------------------------------------------------------------------------
static void WriteLiteral(const char* s)
{
    DWORD written = 0;
    WriteFile(g_log, s, (DWORD)strlen(s), &written, NULL);   // unbuffered: flushed
}

static int IsFrameBand(double rate)
{
    return rate >= FRAME_BAND_MIN && rate <= FRAME_BAND_MAX;
}

static int IsDuplicateSite(LONG j)
{
    LONG i;
    if (g_sites[j].rva == 0) return 1;
    for (i = 0; i < j; i++)
        if (g_sites[i].rva == g_sites[j].rva) return 1;
    return 0;
}

// Frame-band sites first, then the hottest of the rest (N1Probe's fix: in a busy
// process the first eight registered sites are initialisation code, and the frame
// site is registered later or hidden by the span helper).
static void WriteSites(double interval)
{
    LONG n = g_used;
    LONG chosen[SITE_PRINT_MAX];
    LONG printed = 0;
    LONG j, k;

    if (n > MAX_SITES) n = MAX_SITES;

    for (j = 0; j < n && printed < SITE_PRINT_MAX; j++)
    {
        char line[256];
        double rate;
        if (IsDuplicateSite(j)) continue;
        rate = interval > 0 ? (double)g_sites[j].hits / interval : 0.0;
        if (!IsFrameBand(rate)) continue;
        _snprintf_s(line, sizeof line, _TRUNCATE,
                    "    site 0x%llx  hits=%lld\n", g_sites[j].rva, g_sites[j].hits);
        WriteLiteral(line);
        chosen[printed++] = j;
    }

    for (k = printed; k < SITE_PRINT_MAX; k++)
    {
        LONG best = -1;
        LONGLONG bestHits = -1;
        LONG c;

        for (j = 0; j < n; j++)
        {
            LONGLONG hits;
            double rate;
            int taken = 0;

            if (g_sites[j].rva == 0) continue;
            if (IsDuplicateSite(j)) continue;
            for (c = 0; c < printed; c++)
                if (chosen[c] == j) { taken = 1; break; }
            if (taken) continue;
            rate = interval > 0 ? (double)g_sites[j].hits / interval : 0.0;
            if (IsFrameBand(rate)) continue;
            hits = g_sites[j].hits;
            if (hits > bestHits) { bestHits = hits; best = j; }
        }
        if (best < 0) break;
        {
            char line[256];
            _snprintf_s(line, sizeof line, _TRUNCATE,
                        "    site 0x%llx  hits=%lld\n", g_sites[best].rva, g_sites[best].hits);
            WriteLiteral(line);
        }
        chosen[printed++] = best;
    }
}

static void Snapshot(double elapsed, double interval)
{
    char line[512];
    LONGLONG calls = g_calls;
    LONGLONG inflight = g_callsInFlight;
    LONGLONG collections = g_collections;
    LONGLONG suspensions = g_collections;   // the suspend hook's own count; in
                                            // collectioncount mode it is a separate
                                            // channel, not the printed delta
    LONGLONG countValue = -1;
    LONGLONG qpc = g_qpcHits;
    LONGLONG resumes = g_resumes;
    LONGLONG getctx = g_getctx;
    LONG     maxGap = (LONG)g_maxGapTicks;
    double   gapMs = g_qpf > 0 ? (double)maxGap * 1000.0 / g_qpf : 0.0;
    LONG     j;

    // predicate=collectioncount: the delta is read at the window boundary, not
    // accumulated in the detour.  The counter is monotonic and shared, so a delta
    // over the window is the number of gen0 collections, independent of how many
    // frames ran.  A failed read leaves the previous reading in place.
    if (g_predMode == P_COUNT)
    {
        LONG64 v = ReadCollectionCount();
        countValue = v;
        if (v >= 0 && g_countLast >= 0)
            collections = v - g_countLast;
        else
            collections = 0;
        if (v >= 0)
        {
            g_countLast = v;
            g_countValue = v;
        }
    }

    _snprintf_s(line, sizeof line, _TRUNCATE,
                "== t=%.1fs (interval %.1fs) ==\n", elapsed, interval);
    WriteLiteral(line);
    _snprintf_s(line, sizeof line, _TRUNCATE,
                "predicate=%s variant=%s frame=0x%llx framemode=%s\n",
                g_predName, g_variantName, g_frameRva,
                g_frameModeFunction ? "function" : "exact");
    WriteLiteral(line);
    _snprintf_s(line, sizeof line, _TRUNCATE,
                "calls=%lld callsWithCollectionInFlight=%lld collections=%lld\n",
                calls, inflight, collections);
    WriteLiteral(line);
    if (g_predMode == P_COUNT)
    {
        if (g_countPtrRva)
            _snprintf_s(line, sizeof line, _TRUNCATE,
                        "collectioncount value=%lld ptrrva=0x%llx derefs=%lu offset=0x%llx\n",
                        countValue, g_countPtrRva, g_countDerefs, g_countOffset);
        else
            _snprintf_s(line, sizeof line, _TRUNCATE,
                        "collectioncount value=%lld rva=0x%llx\n",
                        countValue, g_countRva);
        WriteLiteral(line);
    }
    _snprintf_s(line, sizeof line, _TRUNCATE,
                "inframe calls=%lld every=%llu attempted=%lld faults=%lld skipped=%lld\n",
                (LONGLONG)g_inframeCalls, g_callEvery,
                (LONGLONG)g_collectAttempts, (LONGLONG)g_collectFaults,
                (LONGLONG)g_collectSkipped);
    WriteLiteral(line);
    if (g_faulted)
    {
        _snprintf_s(line, sizeof line, _TRUNCATE,
                    "FAULT in-frame collect call at 0x%llx code=0x%lx\n",
                    (unsigned long long)g_faultAddr, (unsigned long)g_faultCode);        WriteLiteral(line);
    }
    _snprintf_s(line, sizeof line, _TRUNCATE,
                "suspensions=%lld resumes=%lld getcontext=%lld\n",
                suspensions, resumes, getctx);
    WriteLiteral(line);
    _snprintf_s(line, sizeof line, _TRUNCATE,
                "qpc hits=%lld rate=%.1f/s sites=%ld unrecorded=%lld\n",
                qpc, interval > 0 ? (double)qpc / interval : 0.0,
                (long)(g_used > MAX_SITES ? MAX_SITES : g_used), g_unrecorded);
    WriteLiteral(line);
    WriteSites(interval);
    _snprintf_s(line, sizeof line, _TRUNCATE,
                "gap max=%ld ticks (%.3f ms)\n\n", maxGap, gapMs);
    WriteLiteral(line);

    // Per-window counters.  The site table is never reset (a slot is claimed once),
    // only its hits, so the next window still knows a site that went quiet.
    InterlockedExchange64(&g_calls, 0);
    InterlockedExchange64(&g_callsInFlight, 0);
    InterlockedExchange64(&g_collections, 0);
    InterlockedExchange64(&g_qpcHits, 0);
    InterlockedExchange64(&g_resumes, 0);
    InterlockedExchange64(&g_getctx, 0);
    InterlockedExchange64(&g_unrecorded, 0);
    InterlockedExchange64(&g_maxGapTicks, 0);
    for (j = 0; j < g_used && j < MAX_SITES; j++) g_sites[j].hits = 0;
}

// ---------------------------------------------------------------------------
//  A forced collect that never returns leaves no fault and no crash: the frame
//  thread simply stops.  That is what the first two live runs did (2026-11-10).
//  When the writer sees a collect that has been outstanding for two seconds, it
//  suspends the frame thread, walks its stack with the image's .pdata, and writes
//  the return addresses as RVAs -- so the wedge is diagnosable from the log alone.
// ---------------------------------------------------------------------------
static bool ReadU64(ULONG_PTR addr, unsigned long long* out)
{
    __try { *out = *(unsigned long long*)addr; return true; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

static void DumpStalledFrameThread(unsigned long long now)
{
    DWORD tid = (DWORD)g_frameThreadId;
    HANDLE thread;
    CONTEXT ctx;
    char line[256];
    int i;

    if (!tid || !g_haveLastEntry) return;
    if (InterlockedCompareExchange(&g_collectActive, 0, 0) == 0) return;   // no collect outstanding
    if (now - (unsigned long long)g_lastEntryTick < 20000000ULL) return;   // < 2 s
    if (InterlockedExchange(&g_stallLogged, 1)) return;

    thread = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION,
                        FALSE, tid);
    if (!thread)
    {
        WriteLiteral("stall: forced collect outstanding, frame thread gone (OpenThread failed)\n");
        return;
    }
    if (SuspendThread(thread) == (DWORD)-1)
    {
        CloseHandle(thread);
        WriteLiteral("stall: forced collect outstanding, SuspendThread failed\n");
        return;
    }
    ZeroMemory(&ctx, sizeof ctx);
    ctx.ContextFlags = CONTEXT_FULL;
    if (!GetThreadContext(thread, &ctx))
    {
        ResumeThread(thread);
        CloseHandle(thread);
        WriteLiteral("stall: forced collect outstanding, GetThreadContext failed\n");
        return;
    }

    _snprintf_s(line, sizeof line, _TRUNCATE,
                "stall: forced collect outstanding >2s; frame thread %lu parked. stack (game RVAs):\n",
                (unsigned long)tid);
    WriteLiteral(line);
    for (i = 0; i < 12; i++)
    {
        unsigned long long rip = (unsigned long long)ctx.Rip;
        unsigned long long rsp = (unsigned long long)ctx.Rsp;
        DWORD64 imageBase = 0;
        PRUNTIME_FUNCTION fn = RtlLookupFunctionEntry(rip, &imageBase, NULL);

        _snprintf_s(line, sizeof line, _TRUNCATE, "  #%-2d rva=0x%llx%s\n", i,
                    rip >= g_base ? rip - g_base : rip,
                    fn ? "" : "  (leaf)");
        WriteLiteral(line);

        if (!fn)
        {
            unsigned long long ret = 0;
            if (!ReadU64((ULONG_PTR)rsp, &ret) || !ret) break;
            ctx.Rip = ret;
            ctx.Rsp = rsp + 8;
        }
        else
        {
            PVOID handlerData = NULL;
            DWORD64 establisher = 0;
            RtlVirtualUnwind(UNW_FLAG_NHANDLER, imageBase, rip, fn, &ctx,
                             &handlerData, &establisher,
                             (PKNONVOLATILE_CONTEXT_POINTERS)NULL);
        }
        if (!ctx.Rip) break;
    }

    ResumeThread(thread);
    CloseHandle(thread);
}

static DWORD WINAPI WriterThread(LPVOID param)
{
    LARGE_INTEGER now, freq;
    unsigned long long started, last;
    unsigned long long limit = (unsigned long long)(ULONG_PTR)param;
    char  header[1024];

    (void)param;
    QueryPerformanceFrequency(&freq);
    g_qpf = (double)freq.QuadPart;

    g_main = GetModuleHandleA(NULL);
    g_base = (unsigned long long)g_main;

    HookModuleIat(g_main);

    // Predicate fallbacks are decided after the hook attempt, so the log can say
    // what actually happened rather than what was asked for.
    if (g_predMode == P_SUSPEND && !g_anchors[A_SUSPEND].slot)
    {
        g_predMode = P_NONE;
        strcpy_s(g_predName, sizeof g_predName, "none");
        WriteLiteral("predicate=suspend unavailable: not imported\n");
    }

    // predicate=collectioncount: take the baseline before the first window.  A
    // configured RVA that cannot be read is a configuration error, not a quiet
    // zero, so it falls back to none and says so.
    if (g_predMode == P_COUNT)
    {
        if (ReadCollectionCount() < 0)
        {
            g_predMode = P_NONE;
            strcpy_s(g_predName, sizeof g_predName, "none");
            if (g_countPtrRva)
                _snprintf_s(header, sizeof header, _TRUNCATE,
                            "predicate=collectioncount unavailable: ptrrva=0x%llx "
                            "(derefs=%lu offset=0x%llx) is not readable\n",
                            g_countPtrRva, g_countDerefs, g_countOffset);
            else
                _snprintf_s(header, sizeof header, _TRUNCATE,
                            "predicate=collectioncount unavailable: countrva=0x%llx is not readable\n",
                            g_countRva);
            WriteLiteral(header);
        }
        else
        {
            g_countLast = ReadCollectionCount();
            g_countValue = g_countLast;
        }
    }

    _snprintf_s(header, sizeof header, _TRUNCATE,
                "drelay gate1 torture harness\n"
                "  pid=%lu base=0x%llx clock=%.0f Hz\n"
                "  predicate=%s variant=%s frameriva=0x%llx frameriva2=0x%llx framemode=%s\n"
                "  qpc hooked=%s\n"
                "  suspend hooked=%s resume hooked=%s getcontext hooked=%s\n"
                "  collectrva=0x%llx collectms=%llu callinframe_every=%llu callinframe_start=%llu callbackrva=0x%llx\n"
                "  window=%.1fs limit=%llus\n\n",
                (unsigned long)GetCurrentProcessId(), g_base, g_qpf,
                g_predName, g_variantName, g_frameRva, g_frameRva2,
                g_frameModeFunction ? "function" : "exact",
                g_anchors[A_QPC].slot ? "yes" : "NO",
                g_anchors[A_SUSPEND].slot ? "yes" : "no",
                g_anchors[A_RESUME].slot ? "yes" : "no",
                g_anchors[A_GETCTX].slot ? "yes" : "no",
                g_collectRva, g_collectMs, g_callEvery, g_callStart, g_callbackRva,
                (double)g_windowMs / 1000.0, limit);
    WriteLiteral(header);
    if (g_predMode == P_COUNT)
    {
        if (g_countPtrRva)
            _snprintf_s(header, sizeof header, _TRUNCATE,
                        "  counter=server gc: ptrrva=0x%llx derefs=%lu offset=0x%llx "
                        "value=%lld (behind g_heaps[0]; no call into the GC)\n",
                        g_countPtrRva, g_countDerefs, g_countOffset, g_countValue);
        else
            _snprintf_s(header, sizeof header, _TRUNCATE,
                        "  countrva=0x%llx value=%lld (loaded from the collector's table; "
                        "no call into the GC)\n", g_countRva, g_countValue);
        WriteLiteral(header);
    }

    QueryPerformanceCounter(&now);
    started = (unsigned long long)now.QuadPart;
    last = started;

    for (;;)
    {
        double elapsed, interval;
        Sleep((DWORD)g_windowMs);
        QueryPerformanceCounter(&now);
        elapsed = ((double)((unsigned long long)now.QuadPart - started)) / g_qpf;
        interval = ((double)((unsigned long long)now.QuadPart - last)) / g_qpf;
        last = (unsigned long long)now.QuadPart;
        Snapshot(elapsed, interval);
        if (g_predMode == P_CALLINFRAME)
            DumpStalledFrameThread((unsigned long long)now.QuadPart);
        if (limit && elapsed >= (double)limit) break;
        if (!g_running) break;
    }

    // One final window: covers the calls between the last timed snapshot and
    // unload, so the log's per-window sums equal the run totals exactly (the
    // self-test uses this to assert the in-frame call count).
    {
        double elapsed, interval;
        QueryPerformanceCounter(&now);
        elapsed = ((double)((unsigned long long)now.QuadPart - started)) / g_qpf;
        interval = ((double)((unsigned long long)now.QuadPart - last)) / g_qpf;
        last = (unsigned long long)now.QuadPart;
        Snapshot(elapsed, interval);
    }

    UnhookAll();
    WriteLiteral("== harness finished, every slot restored ==\n");
    g_running = 0;
    InterlockedExchange(&g_done, 1);
    return 0;
}

// ---------------------------------------------------------------------------
//  The route-B forcing thread: call the configured RVA every `collectms` ms.
//  collectms=0 means "as fast as possible" (used by the self-test, where a fast
//  harmless call is the only way to catch a frame mid-collection deterministically).
// ---------------------------------------------------------------------------
static DWORD WINAPI CollectorThread(LPVOID param)
{
    void (*fn)(void) = (void (*)(void))(g_base + g_collectRva);
    (void)param;

    for (;;)
    {
        if (!g_running) break;
        PredicateBegin();
        fn();
        PredicateEnd();
        if (g_collectMs) Sleep((DWORD)g_collectMs);
    }
    return 0;
}

// ---------------------------------------------------------------------------
//  Entry points, config, ini (same precedence as N1Probe: env > ini > default).
// ---------------------------------------------------------------------------
static void Start(void);

static bool DllDirectory(char* out, size_t outSize)
{
    char self[MAX_PATH];
    char* slash;
    HMODULE selfModule = NULL;

    if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                            GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            (LPCSTR)&Start, &selfModule) || !selfModule)
        return false;
    if (GetModuleFileNameA(selfModule, self, sizeof self) == 0)
        return false;
    slash = strrchr(self, '\\');
    if (slash) *(slash + 1) = 0; else self[0] = 0;
    strcpy_s(out, outSize, self);
    return true;
}

static bool IniGet(const char* iniPath, const char* key, char* out, size_t outSize)
{
    char line[512];
    FILE* f = NULL;
    size_t keyLen = strlen(key);

    if (fopen_s(&f, iniPath, "r") != 0 || !f) return false;
    while (fgets(line, sizeof line, f))
    {
        char* p = line;
        char* eq;
        while (*p == ' ' || *p == '\t') p++;
        if (*p == '#' || *p == ';' || *p == '\0') continue;
        eq = strchr(p, '=');
        if (!eq) continue;
        while (eq > p && (eq[-1] == ' ' || eq[-1] == '\t')) eq--;
        if ((size_t)(eq - p) != keyLen || _strnicmp(p, key, keyLen) != 0) continue;
        eq = strchr(p, '=') + 1;
        while (*eq == ' ' || *eq == '\t') eq++;
        {
            size_t n = strlen(eq);
            while (n && (eq[n - 1] == '\r' || eq[n - 1] == '\n' ||
                         eq[n - 1] == ' ' || eq[n - 1] == '\t')) n--;
            if (n >= outSize) n = outSize - 1;
            memcpy(out, eq, n);
            out[n] = 0;
            fclose(f);
            return true;
        }
    }
    fclose(f);
    return false;
}

static void CfgStr(const char* ini, const char* key, const char* env,
                   char* out, size_t outSize, const char* def)
{
    if (GetEnvironmentVariableA(env, out, (DWORD)outSize) > 0 && out[0]) return;
    if (IniGet(ini, key, out, outSize) && out[0]) return;
    strcpy_s(out, outSize, def);
}

static unsigned long long CfgU64(const char* ini, const char* key, const char* env,
                                 unsigned long long def)
{
    char v[64];
    CfgStr(ini, key, env, v, sizeof v, "");
    if (!v[0]) return def;
    return _strtoui64(v, NULL, 0);
}

static void Start(void)
{
    char dir[MAX_PATH];
    char ini[MAX_PATH + 32];
    char path[MAX_PATH * 2];
    char value[128];
    unsigned long long seconds;

    g_anchors[A_QPC].replacement     = (void*)&Gate1_Qpc;
    g_anchors[A_SUSPEND].replacement = (void*)&Gate1_Suspend;
    g_anchors[A_RESUME].replacement  = (void*)&Gate1_Resume;
    g_anchors[A_GETCTX].replacement  = (void*)&Gate1_GetCtx;

    if (!DllDirectory(dir, sizeof dir)) return;
    _snprintf_s(ini, sizeof ini, _TRUNCATE, "%sdrelay-gate1.ini", dir);

    path[0] = 0;
    if (GetEnvironmentVariableA("DRELAY_GATE1_LOG", path, sizeof path) == 0 ||
        path[0] == '\0')
    {
        if (!IniGet(ini, "log", path, sizeof path) || path[0] == '\0')
            _snprintf_s(path, sizeof path, _TRUNCATE, "%sdrelay-gate1.log", dir);
    }
    g_log = CreateFileA(path, GENERIC_WRITE, FILE_SHARE_READ, NULL,
                        CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (g_log == INVALID_HANDLE_VALUE) return;

    g_frameRva        = CfgU64(ini, "frameriva",  "DRELAY_GATE1_FRAMERIVA",  0x90476e);
    g_frameRva2       = CfgU64(ini, "frameriva2", "DRELAY_GATE1_FRAMERIVA2", 0x8ac07e);
    g_frameFnSize     = CfgU64(ini, "framefnsize","DRELAY_GATE1_FRAMEFNSIZE", 0x40);
    g_collectRva      = CfgU64(ini, "collectrva", "DRELAY_GATE1_COLLECTRVA", 0);
    g_collectMs       = CfgU64(ini, "collectms",  "DRELAY_GATE1_COLLECTMS",  1000);
    g_callEvery       = CfgU64(ini, "callinframe_every",
                               "DRELAY_GATE1_CALLINFRAME_EVERY", 650);
    if (!g_callEvery) g_callEvery = 1;   // never divide by zero; 0 would be meaningless
    g_callStart       = CfgU64(ini, "callinframe_start",
                               "DRELAY_GATE1_CALLINFRAME_START", 0);
    g_callbackRva     = CfgU64(ini, "callbackrva","DRELAY_GATE1_CALLBACKRVA",0x15eaaa0);
    // The gen0 collection counter for the build under test.  It is a build value
    // like collectrva; 0 means predicate=collectioncount cannot be selected.
    g_countRva        = CfgU64(ini, "countrva",   "DRELAY_GATE1_COUNTRVA",   0);
    // Server GC: `dynamic_data_table` is a per-heap member, so the static WKS cells
    // read zero on a server-GC client (System.GC.Server=true).  The getter loads
    // `g_heaps` (a static pointer), then `g_heaps[0]`, then heap0+gen*0xA8+0x628.
    // countptrrva + countderefs + countoffset reproduce exactly that, with no call.
    g_countPtrRva     = CfgU64(ini, "countptrrva","DRELAY_GATE1_COUNTPTRRVA", 0);
    g_countOffset     = CfgU64(ini, "countoffset","DRELAY_GATE1_COUNTOFFSET", 0);
    g_countDerefs     = (unsigned long)CfgU64(ini, "countderefs","DRELAY_GATE1_COUNTDEREFS", 0);
    g_windowMs        = CfgU64(ini, "window",     "DRELAY_GATE1_WINDOW",     5) * 1000;
    if (g_windowMs < 200) g_windowMs = 200;

    CfgStr(ini, "framemode", "DRELAY_GATE1_FRAMEMODE", value, sizeof value, "exact");
    g_frameModeFunction = (_stricmp(value, "function") == 0);

    // Default is the one predicate the game can actually exercise: its image
    // imports SuspendThread/ResumeThread/GetThreadContext (KERNEL32 IAT
    // 0x16e27b0 / 0x16e2660 / 0x16e27c0) and no ETW write entry points at all.
    CfgStr(ini, "predicate", "DRELAY_GATE1_PREDICATE", value, sizeof value, "suspend");
    if (_stricmp(value, "callinframe") == 0)
    {
        g_predMode = P_CALLINFRAME;
        strcpy_s(g_predName, sizeof g_predName, "callinframe");
        if (!g_collectRva)
            WriteLiteral("predicate=callinframe collectrva=0: in-frame collection "
                         "DISABLED (observation only)\n");
    }
    else if (_stricmp(value, "call") == 0)
    {
        g_predMode = P_CALL;
        strcpy_s(g_predName, sizeof g_predName, "call");
        if (!g_collectRva)
        {
            g_predMode = P_NONE;
            strcpy_s(g_predName, sizeof g_predName, "none");
            WriteLiteral("predicate=call unavailable: collectrva=0\n");
        }
        else
        {
            // One-time, loud.  F8 measured this path: a foreign thread has no
            // runtime Thread/GC state, so the real RhpCollect wedges the process
            // in Thread::WaitForGC -- no crash, no collection, a frozen game.
            WriteLiteral(
                "predicate=call WARNING: measured-unsafe on a foreign thread -- the real "
                "collector deadlocks in Thread::WaitForGC "
                "(hook/work/gc-route/rhpcall/memo.md). Use callinframe; call is kept "
                "for the harmless self-test only.\n");
        }
    }
    else if (_stricmp(value, "suspend") == 0)
    {
        g_predMode = P_SUSPEND;
        strcpy_s(g_predName, sizeof g_predName, "suspend");
    }
    else if (_stricmp(value, "collectioncount") == 0 || _stricmp(value, "count") == 0)
    {
        // Read the collector's count out of its own table instead of calling
        // GCHeap::CollectionCount: a call into the GC deadlocked the game (F13),
        // a load cannot.
        g_predMode = P_COUNT;
        strcpy_s(g_predName, sizeof g_predName, "collectioncount");
        if (!g_countRva && !g_countPtrRva)
        {
            g_predMode = P_NONE;
            strcpy_s(g_predName, sizeof g_predName, "none");
            WriteLiteral("predicate=collectioncount unavailable: countrva=0\n");
        }
    }
    else
    {
        g_predMode = P_NONE;
        strcpy_s(g_predName, sizeof g_predName, "none");
    }

    CfgStr(ini, "variant", "DRELAY_GATE1_VARIANT", value, sizeof value, "none");
    if (_stricmp(value, "alloc") == 0)
    {
        g_variant = V_ALLOC;
        strcpy_s(g_variantName, sizeof g_variantName, "alloc");
    }
    else if (_stricmp(value, "callback") == 0)
    {
        g_variant = V_CALLBACK;
        strcpy_s(g_variantName, sizeof g_variantName, "callback");
    }
    else
    {
        g_variant = V_NONE;
        strcpy_s(g_variantName, sizeof g_variantName, "none");
    }

    seconds = CfgU64(ini, "seconds", "DRELAY_GATE1_SECONDS", 0);

    // The writer thread does the IAT walk (loader lock), as in N1Probe.  The
    // collector needs only the module base.
    g_main = GetModuleHandleA(NULL);
    g_base = (unsigned long long)g_main;

    g_running = 1;
    g_writer = CreateThread(NULL, 0, WriterThread, (LPVOID)(ULONG_PTR)seconds, 0, NULL);
    if (g_writer) SetThreadPriority(g_writer, THREAD_PRIORITY_BELOW_NORMAL);

    if (g_predMode == P_CALL)
    {
        g_collector = CreateThread(NULL, 0, CollectorThread, NULL, 0, NULL);
        if (g_collector) SetThreadPriority(g_collector, THREAD_PRIORITY_BELOW_NORMAL);
    }
}

BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID reserved)
{
    (void)reserved;
    if (reason == DLL_PROCESS_ATTACH)
    {
        DisableThreadLibraryCalls(instance);
        Start();
    }
    else if (reason == DLL_PROCESS_DETACH)
    {
        if (!reserved)
        {
            g_running = 0;
            if (g_collector)
            {
                WaitForSingleObject(g_collector, 2000);
                CloseHandle(g_collector);
                g_collector = NULL;
            }
            if (g_writer)
            {
                WaitForSingleObject(g_writer, 3000);
                CloseHandle(g_writer);
                g_writer = NULL;
            }
            UnhookAll();
        }
        if (g_log != INVALID_HANDLE_VALUE) CloseHandle(g_log);
        g_log = INVALID_HANDLE_VALUE;
    }
    return TRUE;
}
