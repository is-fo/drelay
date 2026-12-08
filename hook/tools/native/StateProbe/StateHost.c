// ============================================================================
//  StateHost.c -- the offline host for DrelayState.dll.
//
//  The probe is injected into the game for its real answer.  Its *mechanism* --
//  does the IAT walk find send/recv by ordinal, does the Telepathy accumulator
//  reassemble cross-call frames, does the Move/HealthUpdate parser read the right
//  bytes, and does the four-phase differential scan find a `MoveAngle` field and
//  its `Moving` byte -- is all testable here without the game:
//
//    * HostFrameTick calls QueryPerformanceCounter once per tick in a noinline
//      exported function, so the test can name the frame return address by RVA
//      (the probe's framemode=exact);
//    * a loopback TCP pair is driven with real send()/recv() calls: the host
//      sends valid Telepathy `Move` frames carrying a known x/y, and the peer
//      replies with a valid `GmHealthUpdate` frame, so both hook directions and
//      both parsers are exercised;
//    * with --synth the host also owns a fake `GameInput` (a float angle plus a
//      Moving byte at a non-obvious offset) and a phase cell.  It walks the fake
//      input through four distinct angles (in an order the probe must not assume)
//      and then through moving=0 / moving=1, so the differential scan has a
//      known, verifiable answer.
//
//  MODES
//    StateHost.exe --print-rvas
//        Print the frame/callback RVAs and exit (mostly for debugging).
//
//    StateHost.exe --synth <DrelayState.dll> <logpath> [seconds]
//        Environment-configured discovery test.  Exit 0 if the process survived.
//
//    StateHost.exe --wire <DrelayState.dll> <logpath> [seconds]
//        Capture-only test: no discovery, just the wire path.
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
#include <winsock2.h>
#include <ws2tcpip.h>

#pragma comment(lib, "ws2_32.lib")

static LONG WINAPI CrashReport(EXCEPTION_POINTERS* ep)
{
    printf("CRASH mods ntdll=%p ucrt=%p kbase=%p k32=%p\n", (void*)GetModuleHandleA("ntdll.dll"), (void*)GetModuleHandleA("ucrtbase.dll"), (void*)GetModuleHandleA("kernelbase.dll"), (void*)GetModuleHandleA("kernel32.dll"));
    {
        DWORD64 ib = 0;
        PRUNTIME_FUNCTION fn = RtlLookupFunctionEntry((DWORD64)ep->ContextRecord->Rip, &ib, NULL);
        CONTEXT ctx = *ep->ContextRecord;
        int i;
        { char nm[MAX_PATH] = {0}; if (ib) GetModuleFileNameA((HMODULE)(ULONG_PTR)ib, nm, sizeof nm);
          printf("CRASH imagebase=%p fn=%p module=%s\n", (void*)ib, (void*)fn, nm); }
        for (i = 0; i < 14; i++)
        {
            DWORD64 fbase = 0;
            PRUNTIME_FUNCTION f = RtlLookupFunctionEntry((DWORD64)ctx.Rip, &fbase, NULL);
            printf("  #%d rip=%p base=%p rsp=%p\n", i, (void*)ctx.Rip, (void*)fbase, (void*)ctx.Rsp);
            if (!ctx.Rip) break;
            if (f)
            {
                PVOID handler = NULL; DWORD64 est = 0;
                RtlVirtualUnwind(0, fbase, (DWORD64)ctx.Rip, f, &ctx, &handler, &est, NULL);
            }
            else { ctx.Rip = *(DWORD64*)ctx.Rsp; ctx.Rsp += 8; }
        }
    }
    printf("CRASH access=%s addr=%p params=%llu`n", ep->ExceptionRecord->NumberParameters > 1 && ep->ExceptionRecord->ExceptionInformation[0] ? "WRITE" : "READ", (void*)(ep->ExceptionRecord->NumberParameters > 1 ? ep->ExceptionRecord->ExceptionInformation[1] : 0), (unsigned long long)ep->ExceptionRecord->NumberParameters);
    printf("CRASH code=0x%08lx at=%p rip=%p rsp=%p base=%p`n",
           (unsigned long)ep->ExceptionRecord->ExceptionCode,
           ep->ExceptionRecord->ExceptionAddress,
           (void*)ep->ContextRecord->Rip, (void*)ep->ContextRecord->Rsp,
           (void*)GetModuleHandleA(NULL));
    fflush(stdout);
    return EXCEPTION_CONTINUE_SEARCH;
}


static volatile LONG   g_run = 1;
static volatile void*  g_frameRet;
static volatile LONG64 g_ticks;

// The probe's framemode=exact matches the return address the QPC detour sees.
// Captured after one call, before the DLL is loaded.
__declspec(noinline) void HostFrameTick(void)
{
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    g_frameRet = _ReturnAddress();
    g_ticks += now.QuadPart & 1;
}

// A fake input object.  `angle` and `moving` are deliberately not adjacent and
// not at the start: the probe may not assume a layout.
typedef struct
{
    unsigned long long pad0;
    unsigned int       pad1;
    unsigned char      pad2[41];
    float              angle;      // the MoveAngle stand-in
    unsigned char      pad3[9];
    volatile unsigned char moving; // GameInput.Moving stand-in
    unsigned char      pad4[37];
    float              x;
    float              y;
} FakeInput;

static FakeInput g_fake;

// The phase driver: the host owns time in the synthetic mode, so the probe's
// scan does not depend on foreground focus or SendInput.
__declspec(dllexport) volatile LONG g_phaseCell;

static unsigned long long Base(void)
{
    return (unsigned long long)GetModuleHandleA(NULL);
}

static unsigned long long RvaOfPtr(const void* p)
{
    return (unsigned long long)p - Base();
}

static void SetEnvU64(const char* name, unsigned long long v)
{
    char buf[64];
    _snprintf_s(buf, sizeof buf, _TRUNCATE, "0x%llx", v);
    SetEnvironmentVariableA(name, buf);
}

// The client's varint: 6 value bits + a sign bit in the first byte, 7-bit
// continuation groups after it.  Health values above 63 therefore take two.
static unsigned char* PutVarint(unsigned char* p, unsigned int v)
{
    unsigned char b = (unsigned char)(v & 0x3F);
    v >>= 6;
    if (v) b |= 0x80;
    *p++ = b;
    while (v)
    {
        b = (unsigned char)(v & 0x7F);
        v >>= 7;
        if (v) b |= 0x80;
        *p++ = b;
    }
    return p;
}

// ---------------------------------------------------------------------------
//  Telepathy frames.  [u32 big-endian length][payload] with a 2-byte LE id.
// ---------------------------------------------------------------------------
static int BuildMove(unsigned char* out, float x, float y)
{
    unsigned char* p = out;
    unsigned int len = 2 + 4 + 4 + 1 + 1;   // id + X + Y + varint(0) + history 0
    p[0] = (unsigned char)(len >> 24);
    p[1] = (unsigned char)(len >> 16);
    p[2] = (unsigned char)(len >> 8);
    p[3] = (unsigned char)len;
    p[4] = 0x4A; p[5] = 0x00;
    memcpy(p + 6, &x, 4);
    memcpy(p + 10, &y, 4);
    p[14] = 0x00;   // varint time
    p[15] = 0x00;   // history count
    return 4 + (int)len;
}

static int BuildHealth(unsigned char* out, int maxHp, int hp)
{
    unsigned char* p = out;
    unsigned char* body;
    unsigned int len;
    p[0] = 0; p[1] = 0; p[2] = 0; p[3] = 0;
    p[4] = 0x46; p[5] = 0x00;
    body = p + 6;
    body = PutVarint(body, (unsigned int)maxHp);
    body = PutVarint(body, (unsigned int)hp);
    len = (unsigned int)(body - (p + 4));
    p[0] = (unsigned char)(len >> 24);
    p[1] = (unsigned char)(len >> 16);
    p[2] = (unsigned char)(len >> 8);
    p[3] = (unsigned char)len;
    return 4 + (int)len;
}

// One real `Projectiles` (0x56) frame, copied byte for byte from the 5.9.0
// relay capture at relay-20261208-022116-600.log line 671 (55-byte payload).
// The offline Python decoder gives: x=117.8510 y=116.1129 angle=0.98419
// owner=9683 start=40024 amount=1.  The probe's C++ walk must agree, which is
// what "the Projectiles parser recovers the spawn" checks.
static int BuildProjectiles(unsigned char* out)
{
    static const unsigned char payload[] =
    {
        0x56, 0x00, 0x00, 0x01, 0xb7, 0xb3, 0xeb, 0x42,
        0xcf, 0x39, 0xe8, 0x42, 0x93, 0x97, 0x01, 0x98,
        0xf1, 0x04, 0x00, 0x00, 0xd6, 0xf3, 0x7b, 0x3f,
        0x2d, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01,
        0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00
    };
    unsigned int len = (unsigned int)sizeof payload;
    out[0] = (unsigned char)(len >> 24);
    out[1] = (unsigned char)(len >> 16);
    out[2] = (unsigned char)(len >> 8);
    out[3] = (unsigned char)len;
    memcpy(out + 4, payload, len);
    return 4 + (int)len;
}

// A second real frame: 3 normal projectiles *and* an aoe tail (198-byte
// payload, relay capture line 29076).  The aoe block is not reversed, but the
// three GameProjectiles precede it, so the probe must publish them and report
// the tail as skipped instead of discarding the frame.
static int BuildProjectilesAoe(unsigned char* out)
{
    static const unsigned char payload[] =
    {
        0x56, 0x00, 0x81, 0x13, 0x03, 0xa5, 0xf8, 0xe8,
        0x42, 0x92, 0x59, 0xf8, 0x42, 0xb1, 0xef, 0x01,
        0xa2, 0x99, 0x07, 0x00, 0x00, 0x4e, 0x1c, 0x82,
        0x3f, 0xbe, 0x03, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x01, 0xb9, 0x17, 0x00, 0x98, 0x05, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0xa5, 0xf8, 0xe8, 0x42, 0x92, 0x59, 0xf8,
        0x42, 0xb1, 0xef, 0x01, 0xa3, 0x99, 0x07, 0x01,
        0x00, 0x4e, 0x1c, 0x82, 0x3f, 0xbf, 0x02, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0xb9, 0x17,
        0x00, 0x98, 0x05, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x81, 0xb1, 0xe9,
        0x42, 0x6e, 0x5a, 0xeb, 0x42, 0x86, 0xec, 0x01,
        0xaa, 0x99, 0x07, 0x00, 0x00, 0xc4, 0x2b, 0xbf,
        0x40, 0x8a, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x01, 0x99, 0x10, 0x00, 0x09, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x01, 0x13, 0x2b, 0xfa, 0x42, 0x99, 0xc7,
        0xd1, 0x42, 0x80, 0xf0, 0x01, 0xb9, 0x02, 0xa8,
        0x99, 0x07, 0x00, 0xb4, 0x20, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x93, 0x15, 0x00
    };
    unsigned int len = (unsigned int)sizeof payload;
    out[0] = (unsigned char)(len >> 24);
    out[1] = (unsigned char)(len >> 16);
    out[2] = (unsigned char)(len >> 8);
    out[3] = (unsigned char)len;
    memcpy(out + 4, payload, len);
    return 4 + (int)len;
}

// The peer: accepts one connection and answers every read with a health frame.
static DWORD WINAPI PeerThread(LPVOID param)
{
    SOCKET srv = (SOCKET)(ULONG_PTR)param;
    SOCKET peer;
    unsigned char buf[1024];
    unsigned char out[256];
    int n;
    int len;

    peer = accept(srv, NULL, NULL);
    if (peer == INVALID_SOCKET) return 1;
    for (;;)
    {
        n = recv(peer, (char*)buf, sizeof buf, 0);
        if (n <= 0) break;
        if (!g_run) break;
        len = BuildHealth(out, 120, (int)((g_ticks % 100) + 20));
        send(peer, (const char*)out, len, 0);
        /* one spawn per reply: the probe must walk 0x56 under the lock and
           publish it without the state snapshot's cooperation */
        len = BuildProjectiles(out);
        send(peer, (const char*)out, len, 0);
        if ((g_ticks % 10) == 0)
        {
            len = BuildProjectilesAoe(out);
            send(peer, (const char*)out, len, 0);
        }
    }
    closesocket(peer);
    return 0;
}

static int StartSockets(SOCKET* clientOut)
{
    WSADATA wsa;
    SOCKET srv;
    SOCKET client;
    struct sockaddr_in addr;
    int addrLen = (int)sizeof addr;
    DWORD tid;
    HANDLE thread;
    int one = 1;

    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return 0;
    srv = socket(AF_INET, SOCK_STREAM, 0);
    if (srv == INVALID_SOCKET) return 0;
    setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, (const char*)&one, sizeof one);
    ZeroMemory(&addr, sizeof addr);
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    if (bind(srv, (struct sockaddr*)&addr, sizeof addr) != 0) return 0;
    if (listen(srv, 1) != 0) return 0;
    if (getsockname(srv, (struct sockaddr*)&addr, &addrLen) != 0) return 0;

    thread = CreateThread(NULL, 0, PeerThread, (LPVOID)(ULONG_PTR)srv, 0, &tid);
    if (!thread) return 0;

    client = socket(AF_INET, SOCK_STREAM, 0);
    if (client == INVALID_SOCKET) return 0;
    if (connect(client, (struct sockaddr*)&addr, sizeof addr) != 0) return 0;
    *clientOut = client;
    return 1;
}

static DWORD WINAPI WireThread(LPVOID param)
{
    SOCKET client = (SOCKET)(ULONG_PTR)param;
    unsigned char out[64];
    char drain[2048];
    int i = 0;
    int len;

    while (g_run)
    {
        /* a walking path, so the probe sees the position change */
        g_fake.x = 100.0f + (float)i * 0.25f;
        g_fake.y = -50.0f + (float)i * 0.10f;
        len = BuildMove(out, g_fake.x, g_fake.y);
        if (send(client, (const char*)out, len, 0) <= 0) break;
        if ((i % 10) == 0) recv(client, drain, sizeof drain, 0);
        i++;
        Sleep(50);
    }
    return 0;
}

static DWORD WINAPI FrameThread(LPVOID param)
{
    (void)param;
    while (g_run)
    {
        HostFrameTick();
        Sleep(5);
    }
    return 0;
}

// Walk the fake input through the four angles, then the moving transitions.
static DWORD WINAPI PhaseThread(LPVOID param)
{
    (void)param;
    Sleep(2000);
    g_fake.angle = 3.14159265358979f;    /* pi   */
    g_fake.moving = 1;
    InterlockedExchange(&g_phaseCell, 1);
    Sleep(900);

    g_fake.angle = 1.57079632679490f;    /* +pi/2 */
    InterlockedExchange(&g_phaseCell, 2);
    Sleep(900);

    g_fake.angle = -1.57079632679490f;   /* -pi/2 */
    InterlockedExchange(&g_phaseCell, 3);
    Sleep(900);

    g_fake.angle = 0.0f;                 /* the key on the +X axis */
    InterlockedExchange(&g_phaseCell, 4);
    Sleep(900);

    /* no key held: Moving must fall to 0, the angle keeps its last value */
    g_fake.moving = 0;
    InterlockedExchange(&g_phaseCell, 5);
    Sleep(4000);

    /* a key again: Moving 0 -> 1 with a known angle */
    g_fake.angle = 1.57079632679490f;
    g_fake.moving = 1;
    InterlockedExchange(&g_phaseCell, 6);
    Sleep(4000);
    InterlockedExchange(&g_phaseCell, 0);
    return 0;
}

int main(int argc, char** argv)
{
    HMODULE dll;
    unsigned long long seconds = 20;
    char logPath[MAX_PATH];
    char dllPath[MAX_PATH];
    int synth;
    SOCKET client = INVALID_SOCKET;
    HANDLE frameThread = NULL;
    HANDLE wireThread = NULL;
    HANDLE phaseThread = NULL;
    unsigned long long started;

    if (argc >= 2 && strcmp(argv[1], "--print-rvas") == 0)
    {
        HostFrameTick();
        printf("base=0x%llx frametick_rva=0x%llx frameret_rva=0x%llx "
               "phasecell_rva=0x%llx fake_lo=0x%llx fake_hi=0x%llx\n",
               Base(), RvaOfPtr((const void*)&HostFrameTick),
               g_frameRet ? RvaOfPtr((const void*)g_frameRet) : 0,
               RvaOfPtr((const void*)(ULONG_PTR)&g_phaseCell),
               (unsigned long long)&g_fake,
               (unsigned long long)&g_fake + sizeof g_fake);
        return 0;
    }
    if (argc < 4)
    {
        printf("usage: StateHost.exe --synth|--wire <DrelayState.dll> <log> [seconds]\n");
        return 1;
    }
    synth = (strcmp(argv[1], "--synth") == 0);
    if (!synth && strcmp(argv[1], "--wire") != 0)
    {
        printf("usage: StateHost.exe --synth|--wire <DrelayState.dll> <log> [seconds]\n");
        return 1;
    }
    strcpy_s(dllPath, sizeof dllPath, argv[2]);
    strcpy_s(logPath, sizeof logPath, argv[3]);
    if (argc >= 5) seconds = strtoull(argv[4], NULL, 0);
    if (!seconds) seconds = 20;

    AddVectoredExceptionHandler(1, CrashReport);

    g_fake.x = 100.0f;
    g_fake.y = -50.0f;
    g_fake.angle = 0.0f;

    /* One tick before the DLL loads gives the exact return address to configure. */
    HostFrameTick();

    SetEnvironmentVariableA("DRELAY_STATE_LOG", logPath);
    SetEnvU64("DRELAY_STATE_FRAMERIVA", RvaOfPtr((const void*)&HostFrameTick));
    SetEnvU64("DRELAY_STATE_FRAMEFNSIZE", 512);
    SetEnvU64("DRELAY_STATE_WINDOW", 1);
    SetEnvU64("DRELAY_STATE_SECONDS", seconds);
    SetEnvironmentVariableA("DRELAY_STATE_CAPTURE", "1");
    SetEnvironmentVariableA("DRELAY_STATE_DUMPWIRE", "1");
    SetEnvU64("DRELAY_STATE_DUMPWIRELIMIT", 20000);
    SetEnvironmentVariableA("DRELAY_STATE_SPAWNLOG", "1");

    if (synth)
    {
        SetEnvironmentVariableA("DRELAY_STATE_DISCOVER", "1");
        SetEnvironmentVariableA("DRELAY_STATE_DISCOVERDELAYMS", "2000");
        SetEnvU64("DRELAY_STATE_SYNTHETICPHASERVA", RvaOfPtr((const void*)(ULONG_PTR)&g_phaseCell));
        SetEnvU64("DRELAY_STATE_SCANLO", (unsigned long long)&g_fake);
        SetEnvU64("DRELAY_STATE_SCANHI", (unsigned long long)&g_fake + sizeof g_fake);
    }
    else
    {
        SetEnvironmentVariableA("DRELAY_STATE_DISCOVER", "0");
    }

    if (!StartSockets(&client))
    {
        printf("socket setup failed\n");
        return 1;
    }

    dll = LoadLibraryA(dllPath);
    if (!dll)
    {
        printf("LoadLibrary failed: %lu\n", GetLastError());
        return 1;
    }

    frameThread = CreateThread(NULL, 0, FrameThread, NULL, 0, NULL);
    wireThread  = CreateThread(NULL, 0, WireThread, (LPVOID)(ULONG_PTR)client, 0, NULL);
    if (synth) phaseThread = CreateThread(NULL, 0, PhaseThread, NULL, 0, NULL);

    /* The probe owns its own `seconds` limit and unhooks at it.  Wait past that
       before unloading: FreeLibrary while the discovery thread is still inside a
       phase wait is an access violation, and it looked like a probe fault. */
    started = GetTickCount64();
    while (GetTickCount64() - started < (seconds + 4) * 1000ULL)
        Sleep(100);

    g_run = 0;
    Sleep(1200);   /* let the probe's final drain and unhook run */

    if (phaseThread) { WaitForSingleObject(phaseThread, 3000); CloseHandle(phaseThread); }
    if (wireThread)  { WaitForSingleObject(wireThread, 3000);  CloseHandle(wireThread); }
    if (frameThread) { WaitForSingleObject(frameThread, 3000); CloseHandle(frameThread); }
    if (client != INVALID_SOCKET) closesocket(client);

    FreeLibrary(dll);
    WSACleanup();
    printf("done\n");
    return 0;
}
