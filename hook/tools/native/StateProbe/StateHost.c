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
#include <stdarg.h>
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
    unsigned char      pad5[7];
    volatile unsigned char shooting;   // GameInput.Shooting stand-in (the attack actuator)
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
// The field half of the projectile object, at the offsets the 2026-12-10 live runs
// MEASURED (see StateProbe.cpp "Projectile field read").  The AOT layout is NOT the
// 5.8.2 declaration order: the class's booleans are packed into a hole near the end of
// the object and `Damage`/`Radius` live elsewhere.  Modelling that shape is the point --
// the previous fake modelled the declaration order, so its discovery test passed while
// the real client never adopted anything.
#define FAKE_SIZE0OFF  0x164     /* SetSize's Size.X copy */
#define FAKE_SIZE1OFF  0x168     /* SetSize's Size.Y copy */
#define FAKE_OBJSIZEOFF 0x314    /* SetSize's ObjSize copy */
#define FAKE_RADIUSOFF 0x328     /* Projectile.Radius = 0.2 * size */
#define FAKE_DAMAGEOFF 0x510     /* Projectile.Damage (the 0x56 spawn's dmg) */
#define FAKE_SEEDOFF   0x55C     /* Projectile.LocalSeedDerived */
#define FAKE_HITSOFF   0x55E     /* Projectile.HitsPlayer */
#define FAKE_LOCKOFF   0x55F     /* Projectile.lockRotation */
#define FAKE_CRITOFF   0x560     /* Projectile.CriticalHit */
#define FAKE_OWNEDOFF  0x561     /* Projectile.PlayerOwned */
#define FAKE_ABILITYOFF 0x562    /* Projectile.IsAbility */
#define FAKE_NODEBYTES 0x5C0
// The auto-aim / attack-actuator fixture lives in the projectile tail: the probe is
// told these offsets (they are NOT the live 0x790/0x84B), so the ini/env wiring is
// exercised too, not only the write.  The shapes are the ones that matter: a float
// that starts at 0 (no gear affix) and a byte that starts at 0 and becomes 1 when
// the client consumes Shooting.
#define FAKE_AIMASSISTOFF 0x570
#define FAKE_ATTACKINGOFF 0x574
#define FAKE_BULLET_SIZE 5.0f    /* Desc.Size; radius = 0.2 * size */
#define FAKE_BULLET_SPEED 8.5    /* kept for the velocity fixture's documentation */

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
static FakeMt g_mtProjectile = { 0x50000000u, 0x5C0u, 0 };
// ^ the MEASURED Projectile base size (0x5c0): the walk dumps the whole class past the
//   old 0x180 cap, so the fabricated class must be that big or the test proves nothing
//   about the extension.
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
    unsigned char pad1[FAKE_NODEOFF - 0xD8];      // +0xD8 .. +0x147
    float x, y;                                   // +0x148: Node.Position
    unsigned char pad2[FAKE_SIZE0OFF - 0x150];    // +0x150 .. +0x163
    float sizeX;                                  // +0x164: SetSize's Size.X
    float sizeY;                                  // +0x168: SetSize's Size.Y
    // The trap the live node carries: a repeated 0.5 next to a 0.1, which is also
    // 0.2 * a repeated float.  Only a second, DIFFERENT size can reject it.
    float trap[4];                                // +0x16C: 0.5 x4
    float trapRadius;                             // +0x17C: 0.1
    unsigned char pad3[FAKE_OBJSIZEOFF - 0x180];
    float objSize;                                // +0x314: SetSize's ObjSize copy
    unsigned char pad4[FAKE_RADIUSOFF - 0x318];
    float radius;                                 // +0x328: Projectile.Radius
    unsigned char pad5[FAKE_DAMAGEOFF - 0x32C];
    int damage;                                   // +0x510: Projectile.Damage
    unsigned char pad6[FAKE_SEEDOFF - 0x514];
    unsigned char localSeed;                      // +0x55C
    unsigned char pad7[FAKE_HITSOFF - FAKE_SEEDOFF - 1];
    unsigned char hitsPlayer;                     // +0x55E
    unsigned char lockRotation;                   // +0x55F
    unsigned char criticalHit;                    // +0x560
    unsigned char playerOwned;                    // +0x561
    unsigned char isAbility;                      // +0x562
    unsigned char padTail[FAKE_AIMASSISTOFF - FAKE_ABILITYOFF - 1];
    float aimAssist;                              // +0x570: Player.AimAssist stand-in (starts 0)
    unsigned char attacking;                      // +0x574: Player.Attacking stand-in
    unsigned char tail[FAKE_NODEBYTES - FAKE_ATTACKINGOFF - 1 - 8];
    float vx, vy;                                 // the host moves it, the probe only reads
} FakeNode;

// The ownership bytes, at the offsets the live dumps measured.  `SH_NOOWNER=1` leaves
// them zero -- the shape that must NOT become a filter (the 2026-12-09 outage).
static void FakeSetOwner(FakeNode* node, int hitsPlayer, int playerOwned)
{
    unsigned char* bytes = (unsigned char*)node;
    bytes[FAKE_SEEDOFF] = (unsigned char)(playerOwned ? 1 : 0);   // LocalSeedDerived
    bytes[FAKE_HITSOFF] = (unsigned char)(hitsPlayer ? 1 : 0);
    bytes[FAKE_LOCKOFF] = 0;                                      // lockRotation
    bytes[FAKE_CRITOFF] = 0;                                      // CriticalHit
    bytes[FAKE_OWNEDOFF] = (unsigned char)(playerOwned ? 1 : 0);
    bytes[FAKE_ABILITYOFF] = 0;                                   // IsAbility
}

// `SetSize`'s three copies of the size and the radius `UpdateRadius` derives from it.
// All three copies and the radius are written, because the discovery validates
// `radius == 0.2 * size` against the copies the SAME object carries.
static void FakeSetSize(FakeNode* node, float size)
{
    node->sizeX = size;
    node->sizeY = size;
    node->objSize = size;
    node->radius = size * 0.2f;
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
    void* elem[(FAKE_MAXBULLETS * 2) + 2]; // +16: the player + a decoy and a bullet per shot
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
static volatile float g_spawnX = 117.8510f;   /* the next spawn's position */
static volatile float g_spawnY = 116.1129f;
// The last announcement the peer thread put on the wire.  The frame thread creates
// each node AT that announcement, which is the real order (spawn packet, then the
// client's node) and what makes a node "explained" by a young spawn.
static volatile float g_lastSpawnX = 117.8510f;
static volatile float g_lastSpawnY = 116.1129f;
static volatile int   g_lastSpawnOk = 0;
static volatile int   g_lastSpawnDamage = 45;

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
static int g_noFields = 0;       // SH_NOFIELDS=1: no radius/damage bytes (the fail-open shape)
static int g_lateSpawn = 0;      // SH_LATESPAWN=1: announce ~150 ms AFTER creating the node
// SH_SAMESIZEHEAD=1: the first `FAKE_HEAD_SAMEBULLETS` bullets all carry ONE size and only
// the later ones carry a different one.  That is the shape of the 2026-12-10 20:06 live run:
// the walk's first four bullets were the same four nodes every walk, so a radius search that
// billed a READ (instead of a distinct bullet) spent its whole budget on them and never saw
// the second size.  The probe must adopt the disc once the later bullets exist.
#define FAKE_HEAD_SAMEBULLETS 10
static int g_sameSizeHead = 0;
static int g_announceTick = -1;  // frame tick at which to announce the pending spawn
static SOCKET g_peerSock = INVALID_SOCKET;

// SH_MAPGRID=1: reuse --world to drive the collision-grid fixture.  The peer sends
// a fixed sequence of `MapInfo`/`Tiles` packets and the frame thread checks the
// published `drelayMapGrid` block against known cells (see the fixture section).
static int g_mapGrid = 0;
static char g_mapGridOut[MAX_PATH];   // `<log>.mapgrid`: the fixture PASS/FAIL lines
static unsigned int g_mgGenA = 0;
static int g_mgGenAValid = 0;

// Announce one spawn on the socket the probe is hooked to (server -> client).
static int BuildProjectiles(unsigned char* out);   /* defined with the frame builders */
// Pick the next spawn's position and rolled damage, remember them as "the last thing
// the wire said", and build the frame.  The frame thread creates each node from that
// remembered announcement.
static int g_spawnSeq = 0;
static int FakeSpawnDamage(void);
static void FakePickSpawn(void)
{
    g_spawnX = 117.8510f + (float)(g_spawnSeq % 5) * 3.0f;
    g_spawnY = 116.1129f + (float)(g_spawnSeq % 3) * 3.0f;
    g_spawnSeq++;
    g_lastSpawnX = g_spawnX;
    g_lastSpawnY = g_spawnY;
    g_lastSpawnDamage = FakeSpawnDamage();
    g_lastSpawnOk = 1;
}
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
static int g_worldHook = 0;      // SH_WORLDHOOK=1: hook HostIntegrator, like the client
static volatile float g_integratorSum;
__declspec(noinline) void HostIntegrator(void* world, float logicDt, float frameDt)
{
    g_integratorSum += logicDt + frameDt + (float)((unsigned long long)world & 1ull);
    // THE CLIENT'S OWN LAW, MODELLED: `Player.Attacking = GameInput.Shooting && !KnockedUp`
    // is read inside the integrator after its entry, so a write the probe makes at the
    // entry is what this reads.  The fixture therefore proves the ORDER (write before the
    // client's read) and not just that a byte was written somewhere.
    if (g_worldHook && world)
    {
        void* player = ((FakeWorld*)world)->player;
        if (player)
            ((unsigned char*)player)[FAKE_ATTACKINGOFF] =
                (g_fake.shooting != 0) ? 1 : 0;
    }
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

    for (i = 0; i < FAKE_MAXBULLETS; i++)
    {
        g_bullets[i].mt = (unsigned long long)(ULONG_PTR)&g_mtProjectile;
        g_bullets[i].serial = 0x1000u + (unsigned int)i;
        g_bullets[i].x = -1000.0f;
        g_bullets[i].y = -1000.0f;
        g_bullets[i].vx = 0.0f;
        g_bullets[i].vy = 0.0f;
        // The trap pair the live node carries: 0.5 repeated four times and 0.1 next to
        // it.  0.1 is also 0.2 * 0.5, so a radius discovery that does not require two
        // DIFFERENT sizes would adopt the trap.
        g_bullets[i].trap[0] = 0.5f;
        g_bullets[i].trap[1] = 0.5f;
        g_bullets[i].trap[2] = 0.5f;
        g_bullets[i].trap[3] = 0.5f;
        g_bullets[i].trapRadius = 0.1f;
        if (g_noFields)
        {
            g_bullets[i].damage = 0;
            FakeSetSize(&g_bullets[i], 0.0f);
        }
        else
        {
            g_bullets[i].damage = 0;
            if (g_sameSizeHead)
            {
                // Slots spawn in index order, so the head slots are the first bullets the
                // walk ever sees.  Size A for the head, size B after it.
                FakeSetSize(&g_bullets[i],
                            FAKE_BULLET_SIZE + (i < FAKE_HEAD_SAMEBULLETS ? 0.0f : 1.0f));
            }
            else
            {
                FakeSetSize(&g_bullets[i], FAKE_BULLET_SIZE + (float)(i % 3));
            }
        }
        FakeSetOwner(&g_bullets[i],
                     g_noOwner ? 0 : (i == 0 && g_ownProj ? 0 : 1),
                     g_noOwner ? 0 : (i == 0 && g_ownProj ? 1 : 0));
        if (g_noOwner) g_bullets[i].localSeed = 0;
        g_decoys[i].mt = (unsigned long long)(ULONG_PTR)&g_mtDecoy;
        g_decoys[i].serial = 0x2000u + (unsigned int)i;
        g_decoys[i].x = -1000.0f;
        g_decoys[i].y = -1000.0f;
    }
}

// The rolled damage a shot carries, on a slow rotation.  The peer thread patches each
// 0x56 frame with this value and the node copies the last one it saw, so a node and the
// young announcement that explains it carry the SAME damage -- which is what the damage
// discovery validates against, and why two DIFFERENT damages eventually vote.  2.5 s is
// slow enough that a node is never created across a change from its announcement, and
// short enough that a 14 s offline run sees all four values.
static int FakeSpawnDamage(void)
{
    return 40 + 5 * (int)((GetTickCount64() / 2500) % 4);
}

// One new bullet at the position the right side of the socket just announced:
// that is exactly the correlation the probe's learning pass looks for.
static void FakeAddBullet(void)
{
    LONG n = g_bulletCount;
    int own;
    float x;
    float y;
    if (n >= FAKE_MAXBULLETS) return;
    /* SH_OWNPROJ: every third shot is the player's own predicted projectile, which the
       server NEVER announces.  It sits away from every spawn so no young announcement
       can explain it -- the contrast the ownership discovery votes on. */
    own = (g_ownProj && (n % 3) == 0);
    if (own)
    {
        x = 400.0f + (float)n * 3.0f;
        y = 400.0f;
    }
    else if (g_lateSpawn)
    {
        /* The node exists FIRST and the announcement follows ~150 ms later, at the
           position this node was created at. */
        x = g_spawnX;
        y = g_spawnY;
    }
    else if (g_lastSpawnOk)
    {
        x = g_lastSpawnX;
        y = g_lastSpawnY;
    }
    else
    {
        x = 300.0f + (float)n * 3.0f;
        y = 300.0f;
    }
    g_bullets[n].x = x;
    g_bullets[n].y = y;
    g_bullets[n].vx = 8.0f;
    g_bullets[n].vy = 3.0f;
    if (!g_noFields)
    {
        g_bullets[n].damage = (own || !g_lastSpawnOk) ? FakeSpawnDamage() : g_lastSpawnDamage;
    }
    if (!g_noOwner)
    {
        FakeSetOwner(&g_bullets[n], own ? 0 : 1, own ? 1 : 0);
    }
    /* The decoy sits exactly at the spawn point and never moves: it is the shape
       that fooled runs 3 and B into learning a static MethodTable. */
    g_decoys[n].x = x;
    g_decoys[n].y = y;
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
        if (!g_noFields)
        {
            g_bullets2[i].damage = FakeSpawnDamage();
            FakeSetSize(&g_bullets2[i], FAKE_BULLET_SIZE + (float)i);
        }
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
// owner=9683 start=40024 amount=1, damage=45.  The probe's C++ walk must agree,
// which is what "the Projectiles parser recovers the spawn" checks.
//
// The position and the rolled damage are PATCHED for every later frame: the fake
// client creates each bullet at the position of its own announcement, and the
// damage rotates slowly so a node and the announcement that explains it agree
// (that agreement is what the damage discovery validates against).
static int BuildProjectiles(unsigned char* out)
{
    static const unsigned char base[] =
    {
        0x56, 0x00, 0x00, 0x01, 0xb7, 0xb3, 0xeb, 0x42,
        0xcf, 0x39, 0xe8, 0x42, 0x93, 0x97, 0x01, 0x98,
        0xf1, 0x04, 0x00, 0x00, 0xd6, 0xf3, 0x7b, 0x3f,
        0x2d, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01,
        0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00
    };
    unsigned char payload[sizeof base];
    unsigned int len = (unsigned int)sizeof base;
    float x = g_spawnX;
    float y = g_spawnY;
    memcpy(payload, base, len);
    memcpy(payload + 4, &x, 4);
    memcpy(payload + 8, &y, 4);
    payload[24] = (unsigned char)FakeSpawnDamage();   // the damage varint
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

// ---------------------------------------------------------------------------
//  Collision-grid fixture (SH_MAPGRID=1, reusing --world).
//
//  The probe's `drelayMapGrid` producer is driven from the wire only: a peer that
//  sends `MapInfo` (0x05) and `Tiles` (0x0A) packets exactly as the real server
//  does, and a reader that opens the block and checks known cells.  The cells
//  are chosen to cover the two rules that are easy to get wrong:
//
//    * World A has (90,50)=5, then a SECOND Tiles packet clears (91,50) -- a
//      listed tile with no collision run must clear a wall (World.cs applies
//      EVERY tile), and the collision count must follow;
//    * World B is a NEW MapInfo, so the old walls must be gone: (90,50) reads 0
//      even though world A had a wall there.
//
//  One extra zero-collision tile in A1 (80,45) is emitted after (100,55), which
//  exercises a NEGATIVE dX/dY in the running accumulator without changing any
//  asserted cell.
// ---------------------------------------------------------------------------
typedef struct
{
    int x;
    int y;
    int collision;
} MgFixtureTile;

// The probe's block layout, mirrored byte for byte.  The host opens the mapping
// itself, so it has to agree with the producer's static_asserts (StateProbe.cpp).
typedef struct
{
    unsigned int magic;
    unsigned int version;
    unsigned int pid;
    unsigned int pad0;
    volatile long long seq;
    volatile long long frames;
    volatile int present;
    volatile int width;
    volatile int height;
    volatile int originX;
    volatile int originY;
    volatile int mapWidth;
    volatile int mapHeight;
    volatile unsigned int generation;
    volatile unsigned int windowGeneration;
    volatile unsigned int pad1;
    volatile long long mapInfoFrames;
    volatile long long tileFrames;
    volatile long long tileRejected;
    volatile long long collisionCells;
    volatile long long lastTileQpc;
    volatile int windowChanges;
    volatile int tilesBeforeMap;
    volatile int lastReject;
    volatile int pad2;
    unsigned char cells[128 * 128];
} MgShared;

// Compile-time proof that the mirror is the producer's 128-byte header + 16384 cells.
typedef char MgSharedSizeCheck[(sizeof(MgShared) == 128 + 128 * 128) ? 1 : -1];

#define MG_FIX_MAGIC   0x474D5244u
#define MG_FIX_VERSION 1u
#define MG_FIX_NAME    "drelayMapGrid"

// The client's varint with the sign bit in the FIRST byte (6 value bits + sign).
static unsigned char* PutSVarint(unsigned char* p, int v)
{
    int negative = (v < 0);
    unsigned int mag = (unsigned int)(negative ? -v : v);
    unsigned char b = (unsigned char)(mag & 0x3F);
    mag >>= 6;
    if (mag) b |= 0x80;
    if (negative) b |= 0x40;
    *p++ = b;
    while (mag)
    {
        b = (unsigned char)(mag & 0x7F);
        mag >>= 7;
        if (mag) b |= 0x80;
        *p++ = b;
    }
    return p;
}

static void MgSetFrameLength(unsigned char* out, unsigned int payloadLen)
{
    out[0] = (unsigned char)(payloadLen >> 24);
    out[1] = (unsigned char)(payloadLen >> 16);
    out[2] = (unsigned char)(payloadLen >> 8);
    out[3] = (unsigned char)payloadLen;
}

// MapInfo (0x05): string8 Name, string8 AssetName, varint Width, varint Height.
// The real packet carries Music and more after those; the probe needs only the
// size, so the fixture stops there (the probe does not require the frame's tail).
static int BuildMapInfoFix(unsigned char* out, int w, int h, const char* name, const char* asset)
{
    unsigned char* p = out + 4;
    unsigned char* body;
    unsigned int nameLen = (unsigned int)strlen(name);
    unsigned int assetLen = (unsigned int)strlen(asset);
    unsigned int len;

    p[0] = 0x05;
    p[1] = 0x00;
    body = p + 2;
    *body++ = (unsigned char)nameLen;
    memcpy(body, name, nameLen);
    body += nameLen;
    *body++ = (unsigned char)assetLen;
    memcpy(body, asset, assetLen);
    body += assetLen;
    body = PutVarint(body, (unsigned int)w);
    body = PutVarint(body, (unsigned int)h);
    len = (unsigned int)(body - p);
    MgSetFrameLength(out, len);
    return 4 + (int)len;
}

// Tiles (0x0A): varint TileCount, per tile {varint Type, dX, dY}, then the sparse
// collision run list encoded as (gap << 1) | (collision == 5).
static int BuildTilesFix(unsigned char* out, const MgFixtureTile* tiles, int count,
                         unsigned char tileType)
{
    unsigned char* p = out + 4;
    unsigned char* body;
    unsigned int len;
    int i;
    int x = 0;
    int y = 0;
    int runs = 0;
    int prev = 0;

    p[0] = 0x0A;
    p[1] = 0x00;
    body = p + 2;
    body = PutSVarint(body, count);
    for (i = 0; i < count; i++)
    {
        body = PutSVarint(body, (int)tileType);
        body = PutSVarint(body, tiles[i].x - x);
        body = PutSVarint(body, tiles[i].y - y);
        x = tiles[i].x;
        y = tiles[i].y;
    }
    for (i = 0; i < count; i++)
        if (tiles[i].collision != 0) runs++;
    body = PutSVarint(body, runs);
    for (i = 0; i < count; i++)
    {
        int v;
        if (tiles[i].collision == 0) continue;
        v = ((i - prev) << 1) | ((tiles[i].collision == 5) ? 1 : 0);
        body = PutSVarint(body, v);
        prev = i;
    }
    len = (unsigned int)(body - p);
    MgSetFrameLength(out, len);
    return 4 + (int)len;
}

static void MgSend(unsigned char* out, int len)
{
    if (g_peerSock == INVALID_SOCKET) return;
    send(g_peerSock, (const char*)out, len, 0);
}

// World A: MapInfo(200x200) then Tiles A1 and A2.  A2 clears the wall A1 put at
// (91,50) and adds (110,60)=1.
static void MgFixtureWorldA(void)
{
    static const MgFixtureTile a1[] =
    {
        {  90, 50, 5 },
        {  91, 50, 1 },
        {  92, 50, 0 },
        { 100, 55, 5 },
        {  80, 45, 0 }     /* negative delta: -20, -10 */
    };
    static const MgFixtureTile a2[] =
    {
        {  91, 50, 0 },    /* listed without a run: clears A1's wall */
        { 110, 60, 1 }
    };
    unsigned char out[1024];
    int len;

    len = BuildMapInfoFix(out, 200, 200, "fixture", "fixture.map");
    MgSend(out, len);
    len = BuildTilesFix(out, a1, (int)(sizeof a1 / sizeof a1[0]), 1);
    MgSend(out, len);
    len = BuildTilesFix(out, a2, (int)(sizeof a2 / sizeof a2[0]), 1);
    MgSend(out, len);
}

// World B: a new MapInfo(120x160) and one Tiles packet.  (90,50) must read 0.
static void MgFixtureWorldB(void)
{
    static const MgFixtureTile b[] =
    {
        { 95, 50, 1 }
    };
    unsigned char out[1024];
    int len;

    len = BuildMapInfoFix(out, 120, 160, "fixture", "fixture.map");
    MgSend(out, len);
    len = BuildTilesFix(out, b, (int)(sizeof b / sizeof b[0]), 1);
    MgSend(out, len);
}

// ONE line per check, on stdout (a manual run) and in `<log>.mapgrid` (the
// harness invokes the host with stdout discarded, so the sidecar is the record).
static void MapGridReport(const char* fmt, ...)
{
    char line[512];
    va_list ap;
    FILE* f;

    va_start(ap, fmt);
    _vsnprintf_s(line, sizeof line, _TRUNCATE, fmt, ap);
    va_end(ap);
    printf("%s", line);
    fflush(stdout);
    if (!g_mapGridOut[0]) return;
    if (fopen_s(&f, g_mapGridOut, "a") == 0 && f)
    {
        fputs(line, f);
        fclose(f);
    }
}

// Open `drelayMapGrid`, verify the header, then the exact cells through the
// header's own origin (exactly how a consumer reads it).
static void MapGridCheck(const char* label, int wantW, int wantH)
{
    static const MgFixtureTile wantA[] =
    {
        {  90, 50, 5 },
        {  91, 50, 0 },
        {  92, 50, 0 },
        { 100, 55, 5 },
        { 110, 60, 1 }
    };
    static const MgFixtureTile wantB[] =
    {
        {  90, 50, 0 },    /* must be gone with world A */
        {  95, 50, 1 }
    };
    const MgFixtureTile* want = (wantW == 120) ? wantB : wantA;
    int wantCount = (wantW == 120) ? (int)(sizeof wantB / sizeof wantB[0])
                                   : (int)(sizeof wantA / sizeof wantA[0]);
    int worldB = (wantW == 120);
    HANDLE h;
    MgShared* m;
    char why[192];
    int ok = 1;
    int i;

    h = OpenFileMappingA(FILE_MAP_READ, FALSE, MG_FIX_NAME);
    if (!h)
    {
        MapGridReport("mapgrid fixture %s FAIL why=open error=%lu\n", label, GetLastError());
        return;
    }
    m = (MgShared*)MapViewOfFile(h, FILE_MAP_READ, 0, 0, 0);
    if (!m)
    {
        MapGridReport("mapgrid fixture %s FAIL why=map error=%lu\n", label, GetLastError());
        CloseHandle(h);
        return;
    }
    why[0] = 0;
    if (m->magic != MG_FIX_MAGIC)
    {
        ok = 0;
        _snprintf_s(why, sizeof why, _TRUNCATE, "magic got=0x%08x want=0x%08x",
                    m->magic, MG_FIX_MAGIC);
    }
    else if (m->version != MG_FIX_VERSION)
    {
        ok = 0;
        _snprintf_s(why, sizeof why, _TRUNCATE, "version got=%u want=%u",
                    m->version, MG_FIX_VERSION);
    }
    else if (m->present != 1)
    {
        ok = 0;
        _snprintf_s(why, sizeof why, _TRUNCATE, "present got=%d want=1", m->present);
    }
    else if (m->width != 128 || m->height != 128)
    {
        ok = 0;
        _snprintf_s(why, sizeof why, _TRUNCATE, "window got=%dx%d want=128x128",
                    m->width, m->height);
    }
    else if (m->mapWidth != wantW || m->mapHeight != wantH)
    {
        ok = 0;
        _snprintf_s(why, sizeof why, _TRUNCATE, "map got=%dx%d want=%dx%d",
                    m->mapWidth, m->mapHeight, wantW, wantH);
    }
    else if (m->windowGeneration != m->generation)
    {
        ok = 0;
        _snprintf_s(why, sizeof why, _TRUNCATE,
                    "windowGeneration got=%u generation=%u",
                    m->windowGeneration, m->generation);
    }
    else if (worldB && m->generation <= (g_mgGenAValid ? g_mgGenA : 0u))
    {
        ok = 0;
        _snprintf_s(why, sizeof why, _TRUNCATE, "generation got=%u want>%u",
                    m->generation, g_mgGenAValid ? g_mgGenA : 0u);
    }
    for (i = 0; ok && i < wantCount; i++)
    {
        int cx = want[i].x - m->originX;
        int cy = want[i].y - m->originY;
        int got;
        if (cx < 0 || cy < 0 || cx >= 128 || cy >= 128)
        {
            ok = 0;
            _snprintf_s(why, sizeof why, _TRUNCATE,
                        "cell(%d,%d) outside window origin=(%d,%d)",
                        want[i].x, want[i].y, m->originX, m->originY);
            break;
        }
        got = (int)m->cells[cy * 128 + cx];
        if (got != want[i].collision)
        {
            ok = 0;
            _snprintf_s(why, sizeof why, _TRUNCATE, "cell(%d,%d) got=%d want=%d",
                        want[i].x, want[i].y, got, want[i].collision);
        }
    }
    if (ok)
    {
        if (!worldB)
        {
            g_mgGenA = m->generation;
            g_mgGenAValid = 1;
        }
        MapGridReport("mapgrid fixture %s PASS gen=%u map=%dx%d origin=(%d,%d) present=%d cells=%lld\n",
                      label, m->generation, m->mapWidth, m->mapHeight,
                      m->originX, m->originY, m->present, m->collisionCells);
    }
    else
    {
        MapGridReport("mapgrid fixture %s FAIL why=%s\n", label, why);
    }
    UnmapViewOfFile(m);
    CloseHandle(h);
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
    int replies = 0;
    int worldB = 0;

    peer = accept(srv, NULL, NULL);
    if (peer == INVALID_SOCKET) return 1;
    g_peerSock = peer;
    if (g_mapGrid) MgFixtureWorldA();
    for (;;)
    {
        n = recv(peer, (char*)buf, sizeof buf, 0);
        if (n <= 0) break;
        if (!g_run) break;
        len = BuildHealth(out, 120, (int)((g_ticks % 100) + 20));
        send(peer, (const char*)out, len, 0);
        if (g_mapGrid)
        {
            /* Grid fixture: world B replaces world A after ~25 replies (~1.25 s at
               the wire thread's 50 ms Move cadence).  No projectile traffic -- the
               checks read the map block, and big 0x56 frames would only add noise. */
            replies++;
            if (!worldB && replies >= 25)
            {
                worldB = 1;
                MgFixtureWorldB();
            }
            continue;
        }
        if (g_lateSpawn) continue;   /* the frame thread announces, after the node exists */
        /* SH_OWNPROJ: the player's own shots are never announced; the frame thread
           places them away from every spawn, so the peer needs no special case. */
        /* one spawn per reply: the probe must walk 0x56 under the lock and
           publish it without the state snapshot's cooperation.  The position and the
           damage are picked here; the frame thread creates the node from them. */
        FakePickSpawn();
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
        if (g_mapGrid)
        {
            /* The grid fixture asserts cells through a known window origin, so the
               player is pinned at (100,50): origin = (100-64, 50-64) = (36,-14).
               The fake player object (FakeStep copies g_fake into it) carries the
               same position, so the probe's live-position source agrees too. */
            g_fake.x = 100.0f;
            g_fake.y = 50.0f;
        }
        else
        {
            /* a walking path, so the probe sees the position change */
            g_fake.x = 100.0f + (float)i * 0.25f;
            g_fake.y = -50.0f + (float)i * 0.10f;
        }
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
static int g_worldSwap = 0;      // SH_WORLDSWAP=1: a zone change partway through
static int g_swapTick = 620;     // after the MethodTable is normally learned

static DWORD WINAPI FrameThread(LPVOID param)
{
    int ticks = 0;
    unsigned long long last = 0;
    ULONGLONG mgStart = 0;
    ULONGLONG nowMs;
    int mgCheckA = 0;
    int mgCheckB = 0;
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
            if ((ticks % 40) == 0)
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
        if (g_mapGrid)
        {
            /* Two checks at known times: world A publishes within one tick of the
               first recv, world B is sent after ~1.25 s.  0.7 s / 2.0 s leaves
               ample margin and keeps the two worlds' assertions apart. */
            nowMs = GetTickCount64();
            if (!mgStart) mgStart = nowMs;
            if (!mgCheckA && nowMs - mgStart >= 700)
            {
                mgCheckA = 1;
                MapGridCheck("A", 200, 200);
            }
            if (!mgCheckB && nowMs - mgStart >= 2000)
            {
                mgCheckB = 1;
                MapGridCheck("B", 120, 160);
            }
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
        if (EnvFlag("SH_NOFIELDS")) g_noFields = 1;
        if (EnvFlag("SH_SAMESIZEHEAD")) g_sameSizeHead = 1;
        if (EnvFlag("SH_MAPGRID"))
        {
            // Reuse the fabricated-world run for the collision-grid fixture.  The
            // player is pinned at (100,50) BEFORE the fake world is built, so both
            // the wire Move frames and World.Player agree and the published window
            // origin is exactly (36,-14) from the first publish.  The PASS/FAIL
            // lines go to `<log>.mapgrid` because the harness discards the host's
            // stdout (and the exit code must stay 0 either way).
            g_mapGrid = 1;
            g_fake.x = 100.0f;
            g_fake.y = 50.0f;
            _snprintf_s(g_mapGridOut, sizeof g_mapGridOut, _TRUNCATE, "%s.mapgrid", logPath);
            DeleteFileA(g_mapGridOut);
            SetEnvironmentVariableA("DRELAY_STATE_MAPGRIDLOG", "1");
        }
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
        if (EnvFlag("SH_AIMFIRE"))
        {
            // The auto-aim + attack-actuator fixture. The offsets are the host's own
            // (0x570/0x574), not the live 0x790/0x84B, so the ini/env wiring and the
            // post-call witness are both exercised.  `aimtargetrva=0` turns off the
            // AimbotSystem statics read, which has no stand-in offline.
            SetEnvironmentVariableA("DRELAY_STATE_AIM", "1");
            {
                // The test's own override (a wrong offset, for the refusal control) wins.
                char given[32];
                if (GetEnvironmentVariableA("DRELAY_STATE_AIMASSISTOFF", given, sizeof given) == 0)
                    SetEnvU64("DRELAY_STATE_AIMASSISTOFF", FAKE_AIMASSISTOFF);
            }
            SetEnvironmentVariableA("DRELAY_STATE_AIMASSISTVAL", "100");
            SetEnvU64("DRELAY_STATE_AIMTARGETRVA", 0);
            SetEnvironmentVariableA("DRELAY_STATE_FIRE", "1");
            SetEnvU64("DRELAY_STATE_SHOOTINGOFF", (unsigned long long)offsetof(FakeInput, shooting));
            SetEnvU64("DRELAY_STATE_ATTACKINGOFF", FAKE_ATTACKINGOFF);
        }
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
