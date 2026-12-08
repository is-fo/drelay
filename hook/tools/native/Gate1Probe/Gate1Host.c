// ============================================================================
//  Gate1Host.c -- the offline host for the Gate 1 torture harness.
//
//  The harness is injected into the game for its real answer.  Its *mechanism* --
//  does the IAT walk find the frame site, does the detour filter the hot QPC site
//  out, does the collection predicate counter move, are the slots restored, do the
//  two variants survive -- can all be checked against this synthetic host, which
//  calls the same imports at a known rate and nothing else:
//
//    * QueryPerformanceCounter once per "frame" inside Gate1FrameTick, a noinline
//      exported function, so the test can name the frame site by RVA (the probe's
//      `framemode=function`);
//    * QueryPerformanceCounter ~20 000 times per frame inside SpinNoise -- the
//      deliberate hot site the report must NOT call a frame;
//    * Gate1HostFakeCollect, a trivial exported function, as the `call` predicate's
//      forcing target (the real GC entry RVA is supplied later);
//    * with `--suspend`, SuspendThread -> GetThreadContext -> ResumeThread on a
//      helper thread, so the `suspend` predicate has real events to count.
//
//  MODES
//    Gate1Host.exe --print-rvas
//        Print the RVAs of the frame / collect / callback / spin functions and exit.
//        The test needs them *before* it sets the probe's configuration.
//
//    Gate1Host.exe <drelay-gate1.dll> [seconds] [--suspend]
//        Load the harness, run the frame loop, FreeLibrary it.
//
//    Gate1Host.exe --inject-me [seconds]
//        Run the same frame loop and load nothing: the target a *runner* script
//        injects the harness into, so the operator command can be exercised
//        end to end (launch, inject, record, close) without the game.
//
//  Exit: 0 success, 1 failure.
// ============================================================================

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <intrin.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static volatile LONG64 g_noise;
static volatile LONG64 g_collectCalls;
static volatile LONG   g_slowCollect;   /* --slow-collect: 2.5 s in the fake collect */
static volatile void*  g_frameRet;
static volatile LONG   g_victimRun = 1;
static volatile LONG   g_emitRun;       /* --emit-collections: a thread 'collects' */
// The probe's `predicate=collectioncount` reads a 32-bit monotonic counter, the
// shape the real GC keeps.  This one is exported so its RVA can be configured.
__declspec(dllexport) volatile LONG g_gate1HostCount;

// Deliberately hot: this is the trap the N1 live runs exposed.  A probe that
// prints sites in registration order shows this one and hides the frame.
__declspec(noinline) static void SpinNoise(void)
{
    LARGE_INTEGER now;
    int i;
    for (i = 0; i < 20000; i++)
    {
        QueryPerformanceCounter(&now);
        g_noise += now.QuadPart & 1;
    }
}

// The frame call site.  noinline + dllexport so its RVA is stable and quotable;
// the probe's `framemode=function` matches the return address of the QPC call
// inside it.
__declspec(noinline) __declspec(dllexport) void Gate1FrameTick(void)
{
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    g_noise += now.QuadPart & 1;
}

// The `call` and `callinframe` predicates' harmless target: the probe types it as
// void(void).  The counter lets the test assert the exact number of in-frame calls.
__declspec(noinline) __declspec(dllexport) void Gate1HostFakeCollect(void)
{
    if (g_slowCollect) Sleep(2500);   // long enough for the harness's stall detector
    InterlockedIncrement(&g_gate1HostCount);
    InterlockedIncrement64(&g_collectCalls);
    InterlockedIncrement64(&g_noise);
}

// The `callback` variant's harmless target: typed as BOOL (WINAPI*)(LARGE_INTEGER*).
__declspec(noinline) __declspec(dllexport) BOOL WINAPI Gate1HostCallback(LARGE_INTEGER* out)
{
    if (out) out->QuadPart = 0;
    return TRUE;
}

static DWORD WINAPI VictimThread(LPVOID param)
{
    (void)param;
    while (g_victimRun) Sleep(1);
    return 0;
}

// --emit-collections: stand in for a client that allocates.  The probe must see
// these as `collections` through the exported counter alone -- it never calls this
// function, so a nonzero delta proves the read path, not the forcing path.
static DWORD WINAPI EmitterThread(LPVOID param)
{
    (void)param;
    while (g_emitRun)
    {
        Gate1HostFakeCollect();
        Sleep(50);
    }
    return 0;
}

static void PrintRvas(void)
{
    BYTE* base = (BYTE*)GetModuleHandleA(NULL);
    printf("frame-rva=0x%llx\n", (unsigned long long)((BYTE*)&Gate1FrameTick - base));
    printf("collect-rva=0x%llx\n", (unsigned long long)((BYTE*)&Gate1HostFakeCollect - base));
    printf("callback-rva=0x%llx\n", (unsigned long long)((BYTE*)&Gate1HostCallback - base));
    printf("spin-rva=0x%llx\n", (unsigned long long)((BYTE*)&SpinNoise - base));
    printf("count-rva=0x%llx\n", (unsigned long long)((BYTE*)&g_gate1HostCount - base));
}

static void RunFrames(int seconds, int suspendMode, int* framesOut)
{
    ULONGLONG deadline = GetTickCount64() + (ULONGLONG)seconds * 1000;
    HANDLE victim = NULL;
    CONTEXT ctx;
    int frames = 0;

    if (suspendMode)
    {
        victim = CreateThread(NULL, 0, VictimThread, NULL, 0, NULL);
        if (!victim)
        {
            fprintf(stderr, "host: victim thread failed\n");
            *framesOut = 0;
            return;
        }
    }

    while (GetTickCount64() < deadline)
    {
        Gate1FrameTick();                    // the frame anchor
        SpinNoise();                         // ~20 000 QPC calls: the noise site
        if (victim && (frames % 4) == 0)
        {
            DWORD previous = SuspendThread(victim);
            if (previous != 0xFFFFFFFFu)
            {
                ZeroMemory(&ctx, sizeof ctx);
                ctx.ContextFlags = CONTEXT_CONTROL;
                GetThreadContext(victim, &ctx);
                ResumeThread(victim);
            }
        }
        frames++;
        Sleep(8);                            // ~60 Hz like ProbeHost
    }

    if (victim)
    {
        g_victimRun = 0;
        ResumeThread(victim);
        WaitForSingleObject(victim, 2000);
        CloseHandle(victim);
    }
    *framesOut = frames;
}

int main(int argc, char** argv)
{
    int seconds = 20;
    int suspendMode = 0;
    int emitCollections = 0;
    int frames = 0;
    HMODULE probe = NULL;
    HANDLE emitter = NULL;

    if (argc >= 2 && strcmp(argv[1], "--print-rvas") == 0)
    {
        PrintRvas();
        return 0;
    }
    if (argc >= 2 && strcmp(argv[1], "--inject-me") == 0)
    {
        // A live target for the operator script's own test: the same frame loop, no
        // library load, so only the injector can put the harness in this process.
        int ai;
        seconds = argc > 2 ? atoi(argv[2]) : 20;
        if (seconds < 4) seconds = 4;
        for (ai = 2; ai < argc; ai++)
            if (strcmp(argv[ai], "--emit-collections") == 0) emitCollections = 1;
        printf("host: injectable mode, %d s\n", seconds);
        fflush(stdout);
        if (emitCollections)
        {
            g_emitRun = 1;
            emitter = CreateThread(NULL, 0, EmitterThread, NULL, 0, NULL);
        }
        RunFrames(seconds, 0, &frames);
        if (emitter)
        {
            g_emitRun = 0;
            WaitForSingleObject(emitter, 2000);
            CloseHandle(emitter);
        }
        printf("host: %d frames\n", frames);
        printf("host: count=%ld\n", (long)g_gate1HostCount);
        fflush(stdout);
        return frames > 0 ? 0 : 1;
    }
    if (argc < 2)
    {
        fprintf(stderr, "usage: Gate1Host.exe --print-rvas\n"
                        "       Gate1Host.exe <drelay-gate1.dll> [seconds] [--suspend] [--slow-collect]\n");
        return 1;
    }

    if (argc > 2) seconds = atoi(argv[2]);
    if (seconds < 4) seconds = 4;
    if (argc > 3 && strcmp(argv[3], "--suspend") == 0) suspendMode = 1;
    {
        int ai;
        for (ai = 1; ai < argc; ai++)
        {
            if (strcmp(argv[ai], "--slow-collect") == 0) g_slowCollect = 1;
            if (strcmp(argv[ai], "--emit-collections") == 0) emitCollections = 1;
        }
    }

    probe = LoadLibraryA(argv[1]);
    if (!probe)
    {
        fprintf(stderr, "host: LoadLibrary(%s) failed: %lu\n", argv[1], GetLastError());
        return 1;
    }
    printf("host: harness loaded from %s\n", argv[1]);
    fflush(stdout);

    if (emitCollections)
    {
        g_emitRun = 1;
        emitter = CreateThread(NULL, 0, EmitterThread, NULL, 0, NULL);
        if (!emitter)
        {
            fprintf(stderr, "host: emitter thread failed\n");
            FreeLibrary(probe);
            return 1;
        }
    }

    RunFrames(seconds, suspendMode, &frames);
    if (emitter)
    {
        g_emitRun = 0;
        WaitForSingleObject(emitter, 2000);
        CloseHandle(emitter);
    }
    printf("host: %d frames\n", frames);
    Sleep(500);                              // let the last snapshot win the race

    if (!FreeLibrary(probe))
    {
        fprintf(stderr, "host: FreeLibrary failed: %lu\n", GetLastError());
        return 1;
    }
    printf("host: harness unloaded\n");
    printf("host: frames=%d collect-calls=%lld count=%ld\n", frames,
           (long long)g_collectCalls, (long)g_gate1HostCount);
    fflush(stdout);
    return frames > 0 ? 0 : 1;
}
