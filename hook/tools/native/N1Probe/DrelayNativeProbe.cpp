// ============================================================================
//  DrelayNativeProbe.cpp -- the N1 probe: what native API is called per frame,
//  from where, and how often.
//
//  WHY THIS EXISTS
//  ---------------
//  PLAN-NATIVE-HOOK.md §3.2 bets the whole program on one hypothesis: a foreign
//  frame placed *inside a native transition* is legal for the AOT collector, while
//  a detour on an AOT function is not.  The first thing that hypothesis needs is a
//  frame: a native API call that happens once per tick, whose return address is
//  inside the game's frame loop.  N1 calls for the cheapest possible instrument --
//  hook the APIs, log where they were called from, for one minute of play.
//
//  That is this DLL, and it is deliberately the simplest thing that can answer:
//
//    * it does NOT use MinHook and does NOT patch function bodies.  It rewrites the
//      game module's own **import address table** entry for a watched function, so
//      one 8-byte store intercepts every caller of that import in that module and
//      nothing else in the process is affected.  A P/Invoke to kernel32 is exactly
//      the native transition §3.2 wants to sit inside, so the anchor and the
//      mechanism are the same thing here;
//    * the hot path is a counter and a fixed-size site table: no allocation, no
//      file I/O, no locks, no calls into the game.  A probe that perturbs the frame
//      it is measuring would answer the wrong question;
//    * a worker thread writes a snapshot every few seconds, so the 60 Hz cadence is
//      visible in the log as a rate rather than as a total;
//    * the first few `WSASend`/`WSARecv` calls are hex-dumped, because §3.2 also
//      wants "the exact bytes the client sends this frame".
//
//  It is not the hook.  It never calls into the game, never reads game memory, and
//  restores every slot it changed when it is unloaded.
//
//  USAGE
//  -----
//    DRELAY_PROBE_LOG=<path>        where to write (default: <dll dir>\probe.log)
//    DRELAY_PROBE_SECONDS=<n>       how long to run before writing a final snapshot
//                                   and unhooking (default 60; 0 = until unloaded)
//    DRELAY_PROBE_PAYLOADS=<n>      how many send payloads to hex-dump (default 8)
//
//  Every call logs the return address as an **RVA** (minus the main module base) so
//  it can be fed straight to `hook/tools/native/nmap.py at`.
// ============================================================================

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <winsock2.h>
#include <ws2tcpip.h>
#include <intrin.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef DRELAY_PROBE_MAX_ANCHORS
#define DRELAY_PROBE_MAX_ANCHORS 24
#endif
#define MAX_SITES 512
#define SITE_BUCKETS 1021
#define SITE_NAME 48

// How many sites a snapshot prints, and the rate band in which a site is "one
// call a frame, or two or three" -- 15-300/s at a 60 Hz tick.
#define SITE_PRINT_MAX 16
#define FRAME_BAND_MIN 15.0
#define FRAME_BAND_MAX 300.0

// ---------------------------------------------------------------------------
//  The watched set.  Order is ABI: `id` is the row in the log and the index into
//  `g_anchors`, so it must never be reordered, only appended.
// ---------------------------------------------------------------------------
enum
{
    A_QPC = 0,
    A_QPF,
    A_SLEEP,
    A_SLEEPEX,
    A_SWITCH,
    A_TICK64,
    A_FILETIME,
    A_WSASEND,
    A_WSARECV,
    A_SEND,
    A_RECV,
    A_SELECT,
    A_COUNT
};

typedef struct
{
    const char* module;      // as imported ("KERNEL32.dll")
    const char* symbol;      // as imported
    const char* label;       // what the log calls it
    void*       replacement; // our trampoline
    void*       original;    // the real function, resolved by GetProcAddress
    void**      slot;        // the IAT entry we rewrote (null when not found)
    void*       saved;       // the value that was there
    char        name[64];    // "KERNEL32!QueryPerformanceCounter"
    //  Imported BY ORDINAL, not by name: 5.9.0 imports WS2_32's recv/send/select
    //  that way, so a name-only walk leaves the client's whole network path
    //  unhooked (and the report says `PAYLOADS none` while the relay decodes
    //  traffic).  Zero means "look up by name only".
    unsigned short ordinal;
} Anchor;

typedef struct
{
    unsigned long long rva;
    long long          hits;
} Site;

static Anchor g_anchors[A_COUNT] =
{
    { "KERNEL32.dll", "QueryPerformanceCounter",   "qpc",    0, 0, 0, 0, "" },
    { "KERNEL32.dll", "QueryPerformanceFrequency", "qpf",    0, 0, 0, 0, "" },
    { "KERNEL32.dll", "Sleep",                     "sleep",  0, 0, 0, 0, "" },
    { "KERNEL32.dll", "SleepEx",                   "sleepex",0, 0, 0, 0, "" },
    { "KERNEL32.dll", "SwitchToThread",            "switch", 0, 0, 0, 0, "" },
    { "KERNEL32.dll", "GetTickCount64",            "tick64", 0, 0, 0, 0, "" },
    { "KERNEL32.dll", "GetSystemTimeAsFileTime",   "ftime",  0, 0, 0, 0, "" },
    { "WS2_32.dll",   "WSASend",                    "wsasend",0, 0, 0, 0, "" },
    { "WS2_32.dll",   "WSARecv",                    "wsarecv",0, 0, 0, 0, "" },
    { "WS2_32.dll",   "send",                       "send",   0, 0, 0, 0, "", 19 },
    { "WS2_32.dll",   "recv",                       "recv",   0, 0, 0, 0, "", 16 },
    { "WS2_32.dll",   "select",                     "select", 0, 0, 0, 0, "", 18 },
};

// ---------------------------------------------------------------------------
//  Shared state.  Everything the hot path touches is preallocated and atomic:
//  the probe runs inside somebody else's frame and must not be able to fail.
// ---------------------------------------------------------------------------
static volatile LONG  g_running = 0;
static HANDLE         g_thread = NULL;
static HANDLE         g_log = INVALID_HANDLE_VALUE;
static HMODULE        g_main = NULL;
static unsigned long long g_base = 0;
static volatile LONG  g_done = 0;
static unsigned long long g_qpc_start = 0;
static double         g_qpf = 1.0;
static volatile LONG64 g_hits[A_COUNT];
static Site           g_sites[A_COUNT][MAX_SITES];
static volatile LONG  g_used[A_COUNT];     // slots claimed (may exceed MAX_SITES under a race)
// Open-addressed index: bucket holds site index + 1, so 0 means "empty" and the
// image's zeroed BSS is already a valid table.  A linear scan over 512 sites on a
// 400 000/s anchor is not affordable, and dropping the hot sites is what the
// first version of this probe did by capping the table at 64.
static volatile LONG  g_bucket[A_COUNT][SITE_BUCKETS];
static volatile LONG64 g_unrecorded[A_COUNT];  // calls whose return address got no slot
static volatile LONG  g_dumped[A_COUNT];      // how many payload hexdumps written
static LONG           g_payload_limit = 8;    // per anchor

// ---------------------------------------------------------------------------
//  The anchor record: one entry per observed return address per function.
//  Deliberately lock-free-ish: a racy increment of a 64-bit counter is fine for a
//  probe whose answer is "about 60 per second", and a lock on the frame path is
//  not.  A slot's `rva` is written before the slot is published into the bucket
//  table, so a reader that finds it through the table always sees a whole address.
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

static void Note(unsigned int id, void* ret)
{
    unsigned long long rva = 0;
    unsigned int b;
    unsigned int probe;

    if (g_base && (unsigned long long)ret > g_base)
        rva = (unsigned long long)ret - g_base;

    InterlockedIncrement64(&g_hits[id]);

    b = SiteHash(rva);
    for (probe = 0; probe < SITE_BUCKETS; probe++)
    {
        unsigned int slotAt = b + probe;
        LONG         v;
        LONG         idx;

        if (slotAt >= SITE_BUCKETS) slotAt -= SITE_BUCKETS;   // b + probe < 2*SITE_BUCKETS
        v = g_bucket[id][slotAt];
        if (v == 0)
        {
            // Not present, and this is the bucket the insert path stops at.  Claim
            // a slot, fill it, then publish it; if the CAS loses, the observation
            // is counted as unrecorded rather than attributed to the wrong site.
            LONG slot = InterlockedIncrement(&g_used[id]) - 1;
            if (slot < 0 || slot >= MAX_SITES)
            {
                InterlockedIncrement64(&g_unrecorded[id]);
                return;
            }
            g_sites[id][slot].rva  = rva;
            g_sites[id][slot].hits = 1;
            if (InterlockedCompareExchange(&g_bucket[id][slotAt], slot + 1, 0) != 0)
                InterlockedIncrement64(&g_unrecorded[id]);
            return;
        }
        idx = v - 1;
        if (idx >= 0 && idx < MAX_SITES && g_sites[id][idx].rva == rva)
        {
            InterlockedIncrement64(&g_sites[id][idx].hits);
            return;
        }
    }
    // Every bucket was full: the table has no room for another distinct site.
    InterlockedIncrement64(&g_unrecorded[id]);
}

// ---------------------------------------------------------------------------
//  The trampolines.  One per signature, because the replacement must be
//  call-compatible with what the game expects to reach; `_ReturnAddress()` is the
//  address *in the game* to log, and it is exact rather than a stack walk.
// ---------------------------------------------------------------------------
typedef BOOL  (WINAPI *FnQpc)(LARGE_INTEGER*);
typedef BOOL  (WINAPI *FnQpf)(LARGE_INTEGER*);
typedef void  (WINAPI *FnSleep)(DWORD);
typedef DWORD (WINAPI *FnSleepEx)(DWORD, BOOL);
typedef BOOL  (WINAPI *FnSwitch)(void);
typedef ULONGLONG (WINAPI *FnTick64)(void);
typedef void  (WINAPI *FnFileTime)(LPFILETIME);
typedef int   (WSAAPI *FnWSASend)(SOCKET, LPWSABUF, DWORD, LPDWORD, DWORD,
                                  LPWSAOVERLAPPED, LPWSAOVERLAPPED_COMPLETION_ROUTINE);
typedef int   (WSAAPI *FnWSARecv)(SOCKET, LPWSABUF, DWORD, LPDWORD, LPDWORD,
                                  LPWSAOVERLAPPED, LPWSAOVERLAPPED_COMPLETION_ROUTINE);
typedef int   (WSAAPI *FnSendRecv)(SOCKET, const char*, int, int);

static void DumpPayload(unsigned int id, const char* what, const char* buf, int len)
{
    char line[256];
    int  i, n;
    char hex[3 * 32 + 1];
    static const char* digits = "0123456789abcdef";

    if (InterlockedIncrement(&g_dumped[id]) > g_payload_limit) return;
    n = len > 32 ? 32 : len;
    for (i = 0; i < n; i++)
    {
        unsigned char c = (unsigned char)buf[i];
        hex[i * 3 + 0] = digits[c >> 4];
        hex[i * 3 + 1] = digits[c & 15];
        hex[i * 3 + 2] = ' ';
    }
    hex[n * 3 ? n * 3 - 1 : 0] = 0;
    _snprintf_s(line, sizeof line, _TRUNCATE,
                "  payload %s len=%d hex=%s\n", what, len, hex);
    // The dump is off the hot path in practice (the first few calls only), and a
    // write during the first frames is acceptable for the bytes' sake.  It is
    // serialised against the snapshot writer by the same file handle.
    DWORD written = 0;
    WriteFile(g_log, line, (DWORD)strlen(line), &written, NULL);
}

static void Payload(unsigned int id, const char* what, const char* buf, int len)
{
    if (g_log == INVALID_HANDLE_VALUE || len <= 0 || buf == NULL) return;
    if (InterlockedCompareExchange(&g_dumped[id], 0, 0) >= g_payload_limit) return;
    DumpPayload(id, what, buf, len);
}

extern "C" BOOL WINAPI Probe_Qpc(LARGE_INTEGER* out)
{
    Note(A_QPC, _ReturnAddress());
    return ((FnQpc)g_anchors[A_QPC].original)(out);
}

extern "C" BOOL WINAPI Probe_Qpf(LARGE_INTEGER* out)
{
    Note(A_QPF, _ReturnAddress());
    return ((FnQpf)g_anchors[A_QPF].original)(out);
}

extern "C" void WINAPI Probe_Sleep(DWORD ms)
{
    Note(A_SLEEP, _ReturnAddress());
    ((FnSleep)g_anchors[A_SLEEP].original)(ms);
}

extern "C" DWORD WINAPI Probe_SleepEx(DWORD ms, BOOL alertable)
{
    Note(A_SLEEPEX, _ReturnAddress());
    return ((FnSleepEx)g_anchors[A_SLEEPEX].original)(ms, alertable);
}

extern "C" BOOL WINAPI Probe_Switch(void)
{
    Note(A_SWITCH, _ReturnAddress());
    return ((FnSwitch)g_anchors[A_SWITCH].original)();
}

extern "C" ULONGLONG WINAPI Probe_Tick64(void)
{
    Note(A_TICK64, _ReturnAddress());
    return ((FnTick64)g_anchors[A_TICK64].original)();
}

extern "C" void WINAPI Probe_FileTime(LPFILETIME out)
{
    Note(A_FILETIME, _ReturnAddress());
    ((FnFileTime)g_anchors[A_FILETIME].original)(out);
}

extern "C" int WSAAPI Probe_WSASend(SOCKET s, LPWSABUF bufs, DWORD count,
                                    LPDWORD sent, DWORD flags,
                                    LPWSAOVERLAPPED ov, LPWSAOVERLAPPED_COMPLETION_ROUTINE cb)
{
    Note(A_WSASEND, _ReturnAddress());
    if (bufs && count && bufs[0].buf && bufs[0].len)
        Payload(A_WSASEND, "wsasend", bufs[0].buf, (int)bufs[0].len);
    return ((FnWSASend)g_anchors[A_WSASEND].original)(s, bufs, count, sent, flags, ov, cb);
}

extern "C" int WSAAPI Probe_WSARecv(SOCKET s, LPWSABUF bufs, DWORD count,
                                    LPDWORD recvd, LPDWORD flags,
                                    LPWSAOVERLAPPED ov, LPWSAOVERLAPPED_COMPLETION_ROUTINE cb)
{
    Note(A_WSARECV, _ReturnAddress());
    return ((FnWSARecv)g_anchors[A_WSARECV].original)(s, bufs, count, recvd, flags, ov, cb);
}

extern "C" int WSAAPI Probe_Send(SOCKET s, const char* buf, int len, int flags)
{
    Note(A_SEND, _ReturnAddress());
    Payload(A_SEND, "send", buf, len);
    return ((FnSendRecv)g_anchors[A_SEND].original)(s, buf, len, flags);
}

extern "C" int WSAAPI Probe_Recv(SOCKET s, char* buf, int len, int flags)
{
    Note(A_RECV, _ReturnAddress());
    return ((FnSendRecv)g_anchors[A_RECV].original)(s, buf, len, flags);
}

extern "C" int WSAAPI Probe_Select(int nfds, fd_set* rd, fd_set* wr, fd_set* ex,
                                   const struct timeval* tv)
{
    Note(A_SELECT, _ReturnAddress());
    // select's real prototype takes fd_set*, and the import table entry has the
    // same shape; the direct call keeps the compiler from inventing a thunk.
    return ((int (WSAAPI*)(int, fd_set*, fd_set*, fd_set*, const struct timeval*))
            g_anchors[A_SELECT].original)(nfds, rd, wr, ex, tv);
}

// ---------------------------------------------------------------------------
//  IAT rewriting.  The module's import table is walked by hand rather than by
//  pattern-matching a known RVA, so the probe works on any build of the image and
//  does not need a pin (PLAN-NATIVE-HOOK.md §3.3: derive, do not pin).
// ---------------------------------------------------------------------------
static void HookModuleIat(HMODULE module)
{
    BYTE* base = (BYTE*)module;
    IMAGE_DOS_HEADER* dos = (IMAGE_DOS_HEADER*)base;
    IMAGE_NT_HEADERS* nt;
    IMAGE_DATA_DIRECTORY* dir;
    IMAGE_IMPORT_DESCRIPTOR* desc;
    int  i;
    DWORD oldProtect;

    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return;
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
            const char* symbol = NULL;
            unsigned    ordinal = 0;
            if (thunk->u1.Ordinal & IMAGE_ORDINAL_FLAG)
                ordinal = (unsigned)(thunk->u1.Ordinal & 0xFFFF);
            else
                symbol = (const char*)(base + thunk->u1.AddressOfData) + 2;  // skip hint

            for (i = 0; i < A_COUNT; i++)
            {
                if (g_anchors[i].slot) continue;
                if (_stricmp(dll, g_anchors[i].module) != 0) continue;
                if (symbol)
                {
                    if (strcmp(symbol, g_anchors[i].symbol) != 0) continue;
                }
                else
                {
                    if (!g_anchors[i].ordinal || g_anchors[i].ordinal != ordinal) continue;
                }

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
//  The writer.  A snapshot is a rate, not a total: `+N/s` over the interval is
//  what says "this is called once per frame" or "once per process".
// ---------------------------------------------------------------------------
static void WriteLiteral(const char* s)
{
    DWORD written = 0;
    WriteFile(g_log, s, (DWORD)strlen(s), &written, NULL);
}

static void WriteSite(unsigned int id, LONG slot)
{
    char line[256];
    _snprintf_s(line, sizeof line, _TRUNCATE,
                "    site 0x%llx  hits=%lld\n",
                g_sites[id][slot].rva, g_sites[id][slot].hits);
    WriteLiteral(line);
}

static int IsFrameBand(double rate)
{
    return rate >= FRAME_BAND_MIN && rate <= FRAME_BAND_MAX;
}

// Two threads can race to claim a slot for the same return address: one of them
// publishes, the other keeps a slot the table never points at.  Printing both
// would show the same site twice with different hit counts, so the later one is
// skipped.  512 squared comparisons, once every five seconds, on the writer thread.
static int IsDuplicateSite(unsigned int id, LONG j)
{
    LONG i;
    if (g_sites[id][j].rva == 0) return 1;
    for (i = 0; i < j; i++)
    {
        if (g_sites[id][i].rva == g_sites[id][j].rva) return 1;
    }
    return 0;
}

// Print the sites worth reading, in order of *role* rather than of discovery:
//
//   1. every site whose rate is in the frame band (15-300/s -- one call a frame,
//      or two or three), because that is N1's question;
//   2. then the hottest of the rest, so a spin helper is named rather than
//      inferred from the absence of a line.
//
// The first version printed slots 0..7 in registration order, which is how four
// live runs reported `FRAME none` while the game was ticking: in a busy process
// the first eight distinct return addresses are initialisation code, and the
// frame sites -- registered later, or dropped outright once the 64-slot table
// filled -- were never printed at all.  Ordering by rate is cheap here because
// this runs on the writer thread, once every five seconds.
static void WriteSites(unsigned int id, double interval)
{
    LONG  n = g_used[id];
    LONG  chosen[SITE_PRINT_MAX];
    LONG  printed = 0;
    LONG  j, k;

    if (n > MAX_SITES) n = MAX_SITES;

    for (j = 0; j < n && printed < SITE_PRINT_MAX; j++)
    {
        double rate;
        if (IsDuplicateSite(id, j)) continue;
        rate = interval > 0 ? (double)g_sites[id][j].hits / interval : 0.0;
        if (!IsFrameBand(rate)) continue;
        WriteSite(id, j);
        chosen[printed++] = j;
    }

    for (k = printed; k < SITE_PRINT_MAX; k++)
    {
        LONG      best = -1;
        LONGLONG  bestHits = -1;
        LONG      c;

        for (j = 0; j < n; j++)
        {
            LONGLONG hits;
            double   rate;
            int      taken = 0;

            if (g_sites[id][j].rva == 0) continue;      // reserved but unpublished
            if (IsDuplicateSite(id, j)) continue;
            for (c = 0; c < printed; c++)
                if (chosen[c] == j) { taken = 1; break; }
            if (taken) continue;
            rate = interval > 0 ? (double)g_sites[id][j].hits / interval : 0.0;
            if (IsFrameBand(rate)) continue;          // already printed above
            hits = g_sites[id][j].hits;
            if (hits > bestHits || (hits == bestHits && best >= 0 && j < best))
            {
                bestHits = hits;
                best = j;
            }
        }
        if (best < 0) break;
        WriteSite(id, best);
        chosen[printed++] = best;
    }
}


static void Snapshot(double elapsed, double interval)
{
    char line[512];
    int  i;

    _snprintf_s(line, sizeof line, _TRUNCATE,
                "== t=%.1fs (interval %.1fs) ==\n", elapsed, interval);
    WriteLiteral(line);

    for (i = 0; i < A_COUNT; i++)
    {
        LONGLONG hits = g_hits[i];
        LONG n = g_used[i];
        if (n > MAX_SITES) n = MAX_SITES;
        if (!g_anchors[i].slot && hits == 0) continue;
        _snprintf_s(line, sizeof line, _TRUNCATE,
                    "%-8s %-34s %s hits=%lld rate=%.1f/s sites=%ld unrecorded=%lld\n",
                    g_anchors[i].label, g_anchors[i].name,
                    g_anchors[i].slot ? "hooked" : "seen  ",
                    hits, interval > 0 ? (double)hits / interval : 0.0, n,
                    g_unrecorded[i]);
        WriteLiteral(line);
        WriteSites((unsigned int)i, interval);
    }
    WriteLiteral("\n");
}

static DWORD WINAPI WriterThread(LPVOID param)
{
    LARGE_INTEGER now, freq;
    unsigned long long last;
    unsigned long long started;
    unsigned long long limit = (unsigned long long)(ULONG_PTR)param;
    char  header[512];
    char  line[512];
    int    i;

    (void)param;
    QueryPerformanceFrequency(&freq);
    g_qpf = (double)freq.QuadPart;

    // The module base is read once: every logged address is an RVA, because that
    // is what `nmap.py at` takes, and ASLR makes the live VA useless to it.
    g_main = GetModuleHandle(NULL);
    g_base = (unsigned long long)g_main;

    for (i = 0; i < A_COUNT; i++)
    {
        _snprintf_s(g_anchors[i].name, sizeof g_anchors[i].name, _TRUNCATE,
                    "%s!%s", g_anchors[i].module, g_anchors[i].symbol);
    }

    HookModuleIat(g_main);

    _snprintf_s(header, sizeof header, _TRUNCATE,
                "drelay native probe\n"
                "  pid=%lu module=%s base=0x%llx\n"
                "  clock=%.0f Hz, snapshot every %.0fs, limit %llu s\n"
                "  anchors: ",
                (unsigned long)GetCurrentProcessId(), "", g_base, g_qpf,
                5.0, limit);
    WriteLiteral(header);
    {
        char list[256] = "";
        for (i = 0; i < A_COUNT; i++)
        {
            if (!g_anchors[i].slot) continue;
            strncat_s(list, sizeof list, g_anchors[i].label, _TRUNCATE);
            strncat_s(list, sizeof list, " ", _TRUNCATE);
        }
        if (list[0] == 0) strcpy_s(list, sizeof list, "(none found in the IAT)");
        _snprintf_s(line, sizeof line, _TRUNCATE, "%s\n\n", list);
        WriteLiteral(line);
    }

    QueryPerformanceCounter(&now);
    started = (unsigned long long)now.QuadPart;
    last = started;
    g_qpc_start = started;

    for (;;)
    {
        double elapsed, interval;
        Sleep(5000);
        QueryPerformanceCounter(&now);
        elapsed = ((double)((unsigned long long)now.QuadPart - started)) / g_qpf;
        interval = ((double)((unsigned long long)now.QuadPart - last)) / g_qpf;
        last = (unsigned long long)now.QuadPart;
        Snapshot(elapsed, interval);
        if (limit && elapsed >= (double)limit) break;
        if (!g_running) break;
        // A snapshot's rate is per interval; the counters are cumulative, so the
        // next line's rate is computed over the same interval -- see Snapshot.
        // The site table itself is never reset: a slot is claimed once, so the
        // second window still knows about a site that was quiet in the first.
        for (i = 0; i < A_COUNT; i++) g_hits[i] = 0;
        for (i = 0; i < A_COUNT; i++)
        {
            LONG n = g_used[i], j;
            for (j = 0; j < n && j < MAX_SITES; j++) g_sites[i][j].hits = 0;
        }
    }

    UnhookAll();
    WriteLiteral("== probe finished, every slot restored ==\n");
    g_running = 0;
    InterlockedExchange(&g_done, 1);
    return 0;
}

// ---------------------------------------------------------------------------
//  Entry points.
// ---------------------------------------------------------------------------
// Forward declaration: `DllDirectory` takes `&Start` as the address that
// identifies this module, so the name has to exist before its definition.
static void Start(void);

// The directory the DLL was loaded from.  A probe injected into somebody else's
// process cannot rely on the working directory, and the game is started by Steam,
// so this is the only place a default can safely live: beside the DLL, never beside
// the game's exe.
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

// `key = value`, one per line, `#` starts a comment.  Deliberately smaller than an
// ini parser: the file has at most three keys and no sections.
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

static void Start(void)
{
    char dir[MAX_PATH];
    char ini[MAX_PATH + 32];
    char path[MAX_PATH * 2];
    char value[512];
    unsigned long long seconds;

    g_anchors[A_QPC].replacement    = (void*)&Probe_Qpc;
    g_anchors[A_QPF].replacement    = (void*)&Probe_Qpf;
    g_anchors[A_SLEEP].replacement  = (void*)&Probe_Sleep;
    g_anchors[A_SLEEPEX].replacement= (void*)&Probe_SleepEx;
    g_anchors[A_SWITCH].replacement = (void*)&Probe_Switch;
    g_anchors[A_TICK64].replacement = (void*)&Probe_Tick64;
    g_anchors[A_FILETIME].replacement = (void*)&Probe_FileTime;
    g_anchors[A_WSASEND].replacement= (void*)&Probe_WSASend;
    g_anchors[A_WSARECV].replacement= (void*)&Probe_WSARecv;
    g_anchors[A_SEND].replacement   = (void*)&Probe_Send;
    g_anchors[A_RECV].replacement   = (void*)&Probe_Recv;
    g_anchors[A_SELECT].replacement = (void*)&Probe_Select;

    if (!DllDirectory(dir, sizeof dir)) return;
    _snprintf_s(ini, sizeof ini, _TRUNCATE, "%sdrelay-probe.ini", dir);

    // Precedence: environment, then the ini beside the DLL, then the compiled
    // default.  The environment is what a run started by us can set; the ini is what
    // reaches a process *we did not start* -- the game comes from Steam, so
    // `DRELAY_PROBE_SECONDS=120` typed into an operator's shell never arrives there.
    path[0] = 0;
    if (GetEnvironmentVariableA("DRELAY_PROBE_LOG", path, sizeof path) == 0 ||
        path[0] == '\0')
    {
        if (!IniGet(ini, "log", path, sizeof path) || path[0] == '\0')
            _snprintf_s(path, sizeof path, _TRUNCATE, "%sdrelay-native-probe.log", dir);
    }
    g_log = CreateFileA(path, GENERIC_WRITE, FILE_SHARE_READ, NULL,
                        CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (g_log == INVALID_HANDLE_VALUE) return;

    seconds = 60;
    if (IniGet(ini, "seconds", value, sizeof value))
        seconds = _strtoui64(value, NULL, 10);
    if (GetEnvironmentVariableA("DRELAY_PROBE_SECONDS", value, sizeof value) > 0)
        seconds = _strtoui64(value, NULL, 10);

    if (IniGet(ini, "payloads", value, sizeof value))
    {
        long v = atol(value);
        if (v >= 0 && v < 1000) g_payload_limit = v;
    }
    if (GetEnvironmentVariableA("DRELAY_PROBE_PAYLOADS", value, sizeof value) > 0)
    {
        long v = atol(value);
        if (v >= 0 && v < 1000) g_payload_limit = v;
    }

    g_running = 1;
    g_thread = CreateThread(NULL, 0, WriterThread, (LPVOID)(ULONG_PTR)seconds, 0, NULL);
    if (g_thread) SetThreadPriority(g_thread, THREAD_PRIORITY_BELOW_NORMAL);
}

BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID reserved)
{
    (void)reserved;
    if (reason == DLL_PROCESS_ATTACH)
    {
        // Nothing but a flag and a thread here: the loader lock is held, so the
        // IAT walk -- which needs the import table of a module that may not be
        // fully initialised yet -- is done by the worker thread instead.
        DisableThreadLibraryCalls(instance);
        Start();
    }
    else if (reason == DLL_PROCESS_DETACH)
    {
        // `reserved != NULL` means the process is exiting: touching the IAT then
        // is pointless and can fault in the middle of process teardown.
        if (!reserved)
        {
            g_running = 0;
            if (g_thread)
            {
                WaitForSingleObject(g_thread, 2000);
                CloseHandle(g_thread);
                g_thread = NULL;
            }
            UnhookAll();
        }
        if (g_log != INVALID_HANDLE_VALUE) CloseHandle(g_log);
        g_log = INVALID_HANDLE_VALUE;
    }
    return TRUE;
}
