// ============================================================================
//  ProbeHost.c -- a synthetic host for the N1 probe.
//
//  The probe is injected into the game for its real answer, but its *mechanism*
//  -- does the IAT walk find the anchors, does a trampoline log the right return
//  address, is the rate right, does the payload arrive, are the slots restored --
//  can be checked without the game.  This host calls the same imports the plan's
//  anchors name, at a known rate, and nothing else:
//
//    * QueryPerformanceCounter once per "frame";
//    * GetTickCount64 once per frame;
//    * QueryPerformanceFrequency once at start;
//    * one WSASend per frame over a loopback TCP connection, so the payload dump
//      has something to print.
//
//  Two modes:
//
//    ProbeHost.exe <path-to-DrelayNativeProbe.dll> [seconds]
//        LoadLibrary the probe itself, run, FreeLibrary it.  Tests the probe.
//
//    ProbeHost.exe --inject-me [seconds]
//        Run the same frame loop but load nothing, and wait to be injected.
//        Tests the *operator run script*: Run-N1Probe.ps1 starts this, waits for
//        the process, injects the probe into it, and the probe's own log is the
//        evidence that the harness worked end to end.
//
//  Exit: 0 success, 1 failure.
// ============================================================================

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#pragma comment(lib, "ws2_32.lib")

typedef struct
{
    SOCKET client;
    SOCKET server;
} Net;

// A second, deliberately hot QueryPerformanceCounter call site.  It exists to
// reproduce the one thing the live game runs got wrong: a spin helper at ~400 000
// calls a second must not push the 60 Hz site out of the probe's report.  Without
// it the self-test cannot tell an ordered site list from a registration-ordered
// one, because the host's only QPC caller is the frame itself.
static unsigned long long NoiseCalls;

static void SpinNoise(void)
{
    LARGE_INTEGER now;
    int i;
    for (i = 0; i < 20000; i++)
    {
        QueryPerformanceCounter(&now);       // hot, once per frame -- the trap
        NoiseCalls += now.QuadPart & 1;
    }
}

// The frame loop.  Deliberately the same shape in both modes: a run that is
// injected must present the same calls as a run that loaded the probe itself, or
// the two would not be comparable.
static void RunFrames(int seconds, Net* net, int* framesOut)
{
    LARGE_INTEGER now;
    ULONGLONG deadline;
    int frames = 0;
    char payload[64];

    deadline = GetTickCount64() + (ULONGLONG)seconds * 1000;

    while (GetTickCount64() < deadline)
    {
        WSABUF buf;
        DWORD  sent = 0;

        QueryPerformanceCounter(&now);       // one per frame: the frame anchor
        (void)GetTickCount64();              // one per frame: the second anchor
        SpinNoise();                         // ~20 000 per frame: the noise site
        sprintf_s(payload, sizeof payload, "frame %d at %lld", frames, now.QuadPart);
        buf.buf = payload;
        buf.len = (ULONG)strlen(payload);
        if (net->server != INVALID_SOCKET)
            WSASend(net->client, &buf, 1, &sent, 0, NULL, NULL);
        frames++;
        // 8 ms, not 16: the default Windows timer granularity is ~15.6 ms, so
        // Sleep(16) paces at ~31 ms (32/s) and the host would not sit in the frame
        // band probe_report.py looks for.  Sleep(8) rounds to the same 15.6 ms tick
        // and gives ~64/s -- a 60 Hz client's shape, which the self-test can then
        // classify as FRAME rather than merely print.
        Sleep(8);                            // ~60 Hz, and the sleep anchor
    }
    *framesOut = frames;
}

static int OpenSockets(Net* net)
{
    WSADATA wsa;
    struct sockaddr_in addr;
    int addrlen;
    SOCKET listener;

    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0)
    {
        fprintf(stderr, "WSAStartup failed\n");
        return 0;
    }

    net->client = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    ZeroMemory(&addr, sizeof addr);
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    if (listener == INVALID_SOCKET ||
        bind(listener, (struct sockaddr*)&addr, sizeof addr) != 0 ||
        listen(listener, 1) != 0)
    {
        fprintf(stderr, "loopback listener failed\n");
        return 0;
    }
    addrlen = sizeof addr;
    getsockname(listener, (struct sockaddr*)&addr, &addrlen);
    if (net->client == INVALID_SOCKET ||
        connect(net->client, (struct sockaddr*)&addr, sizeof addr) != 0)
    {
        fprintf(stderr, "loopback connect failed\n");
        return 0;
    }
    net->server = accept(listener, NULL, NULL);
    closesocket(listener);
    (void)addrlen;
    return 1;
}

int main(int argc, char** argv)
{
    Net     net;
    int     seconds = 20;
    int     frames = 0;
    int     passive = 0;
    HMODULE probe = NULL;

    if (argc < 2)
    {
        fprintf(stderr, "usage: ProbeHost.exe <probe.dll> [seconds]\n"
                        "       ProbeHost.exe --inject-me [seconds]\n");
        return 1;
    }

    passive = (strcmp(argv[1], "--inject-me") == 0);
    seconds = argc > 2 ? atoi(argv[2]) : 20;
    if (seconds < 6) seconds = 6;

    if (!OpenSockets(&net)) return 1;

    if (!passive)
    {
        probe = LoadLibraryA(argv[1]);
        if (!probe)
        {
            fprintf(stderr, "LoadLibrary(%s) failed: %lu\n", argv[1], GetLastError());
            return 1;
        }
        printf("host: probe loaded from %s\n", argv[1]);
    }
    else
    {
        // Nothing is loaded: the probe will arrive by injection.  Print the pid so a
        // caller that is watching by hand can find it.
        printf("host: waiting to be injected (pid %lu, %d s)\n",
               (unsigned long)GetCurrentProcessId(), seconds);
        fflush(stdout);
    }

    RunFrames(seconds, &net, &frames);
    printf("host: %d frames\n", frames);
    Sleep(500);                              // let the last snapshot win the race

    if (probe)
    {
        if (!FreeLibrary(probe))
        {
            fprintf(stderr, "FreeLibrary failed: %lu\n", GetLastError());
            return 1;
        }
        printf("host: probe unloaded\n");
    }

    if (net.server != INVALID_SOCKET) closesocket(net.server);
    closesocket(net.client);
    WSACleanup();
    return 0;
}
