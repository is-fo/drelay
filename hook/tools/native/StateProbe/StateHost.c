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
#include <stddef.h>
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
    float              speed;      // the MoveSpeed stand-in (the dodge's scale lands here)
} FakeInput;

static FakeInput g_fake;

// ---------------------------------------------------------------------------
//  A fabricated managed object graph, for the memory walk (`--world`).
//
//  The walk is the one part of the probe that needs the game's own objects, and
//  its mechanism -- find the child list by finding the player in it, filter by
//  MethodTable, read `Node.Position` -- is testable without the game by building
//  the same shape here and pointing the probe at it with `worldaddr`.
//
//  The shape mimics the game: World.Player at +0x3E8, the game-object layer at
//  +0x400, its `List<Node>` at +0x18, the list's items array, the player node and
//  the bullets, each with its MethodTable in the first qword and its position at
//  +0x14C.  The MethodTables are just addresses in this exe's image, which is
//  what the probe's range test checks.
// ---------------------------------------------------------------------------
#define FAKE_PLAYEROFF 0x3E8
#define FAKE_LAYEROFF  0x400
#define FAKE_LISTOFF   0x18
#define FAKE_NODEOFF   0x148
#define FAKE_MAXBULLETS 32
// The descriptor half of the projectile object (see StateProbe.cpp "Projectile
// descriptor read"): `Projectile.Damage` 40 bytes before the ownership run, the
// four ownership booleans, and `Desc` 8 bytes before them.  The descriptor's Size,
// Speed and Lifetime sit at the 5.8.2 offsets 0xD8/0x140/0x78, and `SetSize`'s
// copies of the size are the three floats at +0x168.
#define FAKE_DAMAGEOFF 0x138
#define FAKE_DESCOFF   0x158
#define FAKE_HITSOFF   0x160
#define FAKE_SIZEOFF   0x168
#define FAKE_NODEBYTES 0x5A8
#define FAKE_DESC_SIZE_OFF     0xD8
#define FAKE_DESC_SPEED_OFF    0x140
#define FAKE_DESC_LIFE_OFF     0x78
#define FAKE_BULLET_DAMAGE     45      /* the copied 0x56 frame's damage */
#define FAKE_BULLET_SIZE       5.0     /* Desc.Size; radius = 0.2 * size = 1.0 */
#define FAKE_BULLET_SPEED      8.5     /* Desc.Speed; the host moves at (8,3) */

// A MethodTable stand-in: the probe checks `u32 flags, u32 baseSize` at the MT,
// so the fabricated ones must look like a real MethodTable, not zeroed memory.
typedef struct
{
    unsigned int flags;
    unsigned int baseSize;
    unsigned long long related;
    unsigned long long pad[4];
} FakeMt;

static FakeMt g_mtWorld      = { 0x50000000u, 0x40u, 0 };
static FakeMt g_mtLayer      = { 0x50000000u, 0x60u, 0 };
static FakeMt g_mtList       = { 0x50000000u, 0x20u, 0 };
static FakeMt g_mtArray      = { 0x50000000u, 0x18u, 0 };
static FakeMt g_mtPlayer     = { 0x50000000u, 0x200u, 0 };
static FakeMt g_mtProjectile = { 0x50000000u, 0x180u, 0 };
// A second, STATIC class placed exactly where each spawn is announced: it collects
// learning votes just like a bullet (that is what runs 3 and B learned and why they
// published positions that never changed).  The probe must prefer the table whose
// nodes MOVE.
static FakeMt g_mtDecoy      = { 0x50000000u, 0x190u, 0 };

typedef struct
{
    unsigned long long mt;                        // +0: the MethodTable pointer
    unsigned char pad0[0xD0 - 8];                 // +8 .. +0xCF
    unsigned int serial;                          // +0xD0: read as the record id
    unsigned int serialPad;                       // +0xD4
    unsigned char pad1[FAKE_DAMAGEOFF - 0xD8];    // +0xD8 .. +0x137
    int damage;                                   // +0x138: Projectile.Damage
    unsigned char pad2[FAKE_NODEOFF - 0x13C];     // +0x13C (LocalSeedDerived) .. +0x147
    float x, y;                                   // +0x148: Node.Position
    unsigned char pad3[FAKE_DESCOFF - 0x150];     // +0x150 .. +0x157
    void* desc;                                   // +0x158: Projectile.Desc
    unsigned char hitsPlayer;                     // +0x160
    unsigned char lockRotation;                   // +0x161
    unsigned char playerOwned;                    // +0x162
    unsigned char isAbility;                      // +0x163
    unsigned char pad4[FAKE_SIZEOFF - 0x164];     // +0x164 .. +0x167
    float sizeX, sizeY, objSize;                  // +0x168: SetSize's copies of Desc.Size
    unsigned char tail[FAKE_NODEBYTES - 0x174 - 8];
    float vx, vy;                                 // the host moves it, the probe only reads
} FakeNode;

// A fabricated `DarzaCore.Data.ProjDesc`: a real MethodTable-shaped header, then the
// fields the walk reads at their 5.8.2 offsets.  `Size` is at 0xD8, `Speed` at 0x140,
// `Lifetime` at 0x78.  The walk discovers the Size offset (it is the double whose float
// value appears three times in the node) and derives the other two from it.
typedef struct
{
    unsigned long long mt;
    unsigned char bytes[0x300 - 8];
} FakeDesc;
static FakeDesc g_desc;
static FakeMt  g_mtDesc       = { 0x50000000u, 0x300u, 0 };

// The four-bool `HitsPlayer`/`lockRotation`/`PlayerOwned`/`IsAbility` run, at 0x160.
// THE MERGED WALK DOES NOT READ THESE.  The own-shot filter was reverted on 2026-12-10 (the
// guessed offset read zeros and withheld every threat); the fake still writes the run because
// it models the real object, and `SH_NOOWNER=1` leaves the object zero -- the shape that
// broke the old filter.  The surviving check is the negative control: an object with no
// boolean run must still publish its bullets.
static void FakeSetOwner(FakeNode* node, int hitsPlayer, int playerOwned)
{
    unsigned char* bytes = (unsigned char*)node;
    bytes[FAKE_HITSOFF] = (unsigned char)(hitsPlayer ? 1 : 0);
    bytes[FAKE_HITSOFF + 1] = 0;                       // lockRotation
    bytes[FAKE_HITSOFF + 2] = (unsigned char)(playerOwned ? 1 : 0);
    bytes[FAKE_HITSOFF + 3] = 0;                       // IsAbility
}

// The fabricated descriptor.  `SH_NODESC=1` leaves the node's `Desc` null, which is the
// version-1 shape: bullets must still publish, with `rad=0 dmg=0`.
static void FakeBuildDesc(void)
{
    unsigned char* p = (unsigned char*)&g_desc;
    double size = FAKE_BULLET_SIZE;
    double speed = FAKE_BULLET_SPEED;
    double life = 2.5;
    memset(p, 0, sizeof g_desc);
    g_desc.mt = (unsigned long long)(ULONG_PTR)&g_mtDesc;
    memcpy(p + FAKE_DESC_SIZE_OFF, &size, 8);
    memcpy(p + FAKE_DESC_SPEED_OFF, &speed, 8);
    memcpy(p + FAKE_DESC_LIFE_OFF, &life, 8);
}

typedef struct
{
    unsigned long long mt;
    void* items;                           // +8
    int size;                              // +0x10
    int version;                           // +0x14
} FakeList;

typedef struct
{
    unsigned long long mt;
    int len;                               // +8
    int pad;                               // +12
    void* elem[FAKE_MAXBULLETS + 1];       // +16
} FakeArray;

typedef struct
{
    unsigned long long mt;
    unsigned char pad[FAKE_LISTOFF - 8];
    void* list;                            // +0x18: Node._children
    unsigned char tail[64];
} FakeLayer;

// The scene hop the movement integrator walks: `World+0x278 -> GameScene+0x2D0 -> GameInput`.
// The AOT build has no reflection, so the probe reads the player's own input through these
// two hops; the offline host fabricates them so the read (and the shared-block publish) is
// covered without a client. `FakeScene.input` sits at the measured `GameScene+0x2D0`.
typedef struct
{
    unsigned char pad[0x2D0];
    void* input;
} FakeScene;

typedef struct
{
    unsigned long long mt;
    unsigned char pad0[0x278 - 8];
    void* scene;                           // +0x278: World.GameScene
    unsigned char pad1[FAKE_PLAYEROFF - 0x278 - 8];
    void* player;                          // +0x3E8: World.Player
    unsigned char pad2[FAKE_LAYEROFF - FAKE_PLAYEROFF - 8];
    void* layer;                           // +0x400: World.GameObjectLayer
} FakeWorld;

static FakeWorld g_world;
static FakeScene g_scene;
static FakeLayer g_layer;
static FakeList  g_list;
static FakeArray g_array;
static FakeNode  g_playerNode;
static FakeNode  g_dummyNode;    /* stands in for World.Player when SH_NOPLAYER=1 */
static FakeNode  g_bullets[FAKE_MAXBULLETS];
static FakeNode  g_decoys[FAKE_MAXBULLETS];   /* static; same position as each bullet */
static volatile LONG g_bulletCount;
static volatile float g_spawnX = 117.8510f;   /* the captured spawn's position */
static volatile float g_spawnY = 116.1129f;

// A SECOND world, for the zone-change scenario.  The real client hands the
// movement integrator a new `World*` on a zone transition and frees the old
// object; the probe used to latch the first pointer and go blind.  `SH_WORLDSWAP=1`
// makes the fake integrator start passing this one once the MethodTable has had
// time to be learned (`g_swapTick`).
static FakeWorld g_world2;
static FakeLayer g_layer2;
static FakeList  g_list2;
static FakeArray g_array2;
static FakeNode  g_playerNode2;
static FakeNode  g_bullets2[FAKE_MAXBULLETS];
static volatile LONG g_bulletCount2;
static FakeWorld* g_activeWorld = &g_world;
static volatile LONG g_worldSwaps;
static int g_frozen = 0;         // SH_FROZEN=1: bullets never move (velocity must read 0)
static int g_noDecoy = 0;        // SH_NODECOY=1: no static competing class
static int g_ownProj = 0;        // SH_OWNPROJ=1: the first bullet is player-owned
static int g_noOwner = 0;        // SH_NOOWNER=1: no boolean run at all (the 12-09 bug)
static int g_noDesc = 0;         // SH_NODESC=1: no descriptor pointer (the version-1 shape)
static int g_lateSpawn = 0;      // SH_LATESPAWN=1: announce ~150 ms AFTER creating the node
static int g_announceTick = -1;  // frame tick at which to announce the pending spawn
static SOCKET g_peerSock = INVALID_SOCKET;

// Announce one spawn on the socket the probe is hooked to (server -> client).
static int BuildProjectiles(unsigned char* out);   /* defined with the frame builders */
static void FakeAnnounceSpawn(void)
{
    unsigned char out[256];
    int len;
    if (g_peerSock == INVALID_SOCKET) return;
    len = BuildProjectiles(out);
    send(g_peerSock, (const char*)out, len, 0);
}

// The probe hooks this exactly like the client's movement integrator when
// `SH_WORLDHOOK=1`: the world it is handed is the world the walk must read.
static volatile float g_integratorSum;
__declspec(noinline) void HostIntegrator(void* world, float logicDt, float frameDt)
{
    g_integratorSum += logicDt + frameDt + (float)((unsigned long long)world & 1ull);
}

static void InitFakeWorld(void)
{
    int i;
    g_world.mt = (unsigned long long)(ULONG_PTR)&g_mtWorld;
    g_world.player = &g_playerNode;
    g_world.layer = &g_layer;
    // The input chain the detour resolves, with known values so the log says what was read.
    g_scene.input = &g_fake;
    g_fake.speed = 0.7f;             /* the MoveSpeed stand-in */
    g_world.scene = &g_scene;

    g_layer.mt = (unsigned long long)(ULONG_PTR)&g_mtLayer;
    g_layer.list = &g_list;

    g_list.mt = (unsigned long long)(ULONG_PTR)&g_mtList;
    g_list.items = &g_array;
    g_list.size = 1;
    g_list.version = 0;

    g_array.mt = (unsigned long long)(ULONG_PTR)&g_mtArray;
    g_array.len = 1;
    g_array.elem[0] = &g_playerNode;

    g_playerNode.mt = (unsigned long long)(ULONG_PTR)&g_mtPlayer;
    g_playerNode.x = g_fake.x;
    g_playerNode.y = g_fake.y;

    // A second, valid-looking node that is NOT in the layer. Pointing
    // World.Player at it emulates the build where the player offset is wrong:
    // discovery must then fall back to the position witness.
    g_dummyNode.mt = (unsigned long long)(ULONG_PTR)&g_mtPlayer;
    g_dummyNode.x = 999.0f;
    g_dummyNode.y = 999.0f;
    {
        char noplayer[16];
        if (GetEnvironmentVariableA("SH_NOPLAYER", noplayer, sizeof noplayer) > 0 &&
            noplayer[0] == '1')
        {
            g_world.player = &g_dummyNode;
        }
    }

    if (!g_noDesc) FakeBuildDesc();

    for (i = 0; i < FAKE_MAXBULLETS; i++)
    {
        g_bullets[i].mt = (unsigned long long)(ULONG_PTR)&g_mtProjectile;
        g_bullets[i].serial = 0x1000u + (unsigned int)i;
        g_bullets[i].x = -1000.0f;
        g_bullets[i].y = -1000.0f;
        g_bullets[i].vx = 0.0f;
        g_bullets[i].vy = 0.0f;
        g_bullets[i].damage = g_noDesc ? 0 : FAKE_BULLET_DAMAGE;
        g_bullets[i].desc = g_noDesc ? NULL : (void*)&g_desc;
        g_bullets[i].sizeX = g_noDesc ? 0.0f : (float)FAKE_BULLET_SIZE;
        g_bullets[i].sizeY = g_bullets[i].sizeX;
        g_bullets[i].objSize = g_bullets[i].sizeX;
        FakeSetOwner(&g_bullets[i],
                     g_noOwner ? 0 : (i == 0 && g_ownProj ? 0 : 1),
                     g_noOwner ? 0 : (i == 0 && g_ownProj ? 1 : 0));
        g_decoys[i].mt = (unsigned long long)(ULONG_PTR)&g_mtDecoy;
        g_decoys[i].serial = 0x2000u + (unsigned int)i;
        g_decoys[i].x = -1000.0f;
        g_decoys[i].y = -1000.0f;
    }
}

// One new bullet at the position the right side of the socket just announced:
// that is exactly the correlation the probe's learning pass looks for.
static void FakeAddBullet(void)
{
    LONG n = g_bulletCount;
    if (n >= FAKE_MAXBULLETS) return;
    g_bullets[n].x = g_spawnX;
    g_bullets[n].y = g_spawnY;
    g_bullets[n].vx = 8.0f;
    g_bullets[n].vy = 3.0f;
    /* The decoy sits exactly at the spawn point and never moves: it is the shape
       that fooled runs 3 and B into learning a static MethodTable. */
    g_decoys[n].x = g_spawnX;
    g_decoys[n].y = g_spawnY;
    g_decoys[n].vx = 0.0f;
    g_decoys[n].vy = 0.0f;
    if (g_noDecoy)
    {
        /* Control runs: no static class to compete with the real one. */
        g_array.elem[n + 1] = &g_bullets[n];
        g_array.len = (int)n + 2;
        g_list.size = (int)n + 2;
        InterlockedIncrement(&g_bulletCount);
        return;
    }
    g_array.elem[(n * 2) + 1] = &g_decoys[n];
    g_array.elem[(n * 2) + 2] = &g_bullets[n];
    g_array.len = (int)(n * 2) + 3;
    g_list.size = (int)(n * 2) + 3;
    InterlockedIncrement(&g_bulletCount);
}

static void FakeStep(float dt)
{
    LONG n = g_bulletCount;
    LONG i;
    if (!g_frozen)
    {
        for (i = 0; i < n; i++)
        {
            g_bullets[i].x += g_bullets[i].vx * dt;
            g_bullets[i].y += g_bullets[i].vy * dt;
        }
        for (i = 0; i < g_bulletCount2; i++)
        {
            g_bullets2[i].x += g_bullets2[i].vx * dt;
            g_bullets2[i].y += g_bullets2[i].vy * dt;
        }
    }
    g_playerNode.x = g_fake.x;
    g_playerNode.y = g_fake.y;
    g_playerNode2.x = g_fake.x;
    g_playerNode2.y = g_fake.y;
}

// The second world: same shape (same MethodTables -- one type per process), a
// different player node and a different layer, with two bullets already alive so
// the walk has something to publish from its first tick after the swap.
static void FakeInitWorld2(void)
{
    int i;
    g_world2.mt = (unsigned long long)(ULONG_PTR)&g_mtWorld;
    g_world2.player = &g_playerNode2;
    g_world2.layer = &g_layer2;
    g_world2.scene = &g_scene;

    g_layer2.mt = (unsigned long long)(ULONG_PTR)&g_mtLayer;
    g_layer2.list = &g_list2;

    g_list2.mt = (unsigned long long)(ULONG_PTR)&g_mtList;
    g_list2.items = &g_array2;
    g_list2.size = 3;
    g_list2.version = 0;

    g_array2.mt = (unsigned long long)(ULONG_PTR)&g_mtArray;
    g_array2.len = 3;

    g_playerNode2.mt = (unsigned long long)(ULONG_PTR)&g_mtPlayer;
    g_playerNode2.x = g_fake.x;
    g_playerNode2.y = g_fake.y;
    g_array2.elem[0] = &g_playerNode2;

    for (i = 0; i < 2; i++)
    {
        g_bullets2[i].mt = (unsigned long long)(ULONG_PTR)&g_mtProjectile;
        g_bullets2[i].serial = 0x3000u + (unsigned int)i;
        g_bullets2[i].x = 120.0f + (float)i * 3.0f;
        g_bullets2[i].y = 100.0f + (float)i * 2.0f;
        g_bullets2[i].vx = 8.0f;
        g_bullets2[i].vy = 3.0f;
        FakeSetOwner(&g_bullets2[i], 1, 0);
        g_array2.elem[i + 1] = &g_bullets2[i];
    }
    g_bulletCount2 = 2;
}

// A zone transition, as the client performs it: a new World object, and the
// integrator starts being called with it.  The old world stays mapped here (the
// probe must stop reading it, not crash on it).
static void FakeSwapWorld(void)
{
    FakeInitWorld2();
    g_activeWorld = &g_world2;
    InterlockedIncrement(&g_worldSwaps);
}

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

static int EnvFlag(const char* name)
{
    char v[16];
    return GetEnvironmentVariableA(name, v, sizeof v) > 0 && v[0] == '1';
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

// One real `ProjHit` (0x66) frame, copied byte for byte from the 5.9.0 relay
// capture at relay-20261208-022116-600.log (`[Game_Slave#4 C->S] ... id=0x66`).
// The offline decoder gives: Time=430590, ProjectileId=123671, ObjectId=454238,
// PlayerProj=false, and the walk consumes the payload exactly.  The probe's C++
// hit walk must agree, which is what "the hit parser recovers the projectile
// id" checks.
static int BuildProjHit(unsigned char* out)
{
    static const unsigned char payload[] =
    {
        0x66, 0x00, 0xbe, 0xc7, 0x34, 0x97, 0x8c, 0x0f,
        0x9e, 0xb9, 0x37, 0x00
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
    g_peerSock = peer;
    for (;;)
    {
        n = recv(peer, (char*)buf, sizeof buf, 0);
        if (n <= 0) break;
        if (!g_run) break;
        len = BuildHealth(out, 120, (int)((g_ticks % 100) + 20));
        send(peer, (const char*)out, len, 0);
        if (g_lateSpawn) continue;   /* the frame thread announces, after the node exists */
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
    g_peerSock = INVALID_SOCKET;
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
        /* a hit every third tick: the probe must decode it under the same lock
           and publish it to drelayHits and the log */
        if ((i % 3) == 1)
        {
            len = BuildProjHit(out);
            if (send(client, (const char*)out, len, 0) <= 0) break;
        }
        /* Drain every iteration: the probe only decodes a spawn frame when it is
           inside recv(), and a 500 ms drain made the newest spawn record 0.6 s old
           when the node appeared -- older than the learning pass's age window. */
        recv(client, drain, sizeof drain, 0);
        i++;
        Sleep(50);
    }
    return 0;
}

static int g_worldMode = 0;
static int g_worldHook = 0;      // SH_WORLDHOOK=1: hook HostIntegrator, like the client
static int g_worldSwap = 0;      // SH_WORLDSWAP=1: a zone change partway through
static int g_swapTick = 620;     // after the MethodTable is normally learned

static DWORD WINAPI FrameThread(LPVOID param)
{
    int ticks = 0;
    unsigned long long last = 0;
    (void)param;
    while (g_run)
    {
        LARGE_INTEGER now;
        float dt = 0.005f;
        QueryPerformanceCounter(&now);
        if (last && now.QuadPart > (LONGLONG)last)
        {
            LARGE_INTEGER f;
            QueryPerformanceFrequency(&f);
            dt = (float)((double)(now.QuadPart - (LONGLONG)last) / (double)f.QuadPart);
            if (dt < 0.0005f || dt > 0.2f) dt = 0.005f;
        }
        last = (unsigned long long)now.QuadPart;
        /* The probe's memory walk runs inside this QPC call, on this thread. */
        HostFrameTick();
        if (g_worldMode)
        {
            /* With the hook installed the walk runs from the detour instead (the
               frame anchor stands down), which is the live path: the World* comes
               in as the integrator's first argument. */
            if (g_worldHook) HostIntegrator((void*)g_activeWorld, dt, dt);
            FakeStep(dt);
            ticks++;
            if ((ticks % 80) == 0)
            {
                /* The spawn is announced by the peer thread's reply (drained every
                   ~50 ms by the wire thread), and the node is created here: the
                   node is then seen for the first time within ~0.1 s of a spawn
                   record, which is the real relationship. */
                FakeAddBullet();
                if (g_lateSpawn) g_announceTick = ticks + 9;   /* ~150 ms later */
            }
            if (g_announceTick > 0 && ticks >= g_announceTick)
            {
                g_announceTick = -1;
                FakeAnnounceSpawn();
            }
            if (g_worldSwap && ticks == g_swapTick) FakeSwapWorld();
        }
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
    int world;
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
        printf("usage: StateHost.exe --synth|--wire|--world <DrelayState.dll> <log> [seconds]\n");
        return 1;
    }
    synth = (strcmp(argv[1], "--synth") == 0);
    world = (strcmp(argv[1], "--world") == 0);
    if (!synth && !world && strcmp(argv[1], "--wire") != 0)
    {
        printf("usage: StateHost.exe --synth|--wire|--world <DrelayState.dll> <log> [seconds]\n");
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
    SetEnvironmentVariableA("DRELAY_STATE_HITLOG", "1");

    if (synth)
    {
        SetEnvironmentVariableA("DRELAY_STATE_DISCOVER", "1");
        SetEnvironmentVariableA("DRELAY_STATE_DISCOVERDELAYMS", "2000");
        SetEnvU64("DRELAY_STATE_SYNTHETICPHASERVA", RvaOfPtr((const void*)(ULONG_PTR)&g_phaseCell));
        SetEnvU64("DRELAY_STATE_SCANLO", (unsigned long long)&g_fake);
        SetEnvU64("DRELAY_STATE_SCANHI", (unsigned long long)&g_fake + sizeof g_fake);
    }
    else if (world)
    {
        // The memory walk against a fabricated object graph. No discovery scan:
        // the probe is pointed at the world it must read.
        if (EnvFlag("SH_OWNPROJ")) g_ownProj = 1;
        if (EnvFlag("SH_NOOWNER")) g_noOwner = 1;
        if (EnvFlag("SH_NODESC")) g_noDesc = 1;
        InitFakeWorld();
        g_worldMode = 1;
        SetEnvironmentVariableA("DRELAY_STATE_DISCOVER", "0");
        SetEnvU64("DRELAY_STATE_WORLDADDR", (unsigned long long)(ULONG_PTR)&g_world);
        SetEnvironmentVariableA("DRELAY_STATE_PROJMEM", "1");
        SetEnvironmentVariableA("DRELAY_STATE_PROJFIND", "1");
        SetEnvironmentVariableA("DRELAY_STATE_PROJDUMP", "1");
        SetEnvironmentVariableA("DRELAY_STATE_PROJSTRIDE", "1");
        if (EnvFlag("SH_WORLDHOOK"))
        {
            // The live path: the walk is driven from a detour that receives a
            // World* argument, so a new World (a zone change) is observable.
            g_worldHook = 1;
            SetEnvironmentVariableA("DRELAY_STATE_HOOK", "1");
            SetEnvU64("DRELAY_STATE_HOOKRVA", RvaOfPtr((const void*)&HostIntegrator));
            // The fake input's own field offsets: the probe reads the player's input through
            // World+0x278 -> scene+0x2D0 -> these three, exactly as it does live.
            g_fake.angle = 1.25f;    /* 0x3F A0 00 00 */
            g_fake.moving = 1;
            SetEnvU64("DRELAY_STATE_ANGLEOFF", (unsigned long long)offsetof(FakeInput, angle));
            SetEnvU64("DRELAY_STATE_MOVINGOFF", (unsigned long long)offsetof(FakeInput, moving));
            SetEnvU64("DRELAY_STATE_SPEEDOFF", (unsigned long long)offsetof(FakeInput, speed));
        }
        if (EnvFlag("SH_WORLDSWAP")) g_worldSwap = 1;
        if (EnvFlag("SH_FROZEN")) g_frozen = 1;
        if (EnvFlag("SH_NODECOY")) g_noDecoy = 1;
        if (EnvFlag("SH_LATESPAWN")) g_lateSpawn = 1;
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
