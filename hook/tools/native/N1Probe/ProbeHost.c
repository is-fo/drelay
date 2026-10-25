// ============================================================================
//  ProbeHost.c -- a synthetic host for the N1 probe.
//
//  The probe is injected into the game for its real answer, but its *mechanism*
//  -- does the IAT walk find the anchors, does a trampoline log the right return
//  address, is the rate right, does it restore every slot -- can be checked
//  without the game.  This host calls the same imports the plan's anchors name, at
//  a known rate, and nothing else:
//
//    * QueryPerformanceCounter once per "frame", at 60 Hz (Sleep(16) between);
//    * GetTickCount64 once per frame;
//    * QueryPerformanceFrequency once at start;
//    * one WSASend per frame over a loopback TCP connection, so the payload dump
//      has something to print.
//
//  Usage:  ProbeHost.exe <path-to-DrelayNativeProbe.dll> [seconds]
//  Exit:   0 the probe load and unload succeeded, 1 otherwise.
// ============================================================================

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>

#pragma comment(lib, "ws2_32.lib")

int main(int argc, char** argv)
{
    HMODULE   probe;
    WSADATA   wsa;
    SOCKET    listener = INVALID_SOCKET;
    SOCKET    client = INVALID_SOCKET;
    SOCKET    server = INVALID_SOCKET;
    struct sockaddr_in addr;
    int       addrlen;
    LARGE_INTEGER freq, now;
    int       seconds = 20;
    int       frames = 0;
    ULONGLONG deadline;
    char      payload[64];
    const char* dll;

    if (argc < 2)
    {
        fprintf(stderr, "usage: ProbeHost.exe <probe.dll> [seconds]\n");
        return 1;
    }
    dll = argv[1];
    if (argc > 2) seconds = atoi(argv[2]);
    if (seconds < 6) seconds = 6;

    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0)
    {
        fprintf(stderr, "WSAStartup failed\n");
        return 1;
    }

    // A loopback pair, so WSASend has a real socket without a network.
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
        return 1;
    }
    addrlen = sizeof addr;
    getsockname(listener, (struct sockaddr*)&addr, &addrlen);

    client = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (client == INVALID_SOCKET ||
        connect(client, (struct sockaddr*)&addr, sizeof addr) != 0)
    {
        fprintf(stderr, "loopback connect failed\n");
        return 1;
    }
    server = accept(listener, NULL, NULL);

    // Load the probe *after* the socket exists: the probe rewrites the host's IAT
    // on its own thread, and the host's clock calls start after that.
    probe = LoadLibraryA(dll);
    if (!probe)
    {
        fprintf(stderr, "LoadLibrary(%s) failed: %lu\n", dll, GetLastError());
        return 1;
    }
    printf("host: probe loaded from %s\n", dll);

    QueryPerformanceFrequency(&freq);

    deadline = GetTickCount64() + (ULONGLONG)seconds * 1000;
    while (GetTickCount64() < deadline)
    {
        WSABUF buf;
        DWORD  sent = 0;
        QueryPerformanceCounter(&now);       // one per frame: the frame anchor
        (void)GetTickCount64();              // one per frame: the second anchor
        sprintf_s(payload, sizeof payload, "frame %d at %lld", frames, now.QuadPart);
        buf.buf = payload;
        buf.len = (ULONG)strlen(payload);
        if (server != INVALID_SOCKET)
            WSASend(client, &buf, 1, &sent, 0, NULL, NULL);
        frames++;
        Sleep(16);                           // ~60 Hz, and the sleep anchor
    }

    printf("host: %d frames\n", frames);
    Sleep(200);                              // let the last snapshot win the race

    if (!FreeLibrary(probe))
    {
        fprintf(stderr, "FreeLibrary failed: %lu\n", GetLastError());
        return 1;
    }
    printf("host: probe unloaded\n");

    if (server != INVALID_SOCKET) closesocket(server);
    closesocket(client);
    closesocket(listener);
    WSACleanup();
    return 0;
}
