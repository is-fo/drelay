// ============================================================================
//  StateProbe.cpp -- DrelayState.dll: the N2/N4 instrument for the AOT client.
//
//  WHY THIS PROBE EXISTS
//
//  PLAN-NATIVE-HOOK.md proposed finding the player by scanning memory for a
//  float pair that agrees with the relay's GmMove.  That search is unnecessary
//  for two of the three things the dodge needs, because the client's game
//  socket is plaintext Telepathy and the process is on both sides of it:
//
//    * the local player's position is the position the client puts in its own
//      `Move` (id 0x4a) packet -- [float X][float Y][varint Time][byte history];
//    * health is `GmHealthUpdate` (id 0x46) -- [varint max][varint current];
//    * the world the client renders arrives on `recv` -- `Update` (id 0x01),
//      `Projectiles` (0x56), `AllySweeps` (0x117), ...
//
//  So this probe HOOKS THE WIRE (send/recv, name and ordinal) and copies every
//  complete frame into a ring that a writer thread dumps as one line per frame.
//  A decision host can decode that stream with the relay's already-validated
//  packet readers, with no memory offsets at all.
//
//  The third thing -- steering -- used to need a memory write at a frame anchor
//  and a held key.  It now calls the client's own movement function instead:
//  the integrator (RVA 0x45b350 on 5.9.0) is detoured with MinHook, and while a
//  host has `cmdSteer` set the detour writes GameInput.MoveAngle/Moving/MoveSpeed
//  at the integrator's entry and then runs the original.  No key is synthesised,
//  so neither the window focus nor a chat box can gate it.  The old
//  frame-anchor MoveAngle write survives only as a fallback for a run whose hook
//  failed, and the behavioural scan below still presses W/A/S/D to *find* the
//  field (discovery and watch mode are measurement tools, not actuators).
//
//  MODES (ini `discover` / `steer` / `live` / `hook`)
//
//    capture   wire ring -> log, always on.
//    discover  autonomous: press W/A/S/D, scan, intersect, find MoveAngle+Moving.
//    steer     one-shot: command `steerangle` for `steerseconds`, then verify
//              with the client's own Move packets.  Direct drive when hook=1.
//    live      a decision host writes cmdAngle/cmdSteer in `drelayState`; the
//              integrator detour applies it.  `cmdCall=N` invokes the integrator
//              itself at the frame anchor (desktop-free proof of the direct call).
//
//  The probe is defensive by rule: every read of game memory is under SEH, every
//  key is released on every exit path, and the IAT slots are restored on unload.
//  It must never be the reason a session dies.
// ============================================================================

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <winsock2.h>
#include <windows.h>
#include <tlhelp32.h>
#include <psapi.h>
#include "MinHook.h"
#include <intrin.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <stddef.h>
#include <math.h>

#define SITE_BUCKETS     512
#define MAX_SITES        256

#define RING_RECORDS     16384
#define RING_PAYLOAD     1200

#define MAX_CANDIDATES   400000

// ---------------------------------------------------------------------------
//  Anchors.  ABI: the enum value indexes g_anchors; append only.
// ---------------------------------------------------------------------------
enum { A_QPC = 0, A_SEND, A_RECV, A_WSASEND, A_WSARECV, A_COUNT };

typedef struct
{
    const char* module;
    const char* symbol;
    const char* label;
    void*       replacement;
    void*       original;
    void**      slot;
    void*       saved;
    unsigned short ordinal;     // 0 = by name only
} Anchor;

typedef struct
{
    unsigned long long rva;
    long long          hits;
} Site;

static Anchor g_anchors[A_COUNT] =
{
    { "KERNEL32.dll", "QueryPerformanceCounter", "qpc",     0, 0, 0, 0, 0 },
    // 5.9.0 imports recv/send from WS2_32 BY ORDINAL (16/19); the named
    // WSASend/WSARecv slots are imported but never called.  Hook both shapes.
    { "WS2_32.dll",   "send",                    "send",    0, 0, 0, 0, 19 },
    { "WS2_32.dll",   "recv",                    "recv",    0, 0, 0, 0, 16 },
    { "WS2_32.dll",   "WSASend",                 "wsasend", 0, 0, 0, 0, 0 },
    { "WS2_32.dll",   "WSARecv",                 "wsarecv", 0, 0, 0, 0, 0 },
};

// ---------------------------------------------------------------------------
//  Wire ring: one producer per direction (the net thread), one consumer.
// ---------------------------------------------------------------------------
typedef struct
{
    const char*  dir;          // "S" or "C"
    volatile LONG head;
    volatile LONG tail;
    volatile LONG64 overflow;
    volatile LONG64 bytes;
    volatile LONG64 frames;
    volatile LONG64 dropped;
    unsigned int len[RING_RECORDS];
    unsigned long long qpc[RING_RECORDS];
    unsigned char data[RING_RECORDS][RING_PAYLOAD];
} Ring;

static Ring g_send;
static Ring g_recv;

// Accumulation buffers for partial Telepathy reads.  Only the net thread touches
// these, so they need no lock.
static unsigned char g_sendAcc[65536];
static unsigned int  g_sendAccLen;
static unsigned char g_recvAcc[65536];
static unsigned int  g_recvAccLen;

// More than one thread can call send/recv (the synthetic host has a client and a
// peer thread; a real client can have a writer thread beside the net loop).  The
// byte accumulators and the rings are therefore serialised: without this, two
// threads interleave partial frames, a length underflows, and memmove reads
// 0xFFFFFFFFFFFFFFFF.  It was intermittent and looked like a probe fault.
static CRITICAL_SECTION g_wireLock;
static volatile LONG   g_wireLockReady = 0;

// Telepathy: [u32 big-endian length][payload]; payload = [u16 LE id][body].
#define FRAME_MAX 65536

// ---------------------------------------------------------------------------
//  Projectile spawns.  `Projectiles` (0x56) is the only packet that carries a
//  projectile's spawn; the client re-simulates the flight locally (WIRE-STATE-
//  SPEC.md).  The field order below is the one validated offline by
//  hook/tools/native/wire_projectiles.py against 5 379 relay frames; the only
//  deviation from the first prose table is AngleGap, which is a float.
//
//  Spawns go into a separate read-only ring (`drelayProjectiles`) rather than
//  the state block: a host consumes them like an event queue, and a record that
//  is overwritten is older than the dodge's horizon anyway.
// ---------------------------------------------------------------------------
#define PROJ_RECORDS 256
typedef struct
{
    unsigned long long qpc;
    float x, y, angle, angleGap, criticalDamage;
    float damageHealthPct, damageManaPct, damageBarrierPct;
    int   ownerId, startId, ownerType, homingTargetId;
    int   damage, manaDamage, barrierDamage;
    unsigned int flags;        // 1 proc, 2 ricochet, 4 target position, 8 homing, 16 crit
    unsigned char index, slotIndex, amount, textureIndex, spriteIndex;
} ProjRec;

typedef struct
{
    unsigned int magic, version, pid;
    volatile long long head;       // number of records ever written
    volatile long long count;      // spawns published (== head unless it wrapped)
    volatile long long frames;     // 0x56 frames that walked exactly
    volatile long long rejected;   // 0x56 frames that did not
    ProjRec rec[PROJ_RECORDS];
} ProjShared;

#define PROJ_NAME  "drelayProjectiles"
#define PROJ_MAGIC 0x44525052u     // "DRPR"
static_assert(sizeof(ProjRec) == 80, "ProjRec layout is read by hosts; see Read-Projectiles.ps1");
static_assert(sizeof(ProjShared) == 48 + 80 * PROJ_RECORDS, "ProjShared header is 48 bytes");
static ProjShared* g_proj = NULL;
static HANDLE      g_projMap = NULL;
static volatile LONG64 g_projFrames = 0;
static volatile LONG64 g_projCount = 0;
static volatile LONG64 g_projRejected = 0;
static volatile float  g_lastProjX = 0.0f;
static volatile float  g_lastProjY = 0.0f;
static volatile float  g_lastProjAngle = 0.0f;
// capture evidence: one durable line per spawn, and the reason a frame was
// rejected.  The ring is in-memory and dies with the client; a run whose
// evidence matters has to have the records in the log.
static int g_logSpawns = 0;

// ---------------------------------------------------------------------------
//  Projectile hits.  `ProjHit` (0x66) is client->server: the client resolved a
//  hit for projectile `ProjectileId` (`StartId + bulletIndex`) on object
//  `ObjectId`; `PlayerProj` says whose projectile it was.  It is the only
//  removal evidence on the wire -- the trajectory is never updated or retracted
//  anywhere else -- so the wire model prunes the threat the hit names, and the
//  player position at the hit turns the host's predicted position into a
//  measured error.  Field order from WIRE-STATE-SPEC.md section 2.7 (derived
//  from GmHit.Read, confirmed by joining 34 live hits to their spawns):
//
//      Time varint -> ProjectileId varint -> ObjectId varint -> PlayerProj bool
//
//  A third mapping, for the same reason as the spawn ring: a host consumes hits
//  as an event queue and must not walk a state struct to find them.
// ---------------------------------------------------------------------------
#define HIT_RECORDS 256
typedef struct
{
    unsigned long long qpc;
    int projectileId;
    int objectId;
    int playerProj;
    int reserved;              // keeps the record 24 bytes; read by hosts
} HitRec;

typedef struct
{
    unsigned int magic, version, pid, pad;
    volatile long long head;       // number of records ever written
    volatile long long count;      // hit records published
    volatile long long frames;     // 0x66 frames that walked exactly
    volatile long long rejected;   // 0x66 frames that did not
    HitRec rec[HIT_RECORDS];
} HitShared;

#define HIT_NAME  "drelayHits"
#define HIT_MAGIC 0x44524854u      // "DRHT"
static_assert(sizeof(HitRec) == 24, "HitRec layout is read by hosts; see ProbeMemory.cs");
static_assert(offsetof(HitShared, head) == 16, "HitShared header is 48 bytes");
static_assert(sizeof(HitShared) == 48 + 24 * HIT_RECORDS, "HitShared header is 48 bytes");
static HitShared* g_hit = NULL;
static HANDLE      g_hitMap = NULL;
static volatile LONG64 g_hitFrames = 0;
static volatile LONG64 g_hitCount = 0;
static volatile LONG64 g_hitRejected = 0;
static volatile int    g_lastHitPid = 0;
static volatile int    g_lastHitOid = 0;
static volatile int    g_lastHitPlayerProj = 0;
static int g_logHits = 0;

// ---------------------------------------------------------------------------
//  State.
// ---------------------------------------------------------------------------
static volatile LONG   g_running = 0;
static volatile LONG   g_done = 0;
static HANDLE          g_writer = NULL;
static HANDLE          g_log = INVALID_HANDLE_VALUE;
static HMODULE         g_main = NULL;
static unsigned long long g_base = 0;
static double          g_qpf = 1000.0;

static unsigned long long g_frameRva  = 0x2c60e5;
static unsigned long long g_frameRva2 = 0;
static unsigned long long g_frameFnSize = 0;   // >0: match any return address in the function
static unsigned long long g_windowMs  = 2000;
static unsigned long long g_seconds   = 0;
static int  g_captureWire = 1;
static int  g_dumpWire = 1;
static long long g_dumpLimit = 40000;

// discovery / steering
static int  g_wantDiscover = 0;
static int  g_wantSteer = 0;
static int  g_wantLive = 0;        // accept cmdAngle/cmdSteer from the shared block
static int  g_useLayout = 1;       // the 5.8.2 relative-layout fast path (off on 5.9.0)
static double g_steerAngle = 0.0;
static double g_steerSeconds = 1.5;
static unsigned long long g_discoverDelayMs = 3000;
// synthetic self-test: a host-owned struct, no SendInput, no foreground window
static unsigned long long g_synthPhaseRva = 0;   // u32 phase driver
static unsigned long long g_scanLo = 0;          // absolute VA range for synthetic
static unsigned long long g_scanHi = 0;

// ---------------------------------------------------------------------------
//  Hot counters (kept in the shared block too, so a harness can watch live).
// ---------------------------------------------------------------------------
typedef struct
{
    unsigned int magic;
    unsigned int version;
    unsigned int pid;
    unsigned int discoverState;        // 0 idle, 1 running, 2 found, 3 failed
    volatile long long frames;
    volatile long long sendFrames;
    volatile long long recvFrames;
    volatile long long sendBytes;
    volatile long long recvBytes;
    volatile float playerX;
    volatile float playerY;
    volatile unsigned int moveSeq;
    volatile long long lastMoveQpc;
    volatile unsigned int health;
    volatile unsigned int maxHealth;
    volatile unsigned long long moveAngleAddr;
    volatile unsigned long long movingAddr;
    volatile int candidates;
    volatile float steerAngle;
    volatile long long steerWrites;
    volatile int steerState;           // 0 off, 1 active, 2 done, 3 failed
    char note[64];
    // Control channel for a decision host: write cmdAngle and set cmdSteer when
    // live=1.  The movement-integrator detour applies the angle on the client's
    // own logic tick (no key, no foreground), so the host only has to say where
    // to go.  These two fields are the only ones the host writes; everything
    // above is the probe's report.
    volatile float cmdAngle;
    volatile int   cmdSteer;
    // --- direct-call block (appended; every field above keeps its offset) ---
    // `cmdSteer` is applied by the movement-integrator detour, which writes
    // GameInput.MoveAngle/Moving/MoveSpeed on the client's own tick; `cmdCall`
    // is serviced at the frame anchor.  Neither needs a key or the foreground.
    volatile unsigned long long worldPtr;      // 200: World* from the integrator detour
    volatile unsigned long long gameInputPtr;  // 208: World+0x278 -> GameScene+0x2D0
    volatile int   hookState;                  // 216: 0 off, 1 hooked, 2 failed
    volatile int   pad220;
    volatile long long hookHits;               // 224
    volatile long long cmdCall;                // 232: host writes N; N explicit calls are made
    volatile long long callCount;              // 240: probe increments per explicit call
    volatile long long driveWrites;            // 248: per-tick input writes (keyboard-free)
    volatile float lastAngle;                  // 256
    volatile float lastMoveSpeed;              // 260
    volatile int   lastMoving;                 // 264
    volatile int   playerPosOk;                // 268
    // Steering diagnostics.  `steerCopies` is how many behaviourally discovered
    // MoveAngle copies the legacy frame writer would touch; `focus`/`held`
    // describe the *keyboard* actuator, which now survives only in discovery and
    // watch mode.  Live `cmdSteer` is keyboard-free and does not consult them.
    volatile int   steerCopies;                // 272
    volatile int   focus;                      // 276: game had the foreground
    volatile int   held;                       // 280: the probe holds a key
    // --- projectile memory walk (appended; every field above keeps its offset) ---
    // The live read replaces the wire ring's spawn-only model once the layer and
    // the Projectile MethodTable have been discovered; the ring stays as the
    // spawn-event channel and as the learning pass's witness.
    volatile int   projState;                  // 284: 0 off, 1 discovering, 2 armed, 3 failed
    volatile int   projCount;                  // 288: live projectiles in drelayProjMem
    volatile int   projMt;                     // 292: Projectile MethodTable (low 32 bits)
    volatile int   projNodes;                  // 296: nodes in the layer last frame
    volatile int   projLayerOff;               // 300: World -> layer/list offset
    volatile int   projListOff;                // 304: layer -> children offset (-1 = direct)
    volatile int   projZone;                   // 308: zone generation (World or layer replaced)
    volatile long long projCostUs;             // 312: last walk, microseconds
    // --- the player's own movement input (appended; every field above keeps its offset) ---
    // THE DODGE NEEDS TO KNOW WHAT THE PLAYER ASKED FOR. `DodgeAdapter` (the managed build)
    // read `GameInput.MoveAngle`/`Moving` at the frame tick and converted it to a world
    // heading with `World.WorldRotation`; the AOT host has no reflection, so the same three
    // fields are read here, at the movement-integrator entry -- BEFORE this probe writes any
    // command into them -- which is the point in the frame where the client's own input poll
    // has already run. `inputValid` is 0 until that read succeeds, so a host that fills
    // `IntentValid` from it never obeys a plausible zero.
    volatile float inputAngle;                 // 320: GameInput.MoveAngle (radians, input frame)
    volatile int   inputMoving;                // 324: GameInput.Moving (0/1)
    volatile float inputSpeed;                 // 328: GameInput.MoveSpeed (the multiplier)
    volatile float cmdScale;                   // 332: host -> MoveSpeed while driving (1 = normal)
    volatile int   inputValid;                 // 336: the read above resolved this tick
    // --- auto-aim and the attack actuator (appended; every field above keeps its offset) ---
    // The client SHIPS the aimbot; the only thing that keeps it from selecting anything is
    // `player.AimAssist` -- the gear affix that widens the cone `FindTarget` accepts
    // (`AimAssist * pi / 20`, clamped to pi, `AimbotSystem.cs:293`).  The probe writes that
    // one float wide (`aim=1`) and lets the client's own selection, leading and shot
    // geometry run; it does not reimplement any of it.  `fire=1` holds the client's own
    // `GameInput.Shooting` at the integrator entry, which is the field `DesktopInput.Update`
    // clears on every unfocused frame -- the attack actuator the focused-only auto-fire lacks.
    volatile int   aimState;                   // 340: 0 off, 1 writing, 2 refused (bad readback)
    volatile unsigned long long aimAssistOff;  // 344: Player -> AimAssist (0x790 on 5.9.0)
    volatile float aimValue;                   // 352: the value being asserted
    volatile float aimReadback;                // 356: what the field held before the last write
    volatile long long aimWrites;              // 360
    volatile unsigned long long aimTarget;     // 368: AimbotSystem's current Enemy* (the witness)
    volatile int   fireState;                  // 376: 0 off, 1 writing
    volatile unsigned long long shootingOff;   // 384: GameInput -> Shooting (0x178 on 5.9.0)
    volatile int   shootingIn;                 // 392: Shooting as the client left it (pre-write)
    volatile int   attackingOut;               // 396: Player.Attacking after the client's own call
    volatile long long fireWrites;             // 400
    volatile unsigned long long playerPtr;     // 408: World+0x3E8, refreshed every tick
} Shared;

// The hosts read the block by offset (Steer-Live.ps1, Walk-To.ps1,
// Drive-Live.ps1, Read-Projectiles.ps1), so an accidental field move is a
// silent wrong read, not a compile error.  Pin the offsets the scripts use.
static_assert(offsetof(Shared, cmdAngle)  == 188, "cmdAngle offset is read by Steer-Live.ps1");
static_assert(offsetof(Shared, cmdSteer)  == 192, "cmdSteer offset is read by Steer-Live.ps1");
static_assert(offsetof(Shared, worldPtr)  == 200, "worldPtr offset is read by Drive-Live.ps1");
static_assert(offsetof(Shared, hookState) == 216, "hookState offset is read by Drive-Live.ps1");
static_assert(offsetof(Shared, cmdCall)   == 232, "cmdCall offset is read by Drive-Live.ps1");
static_assert(offsetof(Shared, driveWrites) == 248, "driveWrites offset is read by Drive-Live.ps1");
static_assert(offsetof(Shared, playerPosOk) == 268, "playerPosOk offset is read by Drive-Live.ps1");
static_assert(offsetof(Shared, steerCopies) == 272, "steerCopies offset is read by Steer-Live.ps1");
static_assert(offsetof(Shared, focus)     == 276, "focus offset is read by Steer-Live.ps1");
static_assert(offsetof(Shared, held)      == 280, "held offset is read by Steer-Live.ps1");
static_assert(offsetof(Shared, projState) == 284, "projState offset is read by the dodge host");
static_assert(offsetof(Shared, projCount) == 288, "projCount offset is read by the dodge host");
static_assert(offsetof(Shared, projMt)    == 292, "projMt offset is read by the dodge host");
static_assert(offsetof(Shared, projNodes) == 296, "projNodes offset is read by the dodge host");
static_assert(offsetof(Shared, projZone)  == 308, "projZone offset is read by the dodge host");
static_assert(offsetof(Shared, projCostUs) == 312, "projCostUs offset is read by the dodge host");
static_assert(offsetof(Shared, inputAngle)  == 320, "inputAngle offset is read by the dodge host");
static_assert(offsetof(Shared, inputMoving) == 324, "inputMoving offset is read by the dodge host");
static_assert(offsetof(Shared, inputSpeed)  == 328, "inputSpeed offset is read by the dodge host");
static_assert(offsetof(Shared, cmdScale)    == 332, "cmdScale offset is read by the dodge host");
static_assert(offsetof(Shared, inputValid)  == 336, "inputValid offset is read by the dodge host");
static_assert(offsetof(Shared, aimState)     == 340, "aimState offset is read by Read-Aim.ps1");
static_assert(offsetof(Shared, aimAssistOff) == 344, "aimAssistOff offset is read by Read-Aim.ps1");
static_assert(offsetof(Shared, aimValue)     == 352, "aimValue offset is read by Read-Aim.ps1");
static_assert(offsetof(Shared, aimReadback)  == 356, "aimReadback offset is read by Read-Aim.ps1");
static_assert(offsetof(Shared, aimWrites)    == 360, "aimWrites offset is read by Read-Aim.ps1");
static_assert(offsetof(Shared, aimTarget)    == 368, "aimTarget offset is read by Read-Aim.ps1");
static_assert(offsetof(Shared, fireState)    == 376, "fireState offset is read by Read-Aim.ps1");
static_assert(offsetof(Shared, shootingOff)  == 384, "shootingOff offset is read by Read-Aim.ps1");
static_assert(offsetof(Shared, shootingIn)   == 392, "shootingIn offset is read by Read-Aim.ps1");
static_assert(offsetof(Shared, attackingOut) == 396, "attackingOut offset is read by Read-Aim.ps1");
static_assert(offsetof(Shared, fireWrites)   == 400, "fireWrites offset is read by Read-Aim.ps1");
static_assert(offsetof(Shared, playerPtr)    == 408, "playerPtr offset is read by Read-Aim.ps1");

#define SHARED_MAGIC 0x44525354u   // "DRST"
#define SHARED_NAME  "drelayState"

static Shared* g_shared = NULL;
static HANDLE  g_map = NULL;

static volatile LONG64 g_frames = 0;
static volatile LONG64 g_moveSeq = 0;
static volatile LONG64 g_lastMoveQpc = 0;
static volatile float  g_playerX = 0.0f;
static volatile float  g_playerY = 0.0f;
static volatile LONG   g_health = 0;
static volatile LONG   g_maxHealth = 0;
static volatile LONG64 g_steerWrites = 0;
static volatile LONG   g_steerState = 0;
static volatile LONG   g_discoverState = 0;
static volatile LONG   g_discoverStep = 0;
static volatile float  g_steerAngleLive = 0.0f;
// The player's own input, read at the integrator entry before any command is written.
// `DodgeAdapter` resolved these by reflection on the managed build; here they are the
// three offsets `DIRECT-CALL.md` §3 measured from the 5.9.0 integrator's own disassembly.
static volatile float  g_inputAngle  = 0.0f;   // GameInput.MoveAngle, radians (input frame)
static volatile int    g_inputMoving = 0;      // GameInput.Moving
static volatile float  g_inputSpeed  = 0.0f;   // GameInput.MoveSpeed
static volatile int    g_inputValid  = 0;      // the read above resolved
static int             g_inputLogged = 0;      // one evidence line
static unsigned long long g_moveAngleAddr = 0;
static unsigned long long g_movingAddr = 0;
static volatile LONG   g_candidateCount = 0;

// --- direct-call state (declared here: Publish and the log report it) ---
typedef void (*FnIntegrator)(void* world, float logicDt, float frameDt);

static FnIntegrator g_integratorOrig = NULL;
static volatile LONG g_hookState = 0;         // 0 not tried, 1 hooked, 2 failed
static volatile LONG64 g_hookHits = 0;
static volatile LONG64 g_driveWrites = 0;
static volatile LONG64 g_callCount = 0;
static volatile float g_lastAngle = 0.0f;
static volatile float g_lastSpeed = 0.0f;
static volatile LONG  g_lastMoving = -1;

static int  g_wantHook = 0;
static unsigned long long g_hookRva = 0x45b350;

// --- auto-aim and the attack actuator -------------------------------------
// Measured 2026-12-11 from the live 5.9.0 image, not carried over from 5.8.2:
//
//   * `Player.AimAssist` is +0x790.  Derivation: `World.Update` (RVA 0x4508a0)
//     calls `AimbotSystem.UpdateTarget` immediately before the movement
//     integrator (call at 0x450e20 -> 0x42f140, 290 bytes, the two static
//     Enemy* at +0x10/+0x18 of the statics block at RVA 0x5be1140 and the
//     `GlowColor` write at Enemy+0x3A8).  UpdateTarget calls `FindTarget`
//     (0x42de80, 1868 bytes); inside it, `mov rsi,[rbp+10h]` is the Player
//     argument and `movss xmm0,[rsi+790h]` is the only read that continues into
//     `mulss xmm0,[0x54fae78=pi]` / `divss xmm0,[0x54fae7c=20]` / `minss` with
//     the bound at `0x54fae80=pi` -- `AimAssist * pi / 20`, clamped to pi, the
//     client's own cone formula.  The `+2` at 0x54fae74 is the controller bonus.
//     That one float is the whole difference between the shipped cone and a
//     full circle.
//   * `GameInput.Shooting` is +0x178.  Derivation: the same integrator
//     (0x45b350) reads it at 0x45bcdf (`cmp byte ptr [r8+178h],0`) to build
//     `Player.Attacking`, then reads `ShootAngle` at +0x180 (0x45beaa) and
//     `Escape` at +0x17c.  Writing it at the detour's entry lands before that
//     read in the same call, so the client's own attack path fires with it.
//   * `Player.Attacking` is +0x84B (`movzx ecx,byte ptr [rax+84Bh]`), the
//     client's own answer after it consumed `Shooting` -- the fire witness.
//   * `AimbotSystem`'s current target is *(*[RVA 0x5be1140] + 0x10); the
//     probe reads it as the aim witness (non-null = the shipped selection
//     chose an enemy).
static int  g_wantAim = 0;                 // aim=1
static unsigned long long g_aimAssistOff = 0x790;
static float g_aimAssistValue = 100.0f;    // > 20 widens the cone to pi (full circle)
static int  g_wantFire = 0;                // fire=1
static unsigned long long g_shootingOff = 0x178;
static unsigned long long g_attackingOff = 0x84B;
static unsigned long long g_aimTargetRva = 0x5BE1140;
static unsigned long long g_aimTargetOff = 0x10;
static volatile LONG   g_aimState = 0;     // 0 off, 1 writing, 2 refused
static volatile LONG64 g_aimWrites = 0;
static volatile float  g_aimReadback = 0.0f;
static volatile LONG   g_fireState = 0;
static volatile LONG64 g_fireWrites = 0;
static volatile float  g_aimValueSeen = 0.0f;
static volatile LONG   g_shootingIn = -1;
static volatile LONG   g_attackingOut = -1;
static volatile unsigned long long g_aimTarget = 0;
static unsigned long long g_playerPtr = 0;
static int g_aimLogged = 0;
static int g_fireLogged = 0;
static int g_targetLogged = 0;
static int g_attackLogged = 0;
static int g_aimRefusedLogged = 0;

static unsigned long long g_sceneOff = 0x278;   // World -> GameScene
static unsigned long long g_inputOff = 0x2D0;   // GameScene -> GameInput
static unsigned long long g_angleOff = 0x184;
static unsigned long long g_movingOff = 0x17B;
static unsigned long long g_speedOff = 0x170;
static unsigned long long g_playerOff = 0x3E8;
// `Player.Position` is a Vector3 and the floats begin at +0x148, not +0x14C.
//
// THIS WAS MEASURED THE HARD WAY. The first live projectile run (2026-12-09,
// projmem-20261209-024725) dumped the live player object and read its position at
// +0x14C/+0x150 -- the offset DIRECT-CALL.md records -- and got (132.5, 0.0) where
// the client's own `Move` packet said (119.5, 132.5). The dump shows +0x148 = 119.5
// (x), +0x14C = 132.5 (y), +0x150 = 0.0 (z): the documented offset was one float
// late, and the discovery's `playerdist=133.14` was exactly the arithmetic
// consequence. `projfind` now calibrates against the client's own Move sample
// (`PmCalibratePosOff`), so a build that moves the field is found rather than
// misread.
static unsigned long long g_posXOff = 0x148;
static float g_callDt = 1.0f / 60.0f;

static unsigned long long g_worldPtr = 0;
static unsigned long long g_gameInputPtr = 0;

// One-shot `steer=1` validation drives through the same keyboard-free path as a
// live host: the integrator detour writes the input fields.  It is separate from
// the shared block so the test works with live=0.
static volatile LONG  g_runSteerActive = 0;
static volatile float g_runSteerAngle = 0.0f;
static volatile LONG  g_warnedNoHook = 0;

static Site g_sites[MAX_SITES];
static volatile LONG g_used = 0;
static volatile LONG g_bucket[SITE_BUCKETS];

// packet id census (ids are 16-bit; anything above the table is "other")
#define ID_TABLE 512
static volatile LONG64 g_idCount[ID_TABLE];
static volatile LONG64 g_idOther = 0;

// ---------------------------------------------------------------------------
//  Small logging helper.  One WriteFile per line, which the file object
//  serialises, so the writer thread and a net thread that logs a spawn cannot
//  interleave inside a line.
// ---------------------------------------------------------------------------
static void Log(const char* s)
{
    DWORD written = 0;
    if (g_log == INVALID_HANDLE_VALUE) return;
    WriteFile(g_log, s, (DWORD)strlen(s), &written, NULL);
}


static void LogFmt(const char* fmt, ...)
{
    char line[1024];
    va_list ap;
    va_start(ap, fmt);
    _vsnprintf_s(line, sizeof line, _TRUNCATE, fmt, ap);
    va_end(ap);
    Log(line);
}
// A named step, so a stalled discovery says *where* it stopped instead of just
// going quiet (two live runs ended with no line and no way to tell why).
static void Step(int n, const char* what)
{
    g_discoverStep = n;
    LogFmt("discover step %d %s\n", n, what);
}

// Threads the probe created; the watchpoint never arms these (it would fire on the
// probe's own reads and writes).
static void RegisterSelfTid(void);

// Defined with the direct-call instrument at the end, used by the frame anchor.
static void DirectCallsFromFrame(void);

// The projectile memory walk (defined after the memory-scan helpers, called from
// the frame anchor: the game thread is the only thread a managed-heap read is
// allowed from).
static void ProjMemFrame(void);

// The collision grid (defined with `drelayMapGrid` below).  The two handlers run
// on the net thread under `g_wireLock`; `MapGridFrame` runs on the tick thread and
// is called from the TOP of ProjMemFrame so the grid never depends on projmode.
static void MapGridOnMapInfo(const unsigned char* payload, unsigned int plen);
static void MapGridOnTiles(const unsigned char* payload, unsigned int plen);
static void MapGridFrame(void);

// The walk's state, declared here because the periodic snapshot and the shared
// block report it; the walk itself and its configuration live further down.
static volatile LONG g_pmState = 0;
static unsigned long long g_pmMt = 0;
static int  g_pmLayerFound = -1;
static int  g_pmListFound = -1;
static int  g_pmCount = 0;
static int  g_pmVelCount = 0;    // published bullets with a measured velocity
static int  g_pmNodeCount = 0;
static long long g_pmFrames = 0;
static long long g_pmCostUs = 0;
static long long g_pmCostMax = 0;
static long long g_pmSpawnsSeen = 0;
static long long g_pmVotes = 0;
static int  g_pmFaults = 0;
// Every checked (VirtualQuery) read, so a run proves the steady state is free of
// them instead of trusting the call graph: the periodic line reports `chk=<delta>`,
// and after learning / discovery it must read 0.  This is the measurement behind the
// 2026-12-10 performance fix -- see the comment on ReadField.
static volatile long long g_checkedReads = 0;
static long long g_chkPrev = 0;   // the snapshot's baseline for the `chk=` delta
// The field half's coverage counters (version 2): bullets whose record carries a radius,
// and bullets whose record carries a damage.  Zero here with `count>0` means the field read
// did not fire, which is the one thing a live run must say out loud.
static int  g_pmDescrRadius = 0;
static int  g_pmDescrDamage = 0;
// Ownership coverage (block version 2, owner bits): how many published records say
// `PlayerOwned` (bit1: a shot that cannot hit the local player) and how many carry a
// valid four-boolean run (bit5).  `own=0` with live bullets and a resolved layout is
// the interesting failure; `ownknown=0` means the walk never adopted the run.
static int  g_pmOwnerFlagged = 0;
static int  g_pmOwnerKnownCount = 0;
// The discovered node offsets (0 = not found yet).  Declared here because the
// periodic snapshot reports them; the search itself lives with the walk.
static int  g_pmHitsOff = 0;      // Projectile.HitsPlayer
static int  g_pmOwnOff = 0;       // Projectile.PlayerOwned
static int  g_pmDmgOff = 0;       // Projectile.Damage
static int  g_pmRadiusOff = 0;    // Projectile.Radius
// The radius search's progress, reported on the periodic line as `disc=<best>/<scanned>`.
// Declared here for the same reason as the offsets above; defined with the search.
static long long g_pmRadiusScans = 0;
static int PmRadiusBestVotes(void);

// ---------------------------------------------------------------------------
//  QPC site table (same shape as the N1/Gate1 probes: the frame site is chosen,
//  not assumed, and the log proves which RVAs tick once per frame).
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

static void NoteSite(unsigned long long rva)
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
            if (slot < 0 || slot >= MAX_SITES) return;
            g_sites[slot].rva = rva;
            g_sites[slot].hits = 1;
            InterlockedCompareExchange(&g_bucket[at], slot + 1, 0);
            return;
        }
        idx = v - 1;
        if (idx >= 0 && idx < MAX_SITES && g_sites[idx].rva == rva)
        {
            InterlockedIncrement64(&g_sites[idx].hits);
            return;
        }
    }
}

// ---------------------------------------------------------------------------
//  Frame detour.  QPC is called ~500 000 times a second by runtime spin helpers,
//  so the hot path must be a compare, not a hash.
// ---------------------------------------------------------------------------
typedef BOOL (WINAPI *FnQpc)(LARGE_INTEGER*);

// GameInput, relative to MoveAngle (INPUT-ACTUATION-SPEC.md section 1):
//   Moving     = MoveAngle - 10   (bool)
//   MoveAngle  = MoveAngle        (Angle: one float Radians)
//   MoveSpeed  = MoveAngle + 4    (float; only ever assigned while Moving, so a
//                                  Moving write without it walks at zero speed)
static unsigned long long g_moveSpeedOffset = 4;
static double g_steerSpeed = 1.0;
// Only true when a candidate passed the full layout check (Moving at -10,
// MoveSpeed at +4).  Steering writes MoveSpeed only then; writing a guessed
// offset into the managed heap is how the 2026-12-08 run killed the client.
static int g_layoutConfirmed = 0;

// Every MoveAngle copy the behavioural scan found.  Writing all of them covers
// the case where the integrator reads a different copy from the one listed
// first; they all passed the W->A->S pi/2 test, so they are angles.
#define STEER_COPIES 64
static unsigned long long g_steerAddrs[STEER_COPIES];
static volatile LONG g_steerAddrCount = 0;
static int g_steerKey = 'W';       // the key held when no Moving byte was found
// Live steering diagnostics: whether the probe currently holds the key, and
// whether the game had the foreground when it last looked.  Published so a run
// log can say "no movement" instead of leaving the operator to guess why.
static volatile LONG g_heldKey = 0;
static volatile LONG g_hasFocus = 0;
static int g_focusGuard = 1;

static void WriteSteer(void)
{
    if (g_steerState != 1) return;
    {
        // A fault here would kill the game: SEH every write, exactly like the
        // probe's reads.  A rejected write is a recorded miss, not a crash.
        LONG count = g_steerAddrCount;
        LONG k;
        __try
        {
            if (g_movingAddr) *(volatile unsigned char*)g_movingAddr = 1;
            if (count <= 0)
            {
                *(volatile float*)g_moveAngleAddr = (float)g_steerAngleLive;
                if (g_layoutConfirmed)
                    *(volatile float*)(g_moveAngleAddr + g_moveSpeedOffset) = (float)g_steerSpeed;
            }
            else
            {
                if (count > STEER_COPIES) count = STEER_COPIES;
                for (k = 0; k < count; k++)
                    *(volatile float*)g_steerAddrs[k] = (float)g_steerAngleLive;
            }
            InterlockedIncrement64(&g_steerWrites);
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            g_steerState = 3;
        }
    }
}

extern "C" BOOL WINAPI State_Qpc(LARGE_INTEGER* out)
{
    FnQpc orig = (FnQpc)g_anchors[A_QPC].original;
    void* ret = _ReturnAddress();
    unsigned long long rva = 0;
    BOOL ok;

    if (g_base && (unsigned long long)ret > g_base)
        rva = (unsigned long long)ret - g_base;

    if (rva == g_frameRva || (g_frameRva2 && rva == g_frameRva2) ||
        (g_frameFnSize && rva >= g_frameRva && rva < g_frameRva + g_frameFnSize))
    {
        ok = orig(out);
        InterlockedIncrement64(&g_frames);
        // The legacy write-at-frame-anchor path is only a fallback for a run whose
        // integrator hook is not installed.  With the hook, the integrator detour
        // is the actuator and a second write here would be redundant.
        if (g_steerState == 1 && g_hookState != 1) WriteSteer();
        DirectCallsFromFrame();
        // Fallback anchor for the memory walk: the integrator detour is the
        // normal one (it has World* and runs only in a world).
        if (g_hookState != 1) ProjMemFrame();
        return ok;
    }
    NoteSite(rva);
    return orig(out);
}

// ---------------------------------------------------------------------------
//  Wire.  Copy complete Telepathy frames into a ring; the writer formats them.
// ---------------------------------------------------------------------------
typedef int (WSAAPI *FnSendRecv)(SOCKET, const char*, int, int);
typedef int (WSAAPI *FnWSASend)(SOCKET, LPWSABUF, DWORD, LPDWORD, DWORD,
                                LPWSAOVERLAPPED, LPWSAOVERLAPPED_COMPLETION_ROUTINE);
typedef int (WSAAPI *FnWSARecv)(SOCKET, LPWSABUF, DWORD, LPDWORD, LPDWORD,
                                LPWSAOVERLAPPED, LPWSAOVERLAPPED_COMPLETION_ROUTINE);

static unsigned int Be32(const unsigned char* p)
{
    return ((unsigned int)p[0] << 24) | ((unsigned int)p[1] << 16) |
           ((unsigned int)p[2] << 8)  | (unsigned int)p[3];
}

// The client's varint (DarzaCore ByteReader / GameReader.readVarint).
static LONG ReadVarint(const unsigned char** pp, const unsigned char* end)
{
    const unsigned char* p = *pp;
    LONG result;
    int shift = 6;
    int signBit;
    unsigned char b;

    if (p >= end) return 0;
    b = *p++;
    result = (LONG)(b & 0x3F);
    signBit = (b & 0x40) != 0;   // the sign lives in the FIRST byte, not the last
    while (b & 0x80)
    {
        if (p >= end) break;
        b = *p++;
        result |= (LONG)(b & 0x7F) << shift;
        shift += 7;
        if (shift > 63) break;
    }
    *pp = p;
    return signBit ? -result : result;
}

static void RingPush(Ring* r, const unsigned char* frame, unsigned int len)
{
    LONG i = r->head;
    LONG tail = r->tail;
    unsigned int copy;
    unsigned long long q = 0;

    if (i - tail >= RING_RECORDS)
    {
        InterlockedIncrement64(&r->overflow);
        return;
    }
    QueryPerformanceCounter((LARGE_INTEGER*)&q);
    copy = len;
    if (copy > RING_PAYLOAD) copy = RING_PAYLOAD;
    r->qpc[i % RING_RECORDS] = q;
    r->len[i % RING_RECORDS] = copy;
    memcpy(r->data[i % RING_RECORDS], frame, copy);
    InterlockedExchange(&r->head, i + 1);
    InterlockedIncrement64(&r->frames);
    InterlockedExchangeAdd64(&r->bytes, (LONGLONG)len);
}

// Bounds-checked reader for one 0x56 payload.  A short read clears `ok`; the
// frame is then discarded whole, the same contract the client's own walkers
// use (a partial decode would desynchronise every later field).
typedef struct
{
    const unsigned char* p;
    const unsigned char* end;
    int ok;
} ProjReader;

static unsigned char PrU8(ProjReader* r)
{
    if (r->p >= r->end) { r->ok = 0; return 0; }
    return *r->p++;
}

static short PrI16(ProjReader* r)
{
    unsigned short v;
    if (r->end - r->p < 2) { r->ok = 0; return 0; }
    memcpy(&v, r->p, 2);
    r->p += 2;
    return (short)v;
}

static float PrF32(ProjReader* r)
{
    float v = 0.0f;
    if (r->end - r->p < 4) { r->ok = 0; return 0.0f; }
    memcpy(&v, r->p, 4);
    r->p += 4;
    return v;
}

static int PrBool(ProjReader* r)
{
    return PrU8(r) == 1;
}

static LONG PrVarint(ProjReader* r)
{
    LONG v;
    if (r->p >= r->end) { r->ok = 0; return 0; }
    v = ReadVarint(&r->p, r->end);
    return v;
}

// One GameProjectile, in the order of WIRE-STATE-SPEC.md section 2.4.  The
// damage block is read (it is part of the walk) but only the raw damage value
// and percentages are published; the dodge needs the position and angle.
static int ReadProjectile(ProjReader* r, ProjRec* out)
{
    memset(out, 0, sizeof *out);
    out->x = PrF32(r);
    out->y = PrF32(r);
    out->ownerId = PrVarint(r);
    out->startId = PrVarint(r);
    out->index = PrU8(r);
    out->slotIndex = PrU8(r);
    out->angle = PrF32(r);
    out->damage = PrVarint(r);
    out->damageHealthPct = PrF32(r);
    out->manaDamage = PrVarint(r);
    out->damageManaPct = PrF32(r);
    out->barrierDamage = PrVarint(r);
    out->damageBarrierPct = PrF32(r);
    out->amount = PrU8(r);
    if (out->amount > 1) out->angleGap = PrF32(r);   // float, not u8
    (void)PrVarint(r);                               // AffixType
    out->textureIndex = PrU8(r);
    out->ownerType = PrI16(r);
    out->spriteIndex = PrU8(r);
    if (PrBool(r)) out->flags |= 16u;                // CriticalHit
    out->criticalDamage = PrF32(r);
    if (PrBool(r))                                   // HasProcData
    {
        out->flags |= 1u;
        if (PrBool(r)) (void)PrI16(r);               // ProcAffixType
        else           (void)PrI16(r);               // ProcItemType
        (void)PrU8(r);                               // ProcType
        (void)PrU8(r);                               // ProcIndex
        (void)PrU8(r);                               // ProcProjIndex
    }
    if (PrBool(r)) out->flags |= 2u;                 // IsRicochet
    if (PrBool(r))                                   // HasTargetPosition
    {
        out->flags |= 4u;
        (void)PrF32(r); (void)PrF32(r);
    }
    if (PrBool(r))                                   // HasHomingTarget
    {
        out->flags |= 8u;
        out->homingTargetId = PrVarint(r);
    }
    return r->ok;
}

static void RejectProjectileFrame(const char* why, const unsigned char* payload, unsigned int plen)
{
    InterlockedIncrement64(&g_projRejected);
    if (g_proj) InterlockedIncrement64(&g_proj->rejected);
    if (g_logSpawns && plen >= 4)
        LogFmt("projectiles REJECT why=%s len=%u head=%02x%02x%02x%02x\n",
               why, plen, payload[0], payload[1], payload[2], payload[3]);
}

static void PushProjectile(const ProjRec* rec)
{
    ProjShared* s = g_proj;
    long long i;
    if (!s) return;
    i = s->head;
    memcpy(&s->rec[i % PROJ_RECORDS], rec, sizeof(ProjRec));   // one producer: under g_wireLock
    InterlockedIncrement64(&s->head);
    InterlockedIncrement64(&s->count);
    InterlockedIncrement64(&g_projCount);
    g_lastProjX = rec->x;
    g_lastProjY = rec->y;
    g_lastProjAngle = rec->angle;
    if (g_logSpawns)
    {
        SYSTEMTIME st;
        GetLocalTime(&st);
        LogFmt("spawn t=%02d:%02d:%02d.%03d owner=%d start=%d idx=%u slot=%u type=%d "
               "pos=(%.3f,%.3f) angle=%.4f gap=%.4f amount=%u dmg=%d flags=%u "
               "player=(%.3f,%.3f)\n",
               (int)st.wHour, (int)st.wMinute, (int)st.wSecond, (int)st.wMilliseconds,
               rec->ownerId, rec->startId, (unsigned)rec->index, (unsigned)rec->slotIndex,
               rec->ownerType, (double)rec->x, (double)rec->y, (double)rec->angle,
               (double)rec->angleGap, (unsigned)rec->amount, rec->damage, rec->flags,
               (double)g_playerX, (double)g_playerY);
    }
}

static void RejectHitFrame(const char* why, const unsigned char* payload, unsigned int plen)
{
    (void)payload;
    InterlockedIncrement64(&g_hitRejected);
    if (g_hit) InterlockedIncrement64(&g_hit->rejected);
    if (g_logHits) LogFmt("hit REJECT why=%s len=%u\n", why, plen);
}

static void PushHit(const HitRec* rec)
{
    HitShared* s = g_hit;
    long long i;
    if (!s) return;
    i = s->head;
    memcpy(&s->rec[i % HIT_RECORDS], rec, sizeof(HitRec));   // one producer: under g_wireLock
    InterlockedIncrement64(&s->head);
    InterlockedIncrement64(&s->count);
    InterlockedIncrement64(&g_hitCount);
    g_lastHitPid = rec->projectileId;
    g_lastHitOid = rec->objectId;
    g_lastHitPlayerProj = rec->playerProj;
    if (g_logHits)
    {
        SYSTEMTIME st;
        GetLocalTime(&st);
        LogFmt("hit t=%02d:%02d:%02d.%03d pid=%d oid=%d playerproj=%d player=(%.3f,%.3f)\n",
               (int)st.wHour, (int)st.wMinute, (int)st.wSecond, (int)st.wMilliseconds,
               rec->projectileId, rec->objectId, rec->playerProj,
               (double)g_playerX, (double)g_playerY);
    }
}

// Parse one `ProjHit` payload (starts at the 2-byte packet id).  `Time` is read
// because it is part of the walk, but the published age anchor is the receive
// QPC: the client's own clock and the probe's clock are not the same epoch, and
// the host already anchors spawns on qpc.
static void ParseProjHit(const unsigned char* payload, unsigned int plen)
{
    ProjReader r;
    HitRec h;
    LONG time, pid, oid;
    int playerProj;
    LARGE_INTEGER q;

    r.p = payload + 2;
    r.end = payload + plen;
    r.ok = 1;
    time = PrVarint(&r);
    pid = PrVarint(&r);
    oid = PrVarint(&r);
    playerProj = PrBool(&r);
    (void)time;
    if (!r.ok || pid < 0 || oid < 0)
    {
        RejectHitFrame("walk", payload, plen);
        return;
    }
    if (r.p != r.end)
    {
        RejectHitFrame("trailing", payload, plen);
        return;
    }
    QueryPerformanceCounter(&q);
    memset(&h, 0, sizeof h);
    h.qpc = (unsigned long long)q.QuadPart;
    h.projectileId = pid;
    h.objectId = oid;
    h.playerProj = playerProj;
    PushHit(&h);
    InterlockedIncrement64(&g_hitFrames);
    if (g_hit) InterlockedIncrement64(&g_hit->frames);
}

// Parse one `Projectiles` payload (starts at the 2-byte packet id).  Accept the
// frame only when the walk consumes it exactly and the aoe tail is empty: an
// AoeProjectile with bomb data cannot be walked yet, and a half-decoded tail
// would be worse than a counted rejection.
static void ParseProjectiles(const unsigned char* payload, unsigned int plen)
{
    ProjReader r;
    ProjRec batch[64];
    int count, i;
    LARGE_INTEGER q;

    r.p = payload + 2;
    r.end = payload + plen;
    r.ok = 1;
    (void)PrVarint(&r);              // ProjectilesId (batch id, echoed by the ack)
    count = (int)PrVarint(&r);
    if (!r.ok || count < 0 || count > (int)(sizeof batch / sizeof batch[0]))
    {
        RejectProjectileFrame("count", payload, plen);
        return;
    }
    for (i = 0; i < count; i++)
    {
        if (!ReadProjectile(&r, &batch[i]))
        {
            RejectProjectileFrame("walk", payload, plen);
            return;
        }
    }
    // The aoe tail follows the normal projectiles, so the batch above is already
    // complete.  Its tail is not walked (the AoeProjectile bomb block is not
    // reversed); publish the spawns and say the tail was skipped rather than
    // throwing away a whole frame's projectiles, which is most of a dungeon's.
    {
        int aoe = (int)PrVarint(&r);
        if (!r.ok)
        {
            RejectProjectileFrame("walk", payload, plen);
            return;
        }
        if (aoe == 0 && r.p != r.end)
        {
            RejectProjectileFrame("trailing", payload, plen);
            return;
        }
        if (aoe > 0 && g_logSpawns)
            LogFmt("projectiles AOE-SKIP len=%u aoe=%d projectiles=%d\n",
                   plen, aoe, count);
    }

    QueryPerformanceCounter(&q);
    for (i = 0; i < count; i++)
    {
        batch[i].qpc = (unsigned long long)q.QuadPart;
        PushProjectile(&batch[i]);
    }
    InterlockedIncrement64(&g_projFrames);
    if (g_proj) InterlockedIncrement64(&g_proj->frames);
}

// Parse one complete frame: census + the two packets the dodge needs immediately.
static void OnFrame(const char* dir, const unsigned char* frame, unsigned int len)
{
    unsigned int id;
    const unsigned char* payload;

    if (len < 4) return;
    payload = frame + 4;
    if (len < 6) return;
    id = (unsigned int)payload[0] | ((unsigned int)payload[1] << 8);
    if (id < ID_TABLE) InterlockedIncrement64(&g_idCount[id]);
    else InterlockedIncrement64(&g_idOther);

    if (_stricmp(dir, "S") == 0 && id == 0x4A && len >= 14)
    {
        // client -> server Move: [f32 X][f32 Y] at payload+2
        float x, y;
        LARGE_INTEGER q;
        memcpy(&x, payload + 2, 4);
        memcpy(&y, payload + 6, 4);
        g_playerX = x;
        g_playerY = y;
        QueryPerformanceCounter(&q);
        InterlockedExchange64(&g_lastMoveQpc, q.QuadPart);
        InterlockedIncrement64(&g_moveSeq);
    }
    else if (_stricmp(dir, "R") == 0 && id == 0x05)
    {
        // MapInfo: the client's grid size.  S->C (recv) like Tiles.
        MapGridOnMapInfo(payload, len - 4);
    }
    else if (_stricmp(dir, "R") == 0 && id == 0x0A)
    {
        // Tiles: the collision grid, applied exactly as World.cs does.
        MapGridOnTiles(payload, len - 4);
    }
    else if (_stricmp(dir, "R") == 0 && id == 0x46 && len >= 8)
    {
        // GmHealthUpdate: [varint max][varint current].
        // The client's varint: 6 value bits and a sign bit in the first byte,
        // then 7-bit continuation groups (GameReader.readVarint mirrors this).
        const unsigned char* p = payload + 2;
        const unsigned char* end = frame + len;
        g_maxHealth = ReadVarint(&p, end);
        g_health = ReadVarint(&p, end);
    }
    else if (_stricmp(dir, "R") == 0 && id == 0x56)
    {
        ParseProjectiles(payload, len - 4);
    }
    else if (_stricmp(dir, "S") == 0 && id == 0x66)
    {
        // ProjHit is client->server: the client resolved a hit for a projectile.
        ParseProjHit(payload, len - 4);
    }
}

// Feed a byte stream into the frame parser, keeping incomplete frames.
static void Feed(const char* dir, Ring* ring, unsigned char* acc,
                 unsigned int* accLen, const unsigned char* data, unsigned int len)
{
    unsigned int off = 0;

    while (off < len)
    {
        unsigned int room = 65536 - *accLen;
        unsigned int take = len - off;
        if (take > room) take = room;
        memcpy(acc + *accLen, data + off, take);
        *accLen += take;
        off += take;

        // complete frames at the front
        for (;;)
        {
            unsigned int flen;
            if (*accLen < 4) break;
            flen = Be32(acc);
            if (flen < 2 || flen > FRAME_MAX)
            {
                // not Telepathy (or a corrupt stream): drop one byte and resync
                memmove(acc, acc + 1, *accLen - 1);
                (*accLen)--;
                continue;
            }
            if (*accLen < 4 + flen) break;
            RingPush(ring, acc, 4 + flen);
            OnFrame(dir, acc, 4 + flen);
            memmove(acc, acc + 4 + flen, *accLen - (4 + flen));
            *accLen -= 4 + flen;
        }

        if (*accLen == 65536)
        {
            // a stream that never frames: drop it rather than wedge the hook
            *accLen = 0;
            InterlockedIncrement64(&ring->dropped);
        }
    }
}

extern "C" int WSAAPI State_Send(SOCKET s, const char* buf, int len, int flags)
{
    if (g_captureWire && buf && len > 0)
    {
        if (g_wireLockReady) EnterCriticalSection(&g_wireLock);
        Feed("S", &g_send, g_sendAcc, &g_sendAccLen,
             (const unsigned char*)buf, (unsigned int)len);
        if (g_wireLockReady) LeaveCriticalSection(&g_wireLock);
    }
    return ((FnSendRecv)g_anchors[A_SEND].original)(s, buf, len, flags);
}

extern "C" int WSAAPI State_Recv(SOCKET s, char* buf, int len, int flags)
{
    int n = ((FnSendRecv)g_anchors[A_RECV].original)(s, buf, len, flags);
    if (g_captureWire && n > 0 && buf)
    {
        if (g_wireLockReady) EnterCriticalSection(&g_wireLock);
        Feed("R", &g_recv, g_recvAcc, &g_recvAccLen,
             (const unsigned char*)buf, (unsigned int)n);
        if (g_wireLockReady) LeaveCriticalSection(&g_wireLock);
    }
    return n;
}

extern "C" int WSAAPI State_WSASend(SOCKET s, LPWSABUF bufs, DWORD count,
                                    LPDWORD sent, DWORD flags,
                                    LPWSAOVERLAPPED ov,
                                    LPWSAOVERLAPPED_COMPLETION_ROUTINE cb)
{
    if (g_captureWire && bufs && count)
    {
        DWORD b;
        if (g_wireLockReady) EnterCriticalSection(&g_wireLock);
        for (b = 0; b < count; b++)
        {
            if (bufs[b].buf && bufs[b].len)
                Feed("S", &g_send, g_sendAcc, &g_sendAccLen,
                     (const unsigned char*)bufs[b].buf, bufs[b].len);
        }
        if (g_wireLockReady) LeaveCriticalSection(&g_wireLock);
    }
    return ((FnWSASend)g_anchors[A_WSASEND].original)(s, bufs, count, sent, flags, ov, cb);
}

extern "C" int WSAAPI State_WSARecv(SOCKET s, LPWSABUF bufs, DWORD count,
                                    LPDWORD recvd, LPDWORD flags,
                                    LPWSAOVERLAPPED ov,
                                    LPWSAOVERLAPPED_COMPLETION_ROUTINE cb)
{
    int r = ((FnWSARecv)g_anchors[A_WSARECV].original)(s, bufs, count, recvd, flags, ov, cb);
    if (g_captureWire && r == 0 && bufs && count && bufs[0].buf && recvd && *recvd)
    {
        if (g_wireLockReady) EnterCriticalSection(&g_wireLock);
        Feed("R", &g_recv, g_recvAcc, &g_recvAccLen,
             (const unsigned char*)bufs[0].buf, (unsigned int)*recvd);
        if (g_wireLockReady) LeaveCriticalSection(&g_wireLock);
    }
    return r;
}

// ---------------------------------------------------------------------------
//  IAT rewriting (hand-walk, same as N1Probe/Gate1Probe; restore on unload).
// ---------------------------------------------------------------------------
static void HookModuleIat(HMODULE module)
{
    BYTE* base = (BYTE*)module;
    IMAGE_DOS_HEADER* dos;
    IMAGE_NT_HEADERS* nt;
    IMAGE_DATA_DIRECTORY* dir;
    IMAGE_IMPORT_DESCRIPTOR* desc;
    int i;
    DWORD oldProtect;

    if (!base) return;
    dos = (IMAGE_DOS_HEADER*)base;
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
            unsigned ordinal = 0;
            if (thunk->u1.Ordinal & IMAGE_ORDINAL_FLAG)
                ordinal = (unsigned)(thunk->u1.Ordinal & 0xFFFF);
            else
                symbol = (const char*)(base + thunk->u1.AddressOfData) + 2;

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
//  Wire formatting.
// ---------------------------------------------------------------------------
static int g_wireCount = 0;
static unsigned int g_hexBytes = 96;   // payload bytes printed per frame

static void Hex(char* out, size_t outSize, const unsigned char* p, unsigned int n)
{
    static const char* digits = "0123456789abcdef";
    unsigned int i;
    size_t at = 0;
    for (i = 0; i < n && at + 3 < outSize; i++)
    {
        out[at++] = digits[p[i] >> 4];
        out[at++] = digits[p[i] & 15];
        out[at++] = ' ';
    }
    if (at) at--;
    out[at] = 0;
}

static void DrainRing(Ring* r, const char* dir)
{
    LONG tail = r->tail;
    LONG head = r->head;
    static char hexbuf[3 * RING_PAYLOAD + 1];
    static char line[3 * RING_PAYLOAD + 128];
    unsigned int shown = g_hexBytes;
    if (shown > RING_PAYLOAD) shown = RING_PAYLOAD;

    while (tail != head)
    {
        unsigned int idx = (unsigned int)(tail % RING_RECORDS);
        unsigned int len = r->len[idx];
        const unsigned char* f = r->data[idx];
        unsigned int id = 0;

        if (g_dumpWire && g_wireCount < g_dumpLimit)
        {
            if (len >= 6) id = (unsigned int)f[4] | ((unsigned int)f[5] << 8);
            Hex(hexbuf, sizeof hexbuf, f, len > shown ? shown : len);
            _snprintf_s(line, sizeof line, _TRUNCATE,
                        "frame %s t=%llu len=%u id=0x%04x%s hex=%s\n",
                        dir, r->qpc[idx], len, id, len > shown ? " trunc" : "", hexbuf);
            Log(line);
            g_wireCount++;
        }
        tail++;
        if (((tail & 255) == 0)) r->tail = tail;
    }
    r->tail = tail;
}

// The zone generation a consumer can key on.  It rises on a replaced World and on
// a replaced layer (runs 6 and 10 changed zone with the same World pointer).  The
// layer's identity is the CONTAINER and the child LIST objects, not the array they
// point at: a List reallocates its backing array as the zone fills up (run 10 grew
// from 371 to 786 nodes), and treating that as a zone change would retire every
// keyed threat mid-fight for no reason.  Declared here because `Snapshot` prints it;
// it is maintained by the projectile walk below.
static int  g_pmZone = 0;                        // published (0 = no zone yet)
static unsigned long long g_pmZoneContainer = 0; // the layer the walk is reading
static unsigned long long g_pmZoneList = 0;
static int  g_pmZoneValid = 0;                   // the two above have been adopted
static unsigned long long g_pmResolvedContainer = 0;  // set by PmResolve each call
static unsigned long long g_pmResolvedList = 0;
// The live player position the walk read this tick (from the player OBJECT, not the wire).
// The dodge host needs it: `drelayState.playerX` is the `Move` packet's position and updates
// at ~5 Hz, so a solver steering on it is up to 200 ms and several units behind the character
// -- measured on run projmem11 (2026-12-09), where the host's per-frame displacement was zero
// on 7 430 of 7 570 frames and 2-8 units on the rest.
static float g_pmPlayerX = 0.0f;
static float g_pmPlayerY = 0.0f;
static int   g_pmPlayerOk = 0;

static void Snapshot(double elapsed, double interval)
{
    LONG j;

    LogFmt("== t=%.1fs (interval %.1fs) ==\n", elapsed, interval);
    LogFmt("qpc frame=0x%llx frames=%lld rate=%.1f/s\n",
           g_frameRva, (long long)g_frames,
           interval > 0 ? (double)g_frames / interval : 0.0);
    LogFmt("wire send frames=%lld bytes=%lld overflow=%lld dropped=%lld\n",
           (long long)g_send.frames, (long long)g_send.bytes,
           (long long)g_send.overflow, (long long)g_send.dropped);
    LogFmt("wire recv frames=%lld bytes=%lld overflow=%lld dropped=%lld\n",
           (long long)g_recv.frames, (long long)g_recv.bytes,
           (long long)g_recv.overflow, (long long)g_recv.dropped);
    LogFmt("player x=%.4f y=%.4f moves=%lld health=%ld/%ld\n",
           (double)g_playerX, (double)g_playerY,
           (long long)g_moveSeq, (long)g_health, (long)g_maxHealth);
    LogFmt("projectiles frames=%lld spawns=%lld rejected=%lld last=(%.2f,%.2f) angle=%.3f\n",
           (long long)g_projFrames, (long long)g_projCount, (long long)g_projRejected,
           (double)g_lastProjX, (double)g_lastProjY, (double)g_lastProjAngle);
    LogFmt("hits frames=%lld hits=%lld rejected=%lld last pid=%d oid=%d playerproj=%d\n",
           (long long)g_hitFrames, (long long)g_hitCount, (long long)g_hitRejected,
           g_lastHitPid, g_lastHitOid, g_lastHitPlayerProj);
    LogFmt("discover state=%ld moveangle=0x%llx moving=0x%llx candidates=%ld "
           "steer state=%ld writes=%lld copies=%ld focus=%ld held=%ld angle=%.5f\n",
           (long)g_discoverState, g_moveAngleAddr, g_movingAddr,
           (long)g_candidateCount, (long)g_steerState,
           (long long)g_steerWrites, (long)g_steerAddrCount,
           (long)g_hasFocus, (long)g_heldKey, (double)g_steerAngleLive);
    LogFmt("direct hook=%ld hits=%lld world=0x%llx input=0x%llx drivewrites=%lld "
           "calls=%lld cmdCall=%lld angle=%.5f speed=%.4f moving=%ld\n",
           (long)g_hookState, (long long)g_hookHits, g_worldPtr, g_gameInputPtr,
           (long long)g_driveWrites, (long long)g_callCount,
           g_shared ? g_shared->cmdCall : 0LL,
           (double)g_lastAngle, (double)g_lastSpeed, (long)g_lastMoving);
    // The player's own input, as the dodge host reads it. `cmdScale` is what the actuator
    // will write as MoveSpeed, so a full-speed-only run is visible here rather than inferred
    // from a character that never walks slowly.
    LogFmt("input angle=%.5f moving=%ld speed=%.4f valid=%ld cmdScale=%.2f\n",
           (double)g_inputAngle, (long)g_inputMoving, (double)g_inputSpeed,
           (long)g_inputValid, (double)(g_shared ? g_shared->cmdScale : 0.0f));
    if (g_wantAim)
    {
        // `target=` is the client's own selection: a non-null Enemy* means FindTarget
        // ran and chose something with the widened cone. `readback` is what the field
        // held BEFORE the last write, so a gear recalculation that resets it shows up.
        LogFmt("aim state=%ld off=0x%llx value=%.2f readback=%.4f writes=%lld "
               "target=0x%llx player=0x%llx\n",
               (long)g_aimState, g_aimAssistOff, (double)g_aimAssistValue,
               (double)g_aimReadback, (long long)g_aimWrites,
               g_aimTarget, g_playerPtr);
    }
    if (g_wantFire)
    {
        // `shootingIn` is the byte BEFORE the write (0 on an unfocused frame, which is
        // the client's own clear); `attackingOut` is the client's answer after its call.
        LogFmt("fire state=%ld off=0x%llx writes=%lld shootingIn=%ld attacking=%ld\n",
               (long)g_fireState, g_shootingOff, (long long)g_fireWrites,
               (long)g_shootingIn, (long)g_attackingOut);
    }
    {
        // Checked (VirtualQuery) reads since the previous snapshot.  A steady-state
        // walk must read 0: every hot read goes through ReadFast.  Anything else in
        // the field is a syscall in the frame budget (see ReadField's comment).
        long long chkTotal = g_checkedReads;
        long long chk = chkTotal - g_chkPrev;
        g_chkPrev = chkTotal;
        LogFmt("projmem state=%ld mt=0x%llx count=%d vel=%d nodes=%d layeroff=0x%x listoff=%d "
               "frames=%lld spawns=%lld votes=%lld costus=%lld maxus=%lld faults=%d zone=%d "
               "pok=%d ppos=(%.2f,%.2f) rad=%d dmg=%d owner=%d ownknown=%d "
               "hits=0x%x own=0x%x dmgoff=0x%x radiusoff=0x%x disc=%d/%lld chk=%lld\n",
               (long)g_pmState, g_pmMt, g_pmCount, g_pmVelCount, g_pmNodeCount,
               (unsigned)g_pmLayerFound, g_pmListFound,
               g_pmFrames, g_pmSpawnsSeen, g_pmVotes,
               g_pmCostUs, g_pmCostMax, g_pmFaults, g_pmZone,
               g_pmPlayerOk, (double)g_pmPlayerX, (double)g_pmPlayerY,
               g_pmDescrRadius, g_pmDescrDamage, g_pmOwnerFlagged, g_pmOwnerKnownCount,
               g_pmHitsOff, g_pmOwnOff, g_pmDmgOff, g_pmRadiusOff,
               PmRadiusBestVotes(), g_pmRadiusScans, chk);
    }

    // top packet ids, so the log says what the client is actually seeing
    {
        LONG best[8];
        int b, k;
        for (b = 0; b < 8; b++) best[b] = -1;
        for (j = 0; j < ID_TABLE; j++)
        {
            LONG64 c = g_idCount[j];
            if (!c) continue;
            for (k = 0; k < 8; k++)
            {
                if (best[k] < 0 || c > g_idCount[best[k]])
                {
                    int m;
                    for (m = 7; m > k; m--) best[m] = best[m - 1];
                    best[k] = j;
                    break;
                }
            }
        }
        Log("packets:");
        for (b = 0; b < 8; b++)
        {
            if (best[b] < 0) break;
            LogFmt(" 0x%02x=%lld", (unsigned)best[b], (long long)g_idCount[best[b]]);
        }
        LogFmt(" other=%lld\n", (long long)g_idOther);
    }

    // QPC sites, frame band first (a wrong frameriva is visible here)
    {
        int printed = 0;
        for (j = 0; j < g_used && j < MAX_SITES && printed < 6; j++)
        {
            double rate;
            if (!g_sites[j].rva) continue;
            rate = interval > 0 ? (double)g_sites[j].hits / interval : 0.0;
            if (rate < 15.0 || rate > 300.0) continue;
            LogFmt("site qpc 0x%llx hits=%lld rate=%.1f/s\n",
                   g_sites[j].rva, g_sites[j].hits, rate);
            printed++;
        }
        for (j = 0; j < g_used && j < MAX_SITES && printed < 10; j++)
        {
            double rate;
            if (!g_sites[j].rva) continue;
            rate = interval > 0 ? (double)g_sites[j].hits / interval : 0.0;
            if (rate >= 15.0 && rate <= 300.0) continue;
            LogFmt("site qpc 0x%llx hits=%lld rate=%.1f/s\n",
                   g_sites[j].rva, g_sites[j].hits, rate);
            printed++;
        }
    }
    Log("\n");

    // per-window counters
    InterlockedExchange64(&g_frames, 0);
    for (j = 0; j < g_used && j < MAX_SITES; j++) g_sites[j].hits = 0;
    for (j = 0; j < ID_TABLE; j++) g_idCount[j] = 0;
    g_idOther = 0;
}

// Publish the hot state for a harness that wants to watch it live.
static void Publish(void)
{
    if (g_shared && g_shared->magic == SHARED_MAGIC)
    {
        g_shared->worldPtr = g_worldPtr;
        g_shared->gameInputPtr = g_gameInputPtr;
        g_shared->hookState = (int)g_hookState;
        g_shared->hookHits = g_hookHits;
        g_shared->callCount = g_callCount;
        g_shared->driveWrites = g_driveWrites;
        g_shared->lastAngle = g_lastAngle;
        g_shared->lastMoveSpeed = g_lastSpeed;
        g_shared->lastMoving = (int)g_lastMoving;
    }
    if (!g_shared) return;
    g_shared->frames        = g_frames;
    g_shared->sendFrames    = g_send.frames;
    g_shared->recvFrames    = g_recv.frames;
    g_shared->sendBytes     = g_send.bytes;
    g_shared->recvBytes     = g_recv.bytes;
    g_shared->playerX       = g_playerX;
    g_shared->playerY       = g_playerY;
    g_shared->moveSeq       = (unsigned int)g_moveSeq;
    g_shared->lastMoveQpc   = g_lastMoveQpc;
    g_shared->health        = (unsigned int)g_health;
    g_shared->maxHealth     = (unsigned int)g_maxHealth;
    g_shared->moveAngleAddr = g_moveAngleAddr;
    g_shared->movingAddr    = g_movingAddr;
    g_shared->candidates    = g_candidateCount;
    g_shared->steerAngle    = g_steerAngleLive;
    g_shared->steerWrites   = g_steerWrites;
    g_shared->steerState    = g_steerState;
    g_shared->steerCopies   = (int)g_steerAddrCount;
    g_shared->focus         = (int)g_hasFocus;
    g_shared->held          = (int)g_heldKey;
    g_shared->discoverState = (unsigned int)g_discoverState;
    g_shared->projState   = (int)g_pmState;
    g_shared->projCount   = g_pmCount;
    g_shared->projMt      = (int)(g_pmMt & 0xFFFFFFFFull);
    g_shared->projNodes   = g_pmNodeCount;
    g_shared->projLayerOff = g_pmLayerFound;
    g_shared->projListOff = g_pmListFound;
    g_shared->projZone    = g_pmZone;
    g_shared->projCostUs  = g_pmCostUs;
    g_shared->aimState      = (int)g_aimState;
    g_shared->aimAssistOff  = g_aimAssistOff;
    g_shared->aimValue      = g_aimAssistValue;
    g_shared->aimReadback   = g_aimReadback;
    g_shared->aimWrites     = g_aimWrites;
    g_shared->aimTarget     = g_aimTarget;
    g_shared->fireState     = (int)g_fireState;
    g_shared->shootingOff   = g_shootingOff;
    g_shared->shootingIn    = (int)g_shootingIn;
    g_shared->attackingOut  = (int)g_attackingOut;
    g_shared->fireWrites    = g_fireWrites;
    g_shared->playerPtr     = g_playerPtr;
}

// ---------------------------------------------------------------------------
//  Memory scanning.  All reads under SEH; the probe never faults the host.
// ---------------------------------------------------------------------------
static int ReadU32(unsigned long long addr, unsigned int* out)
{
    __try { *out = *(volatile unsigned int*)addr; return 1; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return 0; }
}

static int ReadF32(unsigned long long addr, float* out)
{
    __try { *out = *(volatile float*)addr; return 1; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return 0; }
}

static int ReadBytes(unsigned long long addr, void* out, unsigned int n)
{
    __try { memcpy(out, (const void*)addr, n); return 1; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return 0; }
}

// A read that is *checked* before it is attempted.  ReadBytes alone turned a
// scan survivor into a stall: one candidate address lived in a committed private
// region that a plain load does not return from quickly, and the discovery thread
// sat in it with no further log line (2026-12-08, the first direct-call run).
// VirtualQuery costs one syscall and answers "committed and readable" first.
//
// IT IS NOT A STEADY-STATE READ. VirtualQuery takes the process address-space
// lock, so it is cheap only while nothing else is changing mappings -- measured
// 0.44 us quiet and 9.7 us with four allocator threads churning on a 24-core box.
// Inside the client it is far worse: the walk's cost log says ~200 us per bullet
// with 3 checked reads and ~420 us with 4, i.e. ~60-100 us per VirtualQuery under
// the game's own allocation/GC traffic. At 4 checked reads per bullet per tick
// that is tens of milliseconds per tick -- the 2026-12-10 microstutter -- and the
// 2 s move survey's ~1 200 checked reads are the older periodic hitch. ReadFast
// below is the same read without the syscall, and it is what every steady-state
// caller uses; ReadField is for addresses the probe has NOT earned.
static volatile unsigned long long g_readingAddr = 0;

static int ReadField(unsigned long long addr, void* out, unsigned int n)
{
    MEMORY_BASIC_INFORMATION mbi;
    DWORD prot;
    InterlockedIncrement64(&g_checkedReads);
    g_readingAddr = addr;
    if (!VirtualQuery((LPCVOID)addr, &mbi, sizeof mbi)) return 0;
    if (mbi.State != MEM_COMMIT) return 0;
    prot = mbi.Protect;
    if (prot & (PAGE_GUARD | PAGE_NOACCESS)) return 0;
    if (!(prot & (PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY |
                  PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)))
        return 0;
    {
        int ok = ReadBytes(addr, out, n);
        g_readingAddr = 0;
        return ok;
    }
}

// The steady-state read.  The address comes from a chain the probe has already
// validated (World -> layer -> List -> object, a MethodTable that is inside the
// image, or the measured World -> GameScene -> GameInput hops), so the only
// failure this has to survive is the object being freed between two reads -- and
// SEH catches that.  It deliberately skips VirtualQuery; see the comment above.
// A freed or recycled node is refused either by the fault or by the MethodTable
// sanity check its caller applies next.
static int ReadFast(unsigned long long addr, void* out, unsigned int n)
{
    return ReadBytes(addr, out, n);
}

// ===========================================================================
//  Projectile memory walk: the live positions, read from the client's objects.
//
//  WHY THIS EXISTS.  `Projectiles` (0x56) is a spawn event, never a position
//  (WIRE-STATE-SPEC section 2.4), so the wire path can only predict where a
//  bullet is.  The old JIT hook read the live `Projectile` objects instead:
//  `SensorRead.cs` walked `World.GameObjectLayer.Children` and
//  `TrajectorySampler.cs` read `Projectile.Position` and called the game's own
//  `ProjDesc.GetPosition`.  This is that read, natively and without reflection.
//
//  WHAT IS KNOWN, AND WHAT IS DISCOVERED.
//  Measured on 5.9.0 (DIRECT-CALL.md section 3): `World -> Player` +0x3E8 and
//  `Player.Position` +0x14C.  `Node.Position` is declared on the base class, so
//  every node -- a projectile included -- carries its position at the same
//  +0x14C.  That is verified rather than assumed: the player object is itself a
//  child of the game-object layer, so a candidate child list is accepted only
//  when it CONTAINS the player pointer and the player node's position agrees
//  with the client's own `Move` packet.  A wrong offset fails that test.
//
//  `World -> GameObjectLayer` and `Node._children` are NOT measured on 5.9.0 and
//  the AOT image is obfuscated (no type names: `metablob.py find Projectile` is
//  ABSENT), so the layer is found by scanning the World object's fields for a
//  container whose `List<Node>`/`Node[]` holds the player.  That is the same
//  differential idea as the MoveAngle scan, with the player pointer as the
//  witness instead of a key press.  Once found the offsets are logged and also
//  pinned in the ini (`layeroff`/`listoff`/`listmode`) so a later run skips the
//  scan.
//
//  TYPE IDENTITY.  `obj is Projectile` needs the Projectile MethodTable, which
//  nothing publishes on AOT, so it is LEARNED: each wire spawn carries a
//  position, and a node that was not in the layer on the previous frame and
//  appears within a few units of a recent spawn is a bullet; after enough
//  agreeing observations its MethodTable (GC mark bits masked) becomes the
//  filter.  Every vote is logged, so a wrong filter is visible rather than
//  silent.
//
//  SAFETY.  Every read is inside SEH; a fault aborts that frame's walk and is
//  counted, never propagated.  The walk runs on the game thread, from the QPC
//  frame anchor, which is where the old managed hook read the same objects.
// ===========================================================================
#define PM_NAME    "drelayProjMem"
#define PM_MAGIC   0x4D525044u          // "DRPM"
// VERSION 2 adds the descriptor half: collision radius, damage, and (when the
// cluster validates) speed/lifetime.  Version 1 records were 24 bytes and carried
// only position, measured velocity, MethodTable and serial; a version-1 reader
// still works against a version-1 producer, and the host reads both (ProbeMemory.cs).
#define PM_VERSION 2u
#define PM_MAX_REC   512
#define PM_MAX_NODES 3072
#define PM_HASH      8192
#define PM_HASH_PROBE 16
#define PM_NODE_MAX_BYTES 0x1000

typedef struct
{
    float x, y;        // live position (Node.Position)
    float vx, vy;      // measured velocity, from the previous frame's position
    float radius;      // Projectile.Radius, the client's collision disc; 0 = unknown
    float speed;       // reserved (no descriptor read any more); always 0
    float lifetime;    // reserved; the host's `--lifetime` covers the horizon
    int   damage;      // Projectile.Damage -- the rolled shot damage; 0 = unknown
    int   mt;          // MethodTable, mark bits masked (diagnostic)
    int   serial;      // the node's `+0xD0` serial (the version-1 `flags`)
    unsigned int owner;// bit0 HitsPlayer, bit1 PlayerOwned, bit2 IsAbility,
                       // bit3 LocalSeedDerived (not read), bit4 radius/damage read valid,
                       // bit5 the ownership pair itself was read validly
    float size;        // radius / 0.2, the sprite extent the disc came from
} PmRec;

typedef struct
{
    unsigned int magic;
    unsigned int version;
    unsigned int pid;
    unsigned int pad0;
    volatile long long seq;        // odd while a frame is being written
    volatile long long frames;     // walks that published
    volatile int count;            // bullets in rec[]
    volatile int state;            // 0 off, 1 discovering, 2 armed, 3 failed
    volatile int mt;               // learned Projectile MethodTable (low 32 bits)
    volatile int nodes;            // nodes walked last frame
    volatile int layeroff;         // World -> container (or -> List in mode 2)
    volatile int listoff;          // container -> List (-1 = container is the List)
    volatile int listmode;         // 0 List field, 1 Node[] field, 2 List at World+layeroff
    volatile int pad1;
    volatile long long costUs;     // last walk, microseconds
    volatile long long maxCostUs;
    volatile long long spawnsSeen;// spawn records correlated against nodes
    volatile long long votes;      // MethodTable observations
    volatile float playerX;
    volatile float playerY;
    // Zone generation.  `serial` (PmRec.flags) is unique per node at one tick and
    // stable over a node's life, but it is ZONE-scoped: run 9 saw the same two
    // serials (1457/1458) in two consecutive zones.  A consumer that keys anything
    // by serial therefore has to know when the zone changed, and neither `count`
    // nor `nodes` is a safe witness (a List reallocates as it grows).  So the walk
    // publishes the answer: `zone` rises when the World is replaced OR when the
    // layer object / child list the walk is reading is replaced (runs 6 and 10
    // returned to the Nexus with the same World and a different layer).
    volatile int zone;                 // 104: zone generation, 0 = no zone yet
    // Whether the LIVE player position in `playerX`/`playerY` (96/100) is valid. Those two
    // fields are read from the player OBJECT on every walk, not from the wire: the dodge
    // must not steer on `drelayState.playerX`, which is the `Move` packet's position and
    // updates at ~5 Hz (run projmem11: the host's per-frame displacement was zero on 7 430
    // of 7 570 frames). A failed object read publishes (0,0), so the flag is what keeps a
    // host from believing the player teleported to the origin.
    volatile int   playerOK;           // 108: 1 = the object read above succeeded this walk
    // The field half (version 2).  These are the NODE offsets the walk is reading, so
    // a run reports the layout it actually found (0 = not discovered yet):
    //   hitsOff    the node offset of `Projectile.HitsPlayer`
    //   ownOff     the node offset of `Projectile.PlayerOwned` (116; was `DescOff`)
    //   damageOff  the node offset of the `int Projectile.Damage`
    //   radiusOff  the node offset of the `float Projectile.Radius` (124; was `SizeOff`)
    // The AOT layout is not the declaration order (see "Projectile field read" below),
    // so none of these follows from another; each is discovered on its own evidence.
    volatile int   hitsOff;            // 112
    volatile int   ownOff;             // 116
    volatile int   damageOff;          // 120
    volatile int   radiusOff;          // 124
    PmRec rec[PM_MAX_REC];
} PmShared;

static_assert(sizeof(PmRec) == 48, "PmRec is read by the host (record stride)");
static_assert(offsetof(PmShared, rec) == 128, "PmShared header is 128 bytes");
static_assert(offsetof(PmShared, zone) == 104, "zone is read by the dodge host at 104");
static_assert(offsetof(PmShared, playerOK) == 108, "playerOK is read by the dodge host at 108");
static_assert(offsetof(PmShared, hitsOff) == 112, "hitsOff is read by the dodge host at 112");
static_assert(offsetof(PmShared, radiusOff) == 124, "radiusOff is read by the dodge host at 124");

// `Projectile.UpdateRadius` is `Radius = (float)Desc.Size * <0.2> * Affix.ProjectileSize
// * QualitySize` (Projectile.cs:1864-1873); the 0.2 is the float constant-pool entry the
// call site uses, not the double entry the resolved decomp prints.  The walk publishes
// both `size` and `radius` so a build with a different factor is visible in one run.
#define PM_DEFAULT_RADIUS_K  0.2f

static PmShared* g_pm = NULL;
static HANDLE     g_pmMap = NULL;

// ===========================================================================
//  Collision grid (`drelayMapGrid`).
//
//  WHY THIS EXISTS.  The dodge needs the map's collision cells as a plain array
//  around the player.  The wire carries them in two packets the client already
//  understands completely:
//
//    MapInfo (0x05, S->C)  string8 Name, string8 AssetName, varint Width,
//                          varint Height, then fields we do not need.
//    Tiles   (0x0A, S->C)  varint TileCount, per tile { varint Type, dX, dY }
//                          with running X,Y accumulators, then varint
//                          CollisionRunCount, per run a varint
//                          (gap << 1) | (collision == 5).
//
//  THEN THE CLIENT APPLIES EVERY TILE LISTED IN THE PACKET:
//  `World.cs` does `array[tile.X, tile.Y] = tile.Collision` for each one, so a
//  tile listed with no collision run CLEARS a wall a previous Tiles packet put
//  there.  Only nonzero collisions ride the run list.  This block mirrors that
//  rule exactly; a packet that does not walk to its last byte is rejected whole,
//  never partially applied.
//
//  WHY A PROBE-OWNED FULL GRID.  The published block is a fixed 128x128 window
//  around the player (a host can read it without knowing W/H), and the origin
//  changes every time the player moves.  Mirroring the full grid here means the
//  per-frame work is a 16 KiB copy, not a re-read of the client's managed array,
//  and the cells keep the client's own layout `index = x*H + y`.
//
//  The block is a double-written snapshot (`seq` odd while writing), the same
//  contract `drelayProjMem` uses.
// ===========================================================================
#define MG_NAME        "drelayMapGrid"
#define MG_MAGIC       0x474D5244u      /* "DRMG" little-endian */
#define MG_VERSION     1u
#define MG_WINDOW      128
#define MG_MAX_DIM     4096             /* per axis, also the W*H cap */
#define MG_MAX_TILES   8192             /* scratch-table cap; a bigger packet is rejected */
#define MG_WINDOW_LOG_MS 2000

typedef struct
{
    unsigned int magic;                        /*   0 */
    unsigned int version;                      /*   4 */
    unsigned int pid;                          /*   8 */
    unsigned int pad0;                         /*  12 */
    volatile long long seq;                    /*  16 odd while writing; double-write */
    volatile long long frames;                 /*  24 window publishes that wrote cells */
    volatile int present;                      /*  32 1 = MapInfo seen, cells current */
    volatile int width;                        /*  36 window width (128) */
    volatile int height;                       /*  40 window height (128) */
    volatile int originX;                      /*  44 world cell x of window[0] */
    volatile int originY;                      /*  48 world cell y of window[0] */
    volatile int mapWidth;                     /*  52 client grid W from MapInfo */
    volatile int mapHeight;                    /*  56 client grid H from MapInfo */
    volatile unsigned int generation;          /*  60 rises on every MapInfo */
    volatile unsigned int windowGeneration;    /*  64 generation the cells came from */
    volatile unsigned int pad1;                /*  68 */
    volatile long long mapInfoFrames;          /*  72 MapInfo packets seen */
    volatile long long tileFrames;             /*  80 Tiles packets decoded+applied */
    volatile long long tileRejected;           /*  88 Tiles packets rejected whole */
    volatile long long collisionCells;         /*  96 nonzero cells in the FULL grid */
    volatile long long lastTileQpc;            /* 104 */
    volatile int windowChanges;                /* 112 window publishes (cells only) */
    volatile int tilesBeforeMap;               /* 116 Tiles with no MapInfo (rejected) */
    volatile int lastReject;                   /* 120 MG_REJ_*, 0 = none */
    volatile int pad2;                         /* 124 */
    unsigned char cells[MG_WINDOW * MG_WINDOW];/* 128 row-major [y][x] */
} MapGridShared;

/* The host reads the block by offset (its CollisionWindow uses Cells[cy*Width+cx]),
   so an accidental field move is a silent wrong read, not a compile error. */
static_assert(offsetof(MapGridShared, magic)             == 0,   "MapGridShared.magic offset");
static_assert(offsetof(MapGridShared, version)           == 4,   "MapGridShared.version offset");
static_assert(offsetof(MapGridShared, pid)               == 8,   "MapGridShared.pid offset");
static_assert(offsetof(MapGridShared, seq)               == 16,  "MapGridShared.seq offset");
static_assert(offsetof(MapGridShared, frames)            == 24,  "MapGridShared.frames offset");
static_assert(offsetof(MapGridShared, present)           == 32,  "MapGridShared.present offset");
static_assert(offsetof(MapGridShared, width)             == 36,  "MapGridShared.width offset");
static_assert(offsetof(MapGridShared, height)            == 40,  "MapGridShared.height offset");
static_assert(offsetof(MapGridShared, originX)           == 44,  "MapGridShared.originX offset");
static_assert(offsetof(MapGridShared, originY)           == 48,  "MapGridShared.originY offset");
static_assert(offsetof(MapGridShared, mapWidth)          == 52,  "MapGridShared.mapWidth offset");
static_assert(offsetof(MapGridShared, mapHeight)         == 56,  "MapGridShared.mapHeight offset");
static_assert(offsetof(MapGridShared, generation)        == 60,  "MapGridShared.generation offset");
static_assert(offsetof(MapGridShared, windowGeneration)  == 64,  "MapGridShared.windowGeneration offset");
static_assert(offsetof(MapGridShared, mapInfoFrames)     == 72,  "MapGridShared.mapInfoFrames offset");
static_assert(offsetof(MapGridShared, tileFrames)        == 80,  "MapGridShared.tileFrames offset");
static_assert(offsetof(MapGridShared, tileRejected)      == 88,  "MapGridShared.tileRejected offset");
static_assert(offsetof(MapGridShared, collisionCells)    == 96,  "MapGridShared.collisionCells offset");
static_assert(offsetof(MapGridShared, lastTileQpc)       == 104, "MapGridShared.lastTileQpc offset");
static_assert(offsetof(MapGridShared, windowChanges)     == 112, "MapGridShared.windowChanges offset");
static_assert(offsetof(MapGridShared, tilesBeforeMap)    == 116, "MapGridShared.tilesBeforeMap offset");
static_assert(offsetof(MapGridShared, lastReject)        == 120, "MapGridShared.lastReject offset");
static_assert(offsetof(MapGridShared, cells)             == 128, "MapGridShared.cells offset is read by the dodge host");
static_assert(sizeof(MapGridShared) == 128 + MG_WINDOW * MG_WINDOW,
              "MapGridShared is a 128-byte header plus 128x128 cells");

/* Reject reasons published in `lastReject`; the log names the same case. */
#define MG_REJ_NONE      0
#define MG_REJ_WALK      1
#define MG_REJ_DIMS      2
#define MG_REJ_ALLOC     3
#define MG_REJ_COUNT     4
#define MG_REJ_RUNS      5
#define MG_REJ_INDEX     6
#define MG_REJ_TRAILING  7
#define MG_REJ_NOMAP     8

static MapGridShared* g_mg = NULL;
static HANDLE         g_mgMap = NULL;

/* Probe-owned mirror of the client's byte[W,H], index x*H + y (the client's own
   layout).  Only touched under `g_mgLock`. */
static unsigned char* g_mgGrid = NULL;
static int            g_mgW = 0;
static int            g_mgH = 0;
static int            g_mgPresent = 0;             /* a MapInfo was applied */
static unsigned int   g_mgGeneration = 0;          /* starts at 1 */
static int            g_mgDirty = 0;               /* cells changed since the last publish */
static long long      g_mgCollisionCells = 0;      /* nonzero cells in the full grid */
static long long      g_mgMapInfoFrames = 0;
static long long      g_mgTileFrames = 0;
static long long      g_mgTileRejected = 0;
static long long      g_mgLastTileQpc = 0;
static int            g_mgWindowChanges = 0;
static int            g_mgTilesBeforeMap = 0;
static int            g_mgLastReject = MG_REJ_NONE;
static int            g_mgTilesInGen = 0;          /* applied packets this generation */
static int            g_mgPublishedPresent = 0;    /* what the last publish said */
static int            g_mgOriginX = 0;             /* what the last publish used */
static int            g_mgOriginY = 0;
static long long      g_mgFrames = 0;              /* publishes that wrote cells */
static unsigned int   g_mgWindowGeneration = 0;    /* what the cells were copied from */
static unsigned int   g_mgLoggedWindowGen = 0xFFFFFFFFu;
static long long      g_mgLastWindowLogQpc = 0;
static int            g_mgRejectLogs = 0;
static int            g_mapGridLog = 0;

/* Serialises the net thread's MapInfo/Tiles application against the tick
   thread's window copy and header writes.  Lock order is g_wireLock -> g_mgLock:
   the net thread already holds the wire lock inside OnFrame and nothing that
   holds g_mgLock ever takes g_wireLock.  The game thread must never take
   g_wireLock, so ProjMemFrame only ever sees g_mgLock. */
static CRITICAL_SECTION g_mgLock;
static volatile LONG   g_mgLockReady = 0;

/* Decode scratch.  The net thread is serialised by g_wireLock, so these need no
   lock of their own; a packet larger than the cap is rejected before it is
   applied. */
static short         g_mgTx[MG_MAX_TILES];
static short         g_mgTy[MG_MAX_TILES];
static unsigned char g_mgTc[MG_MAX_TILES];

static void MgRejectLog(const char* kind, const char* why)
{
    /* Throttled: a client that never sends MapInfo would otherwise fill the log
       at the Tiles rate -- but the first few packets must still be visible. */
    if (g_mgRejectLogs < 8 || (g_mgRejectLogs % 100) == 0)
        LogFmt("mapgrid reject kind=%s why=%s\n", kind, why);
    g_mgRejectLogs++;
}

static int MgReasonFromWhy(const char* why)
{
    if (strcmp(why, "dims") == 0) return MG_REJ_DIMS;
    if (strcmp(why, "alloc") == 0) return MG_REJ_ALLOC;
    if (strcmp(why, "count") == 0) return MG_REJ_COUNT;
    if (strcmp(why, "runs") == 0) return MG_REJ_RUNS;
    if (strcmp(why, "runindex") == 0) return MG_REJ_INDEX;
    if (strcmp(why, "trailing") == 0) return MG_REJ_TRAILING;
    if (strcmp(why, "nomap") == 0) return MG_REJ_NOMAP;
    return MG_REJ_WALK;
}

static void MgRejectTiles(const char* why)
{
    int reason = MgReasonFromWhy(why);
    if (g_mgLockReady)
    {
        EnterCriticalSection(&g_mgLock);
        g_mgTileRejected++;
        g_mgLastReject = reason;
        LeaveCriticalSection(&g_mgLock);
    }
    MgRejectLog("tiles", why);
}

/* MapInfo (0x05, S->C).  Two length-prefixed strings, then Width/Height.  The
   fields after them (Music, ...) are deliberately not walked: this probe needs
   only the grid size, and a packet is accepted as long as those four reads fit. */
static void MapGridOnMapInfo(const unsigned char* payload, unsigned int plen)
{
    ProjReader r;
    LONG w = 0;
    LONG h = 0;
    unsigned int i;
    unsigned char* grid = NULL;
    size_t cells;
    const char* why = NULL;
    unsigned int gen = 0;
    int reason;

    r.p = payload + 2;
    r.end = payload + plen;
    r.ok = 1;
    for (i = 0; i < 2 && why == NULL; i++)
    {
        int strLen = PrU8(&r);
        if (!r.ok || r.end - r.p < strLen) why = "walk";
        else r.p += strLen;
    }
    if (why == NULL)
    {
        w = PrVarint(&r);
        h = PrVarint(&r);
        if (!r.ok) why = "walk";
    }
    if (why == NULL && (w < 1 || h < 1 || w > MG_MAX_DIM || h > MG_MAX_DIM))
        why = "dims";
    if (why == NULL)
    {
        cells = (size_t)w * (size_t)h;
        if (cells > (size_t)MG_MAX_DIM * (size_t)MG_MAX_DIM)
        {
            why = "dims";
        }
        else
        {
            grid = (unsigned char*)malloc(cells);
            if (!grid) why = "alloc";
            else memset(grid, 0, cells);
        }
    }

    if (!g_mgLockReady)
    {
        if (grid) free(grid);
        return;
    }

    EnterCriticalSection(&g_mgLock);
    g_mgMapInfoFrames++;
    if (why != NULL)
    {
        /* A world we cannot represent must not leave the previous world's walls
           readable under a new generation: drop the grid, bump the generation and
           publish "absent" until a usable MapInfo arrives. */
        if (g_mgGrid) { free(g_mgGrid); g_mgGrid = NULL; }
        g_mgW = 0;
        g_mgH = 0;
        g_mgPresent = 0;
        g_mgDirty = 0;
        g_mgCollisionCells = 0;
        g_mgTilesInGen = 0;
        g_mgGeneration++;
        reason = MgReasonFromWhy(why);
        g_mgLastReject = reason;
        if (g_mg)
        {
            g_mg->generation = g_mgGeneration;
            g_mg->present = 0;
        }
        gen = g_mgGeneration;
    }
    else
    {
        if (g_mgGrid) free(g_mgGrid);
        g_mgGrid = grid;
        grid = NULL;
        g_mgW = (int)w;
        g_mgH = (int)h;
        g_mgPresent = 1;
        g_mgDirty = 1;
        g_mgCollisionCells = 0;
        g_mgTilesInGen = 0;
        g_mgGeneration++;              /* starts at 1 on the first world */
        /* The host must not read the old cells under the new generation before
           the next publish has copied them: mark the block absent right here. */
        if (g_mg)
        {
            g_mg->generation = g_mgGeneration;
            g_mg->present = 0;
        }
        gen = g_mgGeneration;
    }
    LeaveCriticalSection(&g_mgLock);

    if (grid) free(grid);              /* the loser of a racing MapInfo (impossible today) */
    if (why != NULL)
    {
        MgRejectLog("mapinfo", why);
        return;
    }
    LogFmt("mapgrid world gen=%u map=%dx%d\n", gen, (int)w, (int)h);
}

/* Tiles (0x0A, S->C).  Decode the whole packet into scratch first; a short read,
   trailing bytes, or an out-of-range run index rejects the packet whole. */
static void MapGridOnTiles(const unsigned char* payload, unsigned int plen)
{
    ProjReader r;
    LONG tileCountVar;
    LONG runCountVar;
    LONG type;
    LONG dx;
    LONG dy;
    LONG v;
    LONG col;
    unsigned int count;
    unsigned int runCount;
    unsigned int i;
    unsigned int ux = 0;
    unsigned int uy = 0;
    long long idx = 0;
    long long gap;
    int x;
    int y;
    int gen;
    int haveMap;
    int logged;
    long long cells;
    LARGE_INTEGER q;

    if (!g_mgLockReady) return;

    /* Check the world before spending the decode: a Tiles packet with no MapInfo
       has no grid to apply to, and is the "tiles before map" counter's whole
       purpose.  Both handlers run on the net thread under g_wireLock, so the
       generation cannot change between this check and the apply below. */
    EnterCriticalSection(&g_mgLock);
    haveMap = (g_mgPresent && g_mgGrid != NULL) ? 1 : 0;
    if (!haveMap)
    {
        g_mgTilesBeforeMap++;
        g_mgTileRejected++;
        g_mgLastReject = MG_REJ_NOMAP;
        LeaveCriticalSection(&g_mgLock);
        MgRejectLog("tiles", "nomap");
        return;
    }
    gen = (int)g_mgGeneration;
    LeaveCriticalSection(&g_mgLock);

    r.p = payload + 2;
    r.end = payload + plen;
    r.ok = 1;
    tileCountVar = PrVarint(&r);
    if (!r.ok || tileCountVar < 0 || tileCountVar > MG_MAX_TILES)
    {
        MgRejectTiles("count");
        return;
    }
    count = (unsigned int)tileCountVar;
    for (i = 0; i < count; i++)
    {
        type = PrVarint(&r);           /* the tile sprite; not needed for collision */
        dx = PrVarint(&r);
        dy = PrVarint(&r);
        (void)type;
        if (!r.ok)
        {
            MgRejectTiles("walk");
            return;
        }
        /* The client stores X/Y as short with wraparound, so mirror that exactly
           rather than letting an int accumulator diverge on a far map. */
        ux += (unsigned int)dx;
        uy += (unsigned int)dy;
        x = (int)(ux & 0xFFFFu);
        y = (int)(uy & 0xFFFFu);
        if (x >= 0x8000) x -= 0x10000;
        if (y >= 0x8000) y -= 0x10000;
        g_mgTx[i] = (short)x;
        g_mgTy[i] = (short)y;
        g_mgTc[i] = 0;                 /* tiles not named by a run keep collision 0 */
    }
    runCountVar = PrVarint(&r);
    if (!r.ok || runCountVar < 0 || runCountVar > MG_MAX_TILES)
    {
        MgRejectTiles("runs");
        return;
    }
    runCount = (unsigned int)runCountVar;
    for (i = 0; i < runCount; i++)
    {
        v = PrVarint(&r);
        if (!r.ok)
        {
            MgRejectTiles("walk");
            return;
        }
        gap = (long long)(v >> 1);
        col = (v & 1) ? 5 : 1;
        idx += gap;
        if (idx < 0 || idx >= (long long)count)
        {
            MgRejectTiles("runindex");
            return;
        }
        g_mgTc[(size_t)idx] = (unsigned char)col;
    }
    if (r.p != r.end)
    {
        MgRejectTiles("trailing");
        return;
    }

    QueryPerformanceCounter(&q);
    EnterCriticalSection(&g_mgLock);
    if (!g_mgPresent || !g_mgGrid || (int)g_mgGeneration != gen)
    {
        g_mgTileRejected++;
        g_mgLastReject = MG_REJ_NOMAP;
        LeaveCriticalSection(&g_mgLock);
        MgRejectLog("tiles", "nomap");
        return;
    }
    for (i = 0; i < count; i++)
    {
        size_t at;
        unsigned char oldCell;
        unsigned char newCell;
        x = (int)g_mgTx[i];
        y = (int)g_mgTy[i];
        /* The client writes only in-bounds indices (`uint < GetLength`). */
        if (x < 0 || y < 0 || x >= g_mgW || y >= g_mgH) continue;
        at = (size_t)x * (size_t)g_mgH + (size_t)y;
        oldCell = g_mgGrid[at];
        newCell = g_mgTc[i];
        if (oldCell != newCell)
        {
            if (oldCell == 0 && newCell != 0) g_mgCollisionCells++;
            else if (oldCell != 0 && newCell == 0) g_mgCollisionCells--;
            g_mgGrid[at] = newCell;
        }
    }
    g_mgDirty = 1;
    g_mgTileFrames++;
    g_mgLastTileQpc = (long long)q.QuadPart;
    g_mgTilesInGen++;
    logged = (g_mgTilesInGen == 1 || (g_mgTilesInGen % 100) == 0) ? 1 : 0;
    cells = g_mgCollisionCells;
    gen = (int)g_mgGeneration;
    LeaveCriticalSection(&g_mgLock);

    if (logged)
        LogFmt("mapgrid tiles gen=%u n=%d runs=%d cells=%lld\n",
               (unsigned int)gen, (int)count, (int)runCount, cells);
}

/* Copy the 128x128 window around the player and publish the block.  Called from
   the TOP of ProjMemFrame on every tick, but writes only when the state changed. */
static void MapGridFrame(void)
{
    float px;
    float py;
    int ox;
    int oy;
    int presentNow;
    int need;
    unsigned int gen;
    int y;
    int x;
    long long walls = 0;
    int windows = 0;
    LARGE_INTEGER now;

    if (!g_mgLockReady) return;

    /* The live player object's position when the walk has it; the wire `Move`
       position is the fallback (and is what the offline fixture publishes). */
    if (g_pm && g_pm->playerOK)
    {
        px = g_pm->playerX;
        py = g_pm->playerY;
    }
    else
    {
        px = g_playerX;
        py = g_playerY;
    }
    /* A non-finite or wild position would make the (int) cast and the origin
       arithmetic undefined; skip this tick rather than publish a garbage origin. */
    if (!(px > -1.0e9f && px < 1.0e9f && py > -1.0e9f && py < 1.0e9f)) return;
    ox = (int)px - 64;                 /* C truncation, same as the client's focus */
    oy = (int)py - 64;

    EnterCriticalSection(&g_mgLock);
    presentNow = (g_mgPresent && g_mgGrid != NULL) ? 1 : 0;
    if (!presentNow)
    {
        /* An absent world has to be visible once (world change, invalid MapInfo);
           after that there is nothing to write until a MapInfo arrives. */
        need = (g_mgPublishedPresent != 0) ? 1 : 0;
    }
    else
    {
        need = (g_mgDirty || ox != g_mgOriginX || oy != g_mgOriginY ||
                g_mgWindowGeneration != g_mgGeneration) ? 1 : 0;
    }
    if (!need || !g_mg)
    {
        LeaveCriticalSection(&g_mgLock);
        return;
    }

    gen = g_mgGeneration;
    InterlockedIncrement64(&g_mg->seq);
    g_mg->present = presentNow;
    g_mg->width = MG_WINDOW;
    g_mg->height = MG_WINDOW;
    g_mg->originX = ox;
    g_mg->originY = oy;
    g_mg->mapWidth = presentNow ? g_mgW : 0;
    g_mg->mapHeight = presentNow ? g_mgH : 0;
    g_mg->generation = gen;
    g_mg->mapInfoFrames = g_mgMapInfoFrames;
    g_mg->tileFrames = g_mgTileFrames;
    g_mg->tileRejected = g_mgTileRejected;
    g_mg->tilesBeforeMap = g_mgTilesBeforeMap;
    g_mg->lastReject = g_mgLastReject;
    g_mg->lastTileQpc = g_mgLastTileQpc;
    if (presentNow)
    {
        for (y = 0; y < MG_WINDOW; y++)
        {
            int wy = oy + y;
            for (x = 0; x < MG_WINDOW; x++)
            {
                int wx = ox + x;
                unsigned char cell;
                /* Out-of-map cells are walls, exactly like the legacy adapter's
                   rule; the host may then treat the window as a closed box. */
                if (wx < 0 || wy < 0 || wx >= g_mgW || wy >= g_mgH) cell = 1;
                else cell = g_mgGrid[(size_t)wx * (size_t)g_mgH + (size_t)wy];
                g_mg->cells[y * MG_WINDOW + x] = cell;
                if (cell) walls++;
            }
        }
        g_mgWindowGeneration = g_mgGeneration;
        g_mg->windowGeneration = gen;
        g_mg->collisionCells = g_mgCollisionCells;
        g_mgWindowChanges++;
        g_mg->windowChanges = g_mgWindowChanges;
        g_mgDirty = 0;
        g_mgFrames++;
        g_mg->frames = g_mgFrames;
        windows = 1;
    }
    else
    {
        g_mgWindowGeneration = g_mgGeneration;
        g_mg->windowGeneration = gen;
        g_mg->collisionCells = 0;
        g_mg->windowChanges = g_mgWindowChanges;
        g_mg->frames = g_mgFrames;
    }
    g_mgOriginX = ox;
    g_mgOriginY = oy;
    g_mgPublishedPresent = presentNow;
    InterlockedIncrement64(&g_mg->seq);
    LeaveCriticalSection(&g_mgLock);

    QueryPerformanceCounter(&now);
    if (gen != g_mgLoggedWindowGen)
    {
        g_mgLoggedWindowGen = gen;
        g_mgLastWindowLogQpc = (long long)now.QuadPart;
        LogFmt("mapgrid window gen=%u origin=(%d,%d) present=%d walls=%d\n",
               gen, ox, oy, presentNow, (int)walls);
    }
    else if (g_mapGridLog && windows)
    {
        double elapsedMs = 0.0;
        if (g_mgLastWindowLogQpc)
            elapsedMs = (double)(now.QuadPart - g_mgLastWindowLogQpc) * 1000.0 /
                        (g_qpf > 0.0 ? g_qpf : 1.0);
        if (g_mgLastWindowLogQpc == 0 || elapsedMs >= (double)MG_WINDOW_LOG_MS)
        {
            g_mgLastWindowLogQpc = (long long)now.QuadPart;
            LogFmt("mapgrid window gen=%u origin=(%d,%d) present=%d walls=%d\n",
                   gen, ox, oy, presentNow, (int)walls);
        }
    }
}

// The image range a MethodTable must fall inside.  AOT MethodTables are emitted
// into the image; a value outside it is a misread pointer, not a type.
static unsigned long long g_imageSize = 0;

// Configuration (ini / environment, same precedence as everything else here).
static int  g_pmWant = 0;
static int  g_pmFind = 1;
static unsigned long long g_pmLayerOff = 0;          // 0 = discover
static long long g_pmListOff = -1;                   // -1 = discover
static int  g_pmListMode = 0;
static unsigned long long g_pmMtWanted = 0;          // 0 = learn from spawns
static unsigned long long g_pmWorldAddr = 0;         // test seam: absolute World*
static unsigned long long g_pmNodeXOff = 0;          // 0 = use posxoff
static int  g_pmMax = PM_MAX_REC;
static unsigned long long g_pmStride = 1;
static int  g_pmDump = 0;

// Runtime state.
static int  g_pmModeFound = 3;       // 3 = not found
static long long g_pmAttempts = 0;
static int  g_pmDumps = 0;
static int  g_pmNoWorldLogged = 0;
static int  g_pmDiscoverLogged = 0;
static int  g_pmWorldDumped = 0;
static int  g_pmDiscoverTries = 0;
static int  g_pmGiveUpLogged = 0;
static int  g_pmLooseLogged = 0;
static int  g_pmBadWorldLogs = 0;    // the three "which hop failed" lines are capped
static int  g_pmNoPlayerLogs = 0;
static int  g_pmBadPosLogs = 0;
static int  g_pmLocateFails = 0;
static int  g_pmSkipVotes = 0;
static int  g_pmPinned = 0;         // offsets came from config, still unverified
static int  g_pmPinFails = 0;
static int  g_pmPinLogged = 0;
static int  g_pmLearnProbeLogged = 0;
static long long g_pmLearningFrames = 0;  // walks spent looking for the projectile type
// The discovery scan is incremental across ticks: `g_pmScanOff` is where the next
// attempt resumes, so a 50 ms budget cannot cost the pass its progress.
static int  g_pmScanOff = 8;
static int  g_pmScanPasses = 0;
static unsigned long long g_pmLastWalkQpc = 0;   // for the velocity's dt
static float g_pmWalkDtSec = 0.0f;
static int  g_pmBulletsLogged = 0;
static char g_pmWhy[96] = "off";

// Identity across ticks (handoff item 5): the +0x15C candidate is refuted, so the
// next live run needs the SAME bullet node dumped twice with the walk between the
// dumps.  Whatever field changes with the position and is unique per node is the
// id; the diff of the two dumps answers it without a new build.
static unsigned long long g_pmDumpFirstNode = 0;
static long long g_pmDumpFirstFrame = 0;
static int  g_pmDumpSecond = 0;
static int  g_pmDumpPeerDone = 0;
static int  g_pmDumpWireDone = 0;    // one full-size node that a wire spawn explained
static int  g_pmDumpNoWireDone = 0;  // one full-size node no live spawn explained

// The World object is replaced by a zone change, so the pointer is refreshed on
// every integrator tick instead of latched once (run 3 went blind for 150 s on a
// dangling World).  The change is debounced over two ticks so a call site that
// alternates two pointers cannot reset the walk every frame.
static unsigned long long g_pmWorldCand = 0;
static int  g_pmWorldCandHits = 0;
static int  g_pmWorldChanges = 0;

// Velocity evidence: run 3 published bullets (count>0) but never printed the
// `projmem bullets ... vel=` line, which means every published velocity was zero.
// These counters make the next run say why instead of staying silent.
static int  g_pmVelLogged = 0;          // one line when velocity first works
static int  g_pmVelNoneLogged = 0;
// The first bullet is not always the one with a known velocity (its previous
// entry can be missing or stale while its neighbours are fine), so the evidence
// line reports a real measured sample, not rec[0].
static float g_pmVelSampleX = 0.0f;
static float g_pmVelSampleY = 0.0f;
static float g_pmVelSampleVx = 0.0f;
static float g_pmVelSampleVy = 0.0f;
static float g_pmVelMax = 0.0f;         // fastest bullet this walk, u/s
static long long g_pmVelNoneSince = 0;  // frame at which a zero-velocity streak began
static long long g_pmPrevMiss = 0;      // bullets with no previous frame entry
static long long g_pmPrevJump = 0;      // bullets whose previous entry was >4 u away
static long long g_pmDtZero = 0;        // bullets skipped because dt was unusable
static long long g_pmSame = 0;          // bullets whose position did not change at all

// The node's per-object serial at `+0xD0`, MEASURED over runs 6-9: unique across
// the nodes of one class at one tick (run 6: 1866-1869; run 7: 515/520/524; run 8:
// 347/349), stable over 20 walks (run 8: the whole node unchanged; run 9: a moving
// bullet kept 1457), and repeated across a zone change (run 9: 1457/1458 in two
// consecutive zones) -- so it is a ZONE-scoped key, not a process id.  It is
// published in `PmRec.flags` for the consumer; the pointer remains the fallback
// within a zone.  `+0x15C`, the previous candidate, is refuted (1.0f / per-zone
// float) and is still read only as a tripwire.
static unsigned long long g_pmSerialOff = 0xD0;
static unsigned long long g_pmIdOff = 0x15C;
static unsigned int g_pmBulletSer[8];   // read inside the walk's SEH block
static unsigned int g_pmBulletId[8];    // the +0x15C tripwire, same block

// Vote tally for the MethodTable, so one odd node cannot define the filter.
// `moved` counts the frames in which a node of that table was seen to move: a
// static class sitting at the spawn point collects votes exactly like a bullet
// (runs 3 and B learned such a class, then published positions that never
// changed), so movement is the discriminator the votes alone cannot be.
// `firstVoteQpc` is the walk of the first vote: the vote fallback is not allowed
// to fire inside the observation window it opens, because `moved=0` at that
// moment means "not watched yet", not "static" (run 6 learned a class that moved
// on the very next walk, and its LEARNED line still said moved=0).
typedef struct
{
    unsigned long long mt;
    int votes;
    int moved;
    unsigned long long firstVoteQpc;
} PmVote;
static PmVote g_pmVote[4];
static int g_pmVoteUsed = 0;

// The previous frame's node set, for "is this node new" and for velocity.
static unsigned long long g_pmPrevPtr[PM_HASH];
static float g_pmPrevX[PM_HASH];
static float g_pmPrevY[PM_HASH];

// Nodes first seen recently, waiting for the spawn announcement that explains them
// (a predicting client can create the node before the packet arrives).
#define PM_PEND  128
typedef struct
{
    unsigned long long node;
    unsigned long long mt;
    unsigned long long qpc;
    float x;
    float y;
    int voted;
} PmPending;
static PmPending g_pmPend[PM_PEND];
static int  g_pmPendAt = 0;
static long long g_pmPendVoted = 0;
static long long g_pmPendExpired = 0;
static int  g_pmVotesHere = 0;

// Vote-gate coverage, reported once per survey window while learning.  Run 7 spent
// 10 minutes with three votes in total: the gate is the only thing that can say
// whether that is "spawns never came" (spawns=0), "new nodes were never near one"
// (new>0, near=0, with the smallest distance) or "votes were cast but not enough"
// (near>0, votes=near).  Without it the failure looks identical to "the list has no
// projectiles", which is a different fix (listoff=392).
static long long g_pmGateNew = 0;
static long long g_pmGateNear = 0;
static long long g_pmGateSpawns = 0;
static long long g_pmGateVotes = 0;
static float g_pmGateMin = 1.0e9f;

// What the spawn announcements actually sit next to.  Runs 7 and 8 learned a class
// three votes near a spawn could reach, while the class that moved most in the layer
// (and in run 6's accepted read) never got a vote.  Guessing which is the projectile
// class has failed twice; the next run needs the data: for the first few announcement
// windows, the new nodes within 15 u, with their MethodTable, distance and unit
// direction (`+0xB8/+0xBC`).  Then "bullets are at the muzzle but 7 u out" and "the
// bullets are in another list" are distinguishable by reading.
#define PM_NEAR_LOGS 12
#define PM_NEAR_MAX  4
static int  g_pmNearLogs = 0;

// Once-a-second movement survey: which MethodTables in the layer actually move.
#define PM_SURVEY 1024
static unsigned long long g_pmSurveyQpc = 0;
static unsigned long long g_pmSurveyPrevPtr[PM_SURVEY];
static float g_pmSurveyPrevX[PM_SURVEY];
static float g_pmSurveyPrevY[PM_SURVEY];
static unsigned long long g_pmSurveyCurPtr[PM_SURVEY];
static float g_pmSurveyCurX[PM_SURVEY];
static float g_pmSurveyCurY[PM_SURVEY];
static int  g_pmSurveyCount = 0;
// The previous snapshot, hashed by node pointer.  The first cut matched every node
// against every previous pointer -- 1024 x 1024 comparisons every 2 s -- which was a
// periodic hitch of its own; the index is built once per survey and looked up in
// O(1).  `index + 1`, so 0 means empty.
#define PM_SURVEY_SLOTS 4096
static int  g_pmSurveyPrevIdx[PM_SURVEY_SLOTS];
static unsigned long long g_pmNodeCur[PM_MAX_NODES];
static float g_pmNodeX[PM_MAX_NODES];
static float g_pmNodeY[PM_MAX_NODES];
static PmRec g_pmRecs[PM_MAX_REC];

// One candidate child list, as discovery found it.
typedef struct
{
    unsigned long long container;
    unsigned long long list;
    unsigned long long arr;
    int count;
    int layerOff;
    int listOff;
    int mode;
    int playerIndex;
    int playerPosOk;
    int posMatch;
    float playerDist;
} PmCandidate;

static int PmInImage(unsigned long long v)
{
    unsigned long long size = g_imageSize ? g_imageSize : 0x10000000ull;
    return v >= g_base && v < g_base + size;
}

// A MethodTable is emitted into the image and starts with `u32 flags, u32
// baseSize` (NativeAOT MethodTable layout; validated on this image against
// System.GC, whose base size is 0x18).  Checking both rejects a World field that
// happens to point at .rdata: it would need plausible flags *and* a base size in
// the range any of this game's node types can have.
static int PmMtSane(unsigned long long mt)
{
    unsigned int flags = 0;
    unsigned int baseSize = 0;
    if (!PmInImage(mt)) return 0;
    if (!ReadU32(mt, &flags)) return 0;
    if (!ReadU32(mt + 4, &baseSize)) return 0;
    if (flags == 0) return 0;
    if (baseSize < 0x10u || baseSize > 0x1000u) return 0;
    return 1;
}

// `p` looks like an AOT object: aligned, readable, and its MethodTable (first
// qword, GC mark bits masked) is a sane MethodTable inside the image.  The object
// itself lives on the managed heap, so only the MethodTable is range-checked.
static int PmObjectMt(unsigned long long p, unsigned long long* mtOut)
{
    unsigned long long mt = 0;
    if (p < 0x10000ull || (p & 7ull) != 0) return 0;
    if (!ReadField(p, &mt, 8)) return 0;
    mt &= ~7ull;
    if (mt == 0 || !PmMtSane(mt)) return 0;
    if (mtOut) *mtOut = mt;
    return 1;
}

// The steady-state form of the same check, for PmResolve's per-tick chain walk.
// The candidates there are the World, its layer, the container and the child List
// -- all measured, all re-verified every tick by this very MethodTable check, so a
// VirtualQuery on each would buy nothing but an address-space-lock syscall per
// tick. A freed object faults under SEH and is refused, exactly like a bad one.
static int PmObjectMtFast(unsigned long long p, unsigned long long* mtOut)
{
    unsigned long long mt = 0;
    if (p < 0x10000ull || (p & 7ull) != 0) return 0;
    if (!ReadFast(p, &mt, 8)) return 0;
    mt &= ~7ull;
    if (mt == 0 || !PmMtSane(mt)) return 0;
    if (mtOut) *mtOut = mt;
    return 1;
}

static int PmPlausibleCoord(float v)
{
    return v > -100000.0f && v < 100000.0f;
}

static int PmReadPos(unsigned long long node, float* x, float* y)
{
    unsigned long long off = g_pmNodeXOff ? g_pmNodeXOff : g_posXOff;
    float nx = 0.0f;
    float ny = 0.0f;
    if (!ReadF32(node + off, &nx) || !ReadF32(node + off + 4, &ny)) return 0;
    if (!PmPlausibleCoord(nx) || !PmPlausibleCoord(ny)) return 0;
    *x = nx;
    *y = ny;
    return 1;
}

static unsigned int PmHashSlot(unsigned long long p)
{
    unsigned long long h = (p >> 4) * 2654435761ull;
    return (unsigned int)(h ^ (h >> 13)) & (PM_HASH - 1);
}

static void PmPrevClear(void)
{
    memset(g_pmPrevPtr, 0, sizeof g_pmPrevPtr);
}

static int PmPrevFind(unsigned long long p, float* x, float* y)
{
    unsigned int slot = PmHashSlot(p);
    int i;
    for (i = 0; i < PM_HASH_PROBE; i++)
    {
        unsigned int at = (slot + (unsigned int)i) & (PM_HASH - 1);
        if (g_pmPrevPtr[at] == 0) return -1;
        if (g_pmPrevPtr[at] == p)
        {
            if (x) *x = g_pmPrevX[at];
            if (y) *y = g_pmPrevY[at];
            return (int)at;
        }
    }
    return -1;
}

static void PmPrevInsert(unsigned long long p, float x, float y)
{
    unsigned int slot = PmHashSlot(p);
    int i;
    for (i = 0; i < PM_HASH_PROBE; i++)
    {
        unsigned int at = (slot + (unsigned int)i) & (PM_HASH - 1);
        if (g_pmPrevPtr[at] == 0 || g_pmPrevPtr[at] == p)
        {
            g_pmPrevPtr[at] = p;
            g_pmPrevX[at] = x;
            g_pmPrevY[at] = y;
            return;
        }
    }
}

static void PmDumpObject(const char* tag, unsigned long long node, int bytes)
{
    static unsigned char buf[0x1000];
    char hex[3 * 32 + 8];
    int off;
    if (bytes > (int)sizeof buf) bytes = (int)sizeof buf;
    if (!ReadBytes(node, buf, (unsigned int)bytes))
    {
        LogFmt("objdump %s node=0x%llx UNREADABLE\n", tag, node);
        return;
    }
    LogFmt("objdump %s node=0x%llx bytes=%d posxoff=0x%llx\n",
           tag, node, bytes, (unsigned long long)g_posXOff);
    for (off = 0; off + 32 <= bytes; off += 32)
    {
        Hex(hex, sizeof hex, buf + off, 32);
        LogFmt("  +%03x %s\n", off, hex);
    }
}

// One child array, examined.  TWO WITNESSES, because the layer is worth finding
// even when one of them is unavailable on a build:
//   * the player object pointer appears among the elements (strict identity), and
//   * an element's `Node.Position` is where the client's own `Move` says the
//     player is (position only).  The second one still works if `World.Player` is
//     not at the expected offset, which is exactly the unknown on a new build.
// A candidate needs at least one of them; a wrong list of nodes has neither.
static int PmExamArray(unsigned long long arr, int count, int layerOff, int listOff, int mode,
                       unsigned long long player, float px, float py, PmCandidate* out)
{
    int i;
    int idx = -1;
    int posMatch = -1;
    int invalid = 0;

    if (!PmObjectMt(arr, NULL)) return 0;
    if (count < 1 || count > 2048) return 0;

    for (i = 0; i < count; i++)
    {
        unsigned long long node = 0;
        if (!ReadField(arr + 16 + (unsigned long long)i * 8, &node, 8)) return 0;
        if (node == player) idx = i;
        // A live list may contain a node that was removed mid-walk, but a list
        // that is not a list of objects must be rejected early: the first run's
        // scan spent 6.5 s inside one tick on large arrays of non-nodes.
        if (!PmObjectMt(node, NULL))
        {
            if (++invalid > 2) return 0;
        }
        if (posMatch < 0)
        {
            float nx = 0.0f;
            float ny = 0.0f;
            if (PmReadPos(node, &nx, &ny))
            {
                float d2 = (nx - px) * (nx - px) + (ny - py) * (ny - py);
                if (d2 < 2.25f) posMatch = i;
            }
        }
    }
    if (idx < 0 && posMatch < 0)
    {
        // A structurally valid child list with neither witness is still the most
        // useful thing a failed discovery can report: it names a candidate the
        // next attempt (or the operator, pinning the offsets) can use.
        if (g_pmLooseLogged < 6 && count >= 4)
        {
            g_pmLooseLogged++;
            LogFmt("projfind loose layeroff=0x%x listoff=%d mode=%d count=%d arr=0x%llx\n",
                   (unsigned)layerOff, listOff, mode, count, arr);
        }
        return 0;
    }

    memset(out, 0, sizeof *out);
    out->list = arr;
    out->arr = arr;
    out->count = count;
    out->layerOff = layerOff;
    out->listOff = listOff;
    out->mode = mode;
    out->playerIndex = idx;
    out->posMatch = posMatch;
    if (idx >= 0)
    {
        float nx = 0.0f;
        float ny = 0.0f;
        if (PmReadPos(player, &nx, &ny))
        {
            float d2 = (nx - px) * (nx - px) + (ny - py) * (ny - py);
            out->playerDist = (float)sqrt((double)d2);
            // The Move sample is up to one 200 ms tick old, so 2 u is the
            // tolerance that still rejects a wrong node and accepts a stale one.
            if (d2 < 4.0f) out->playerPosOk = 1;
        }
    }
    return 1;
}

// A `List<T>`'s backing store: `_items` at +8, `_size` at +0x10 (CoreCLR field
// order, and the only part of it this reader needs).
static int PmTryList(unsigned long long list, int layerOff, int listOff, int mode,
                     unsigned long long player, float px, float py, PmCandidate* out)
{
    unsigned long long arr = 0;
    unsigned int size = 0;
    unsigned int len = 0;

    if (!PmObjectMt(list, NULL)) return 0;
    if (!ReadField(list + 8, &arr, 8)) return 0;
    if (!ReadU32(list + 16, &size)) return 0;
    if (size < 1 || size > 8192) return 0;
    if (!PmObjectMt(arr, NULL)) return 0;
    if (!ReadU32(arr + 8, &len)) return 0;
    if ((int)len < (int)size || len > size + 4096u) return 0;

    // The list's `_size` is the live element count; the array may be longer.
    if (!PmExamArray(arr, (int)size, layerOff, listOff, mode, player, px, py, out)) return 0;
    out->container = (mode == 2) ? 0 : list;
    out->list = list;
    return 1;
}

// An array field rather than a `List<T>` field: length at +8, elements at +16.
static int PmTryArray(unsigned long long arr, int layerOff, int listOff, int mode,
                      unsigned long long player, float px, float py, PmCandidate* out)
{
    unsigned int len = 0;
    if (!ReadU32(arr + 8, &len)) return 0;
    if (!PmExamArray(arr, (int)len, layerOff, listOff, mode, player, px, py, out)) return 0;
    out->list = arr;
    return 1;
}

static void PmLogCandidate(const PmCandidate* c, int index)
{
    unsigned long long sample = 0;
    unsigned long long smt = 0;
    float sx = 0.0f;
    float sy = 0.0f;
    if (PmObjectMt(c->arr, NULL) && c->count > 0)
    {
        ReadField(c->arr + 16, &sample, 8);
        PmObjectMt(sample, &smt);
        PmReadPos(sample, &sx, &sy);
    }
    LogFmt("projfind cand n=%d layeroff=0x%x listoff=%d mode=%d count=%d "
           "playeridx=%d playerpos=%d playerdist=%.2f posmatch=%d "
           "arr=0x%llx elem0=0x%llx mt=0x%llx pos=(%.2f,%.2f)\n",
           index, (unsigned)c->layerOff, c->listOff, c->mode, c->count,
           c->playerIndex, c->playerPosOk, (double)c->playerDist, c->posMatch,
           c->arr, sample, smt, (double)sx, (double)sy);
}

// Resolve `Player.Position` against the client's own Move sample instead of
// trusting a documented offset. The first live run is why: the field begins at
// +0x148, not +0x14C, and reading four bytes late returned (y, z) -- plausible
// floats, a 133-unit "distance", and not one learned projectile.
static void PmCalibratePosOff(unsigned long long player, float wx, float wy)
{
    unsigned long long off;
    float x = 0.0f;
    float y = 0.0f;
    unsigned long long current = g_pmNodeXOff ? g_pmNodeXOff : g_posXOff;

    // The configured offset wins when it already agrees with the wire.
    if (PmReadPos(player, &x, &y) &&
        fabs((double)(x - wx)) < 0.1 && fabs((double)(y - wy)) < 0.1)
    {
        if (!g_pmDiscoverLogged)
        {
            LogFmt("projfind posxoff 0x%llx agrees with wire=(%.2f,%.2f)\n",
                   current, (double)wx, (double)wy);
        }
        return;
    }
    for (off = 0x40; off <= 0x300; off += 4)
    {
        if (!ReadF32(player + off, &x) || !ReadF32(player + off + 4, &y)) continue;
        if (fabs((double)(x - wx)) < 0.1 && fabs((double)(y - wy)) < 0.1)
        {
            g_pmNodeXOff = off;
            LogFmt("projfind posxoff CALIBRATED 0x%llx against wire=(%.2f,%.2f); "
                   "the configured 0x%llx read (%.2f,%.2f)\n",
                   off, (double)wx, (double)wy, current,
                   (double)x, (double)y);
            return;
        }
    }
    LogFmt("projfind posxoff NOT calibrated (no float pair matches wire=(%.2f,%.2f)); "
           "keeping 0x%llx\n", (double)wx, (double)wy, current);
}

// Ranking: the strict witness beats the positional one, and a larger list beats a
// smaller one only when the witnesses tie.
static int PmBetter(const PmCandidate* a, const PmCandidate* b)
{
    int sa = (a->playerPosOk ? 8 : 0) + (a->playerIndex >= 0 ? 4 : 0) + (a->posMatch >= 0 ? 2 : 0);
    int sb = (b->playerPosOk ? 8 : 0) + (b->playerIndex >= 0 ? 4 : 0) + (b->posMatch >= 0 ? 2 : 0);
    if (sa != sb) return sa > sb;
    return a->count > b->count;
}

// The one discovery pass.  Bounded (World's first 0x1000 bytes, a container's
// first 0x200), so a wrong World pointer costs a scan and not a hang.
static int PmDiscover(void)
{
    unsigned long long world;
    unsigned long long player = 0;
    unsigned long long playerMt = 0;
    unsigned long long containers = 0;
    unsigned long long nowQpc;
    DWORD64 budgetMs;
    float px = 0.0f;
    float py = 0.0f;
    int layerOff;
    int listOff;
    int found = 0;
    int logged = 0;
    int budgetHit = 0;
    PmCandidate best;
    PmCandidate cand;
    LARGE_INTEGER qpcNow;

    QueryPerformanceCounter(&qpcNow);
    nowQpc = (unsigned long long)qpcNow.QuadPart;
    budgetMs = GetTickCount64();

    memset(&best, 0, sizeof best);
    world = g_worldPtr ? g_worldPtr : g_pmWorldAddr;
    if (world == 0)
    {
        if (!g_pmNoWorldLogged)
        {
            g_pmNoWorldLogged = 1;
            Log("projfind waiting: no World pointer yet (the integrator detour has not run)\n");
        }
        return 0;
    }
    if (!PmObjectMt(world, NULL))
    {
        // Capped: a stale World used to print this every attempt, thousands of
        // lines that buried the rest of the log (run 3 after its zone change).
        if (g_pmBadWorldLogs++ < 3)
        {
            LogFmt("projfind World=0x%llx is not an object; image=[0x%llx,0x%llx)\n",
                   world, g_base, g_base + (g_imageSize ? g_imageSize : 0x10000000ull));
        }
        return 0;
    }
    if (!ReadField(world + g_playerOff, &player, 8) || !PmObjectMt(player, &playerMt))
    {
        if (g_pmNoPlayerLogs++ < 3)
        {
            LogFmt("projfind World=0x%llx has no object at +0x%llx (World->Player)\n",
                   world, (unsigned long long)g_playerOff);
        }
        return 0;
    }
    if (!PmReadPos(player, &px, &py))
    {
        if (g_pmBadPosLogs++ < 3)
        {
            LogFmt("projfind player=0x%llx position at +0x%llx is not plausible\n",
                   player, (unsigned long long)g_posXOff);
        }
        return 0;
    }
    {
        float objX = px;
        float objY = py;
        int wireFresh = (g_moveSeq > 0) &&
                        (nowQpc - (unsigned long long)g_lastMoveQpc) < (unsigned long long)(0.6 * g_qpf);
        // The client's own `Move` sample is the independent witness -- but only
        // while it is FRESH. The first run used a login-time sample after a zone
        // change and reported a 133-unit "player distance" from a player who had
        // not moved: a stale sample is not a witness, it is a second unknown.
        if (wireFresh && PmPlausibleCoord(g_playerX) && PmPlausibleCoord(g_playerY))
        {
            px = g_playerX;
            py = g_playerY;
            PmCalibratePosOff(player, px, py);
        }
        if (!g_pmDiscoverLogged)
        {
            g_pmDiscoverLogged = 1;
            LogFmt("projfind start world=0x%llx player=0x%llx playermt=0x%llx "
                   "objpos=(%.2f,%.2f) wire=(%.2f,%.2f) wirefresh=%d posxoff=0x%llx "
                   "image=[0x%llx,0x%llx)\n",
                   world, player, playerMt, (double)objX, (double)objY,
                   (double)px, (double)py, wireFresh,
                   (unsigned long long)(g_pmNodeXOff ? g_pmNodeXOff : g_posXOff),
                   g_base, g_base + (g_imageSize ? g_imageSize : 0x10000000ull));
            PmDumpObject("player", player, 0x180);
        }
    }

    for (layerOff = g_pmScanOff; layerOff < 0x1000; layerOff += 8)
    {
        unsigned long long container = 0;
        // A scan is a diagnostic, not a stall: the first live run spent 6.5 s
        // inside one tick. The budget bounds one tick, and the scan RESUMES at
        // the offset it reached -- aborting the pass instead is what made the
        // second live run give up 22 containers in, before the layer at 0x728.
        // Checked every offset, not every fourth: run 3 still overran to 137 ms,
        // because a single container can cost tens of ms and the check was four
        // containers apart.
        if (GetTickCount64() - budgetMs > 50)
        {
            budgetHit = 1;
            break;
        }
        if (!ReadField(world + (unsigned long long)layerOff, &container, 8)) continue;
        if (!PmObjectMt(container, NULL)) continue;
        containers++;

        // Mode 2: the field IS the list.
        if (PmTryList(container, layerOff, -1, 2, player, px, py, &cand))
        {
            if (logged < 8) { PmLogCandidate(&cand, logged); logged++; }
            if (!found || PmBetter(&cand, &best)) { best = cand; found = 1; }

        }

        for (listOff = 8; listOff < 0x200; listOff += 8)
        {
            unsigned long long v = 0;
            if (!ReadField(container + (unsigned long long)listOff, &v, 8)) continue;
            if (!PmObjectMt(v, NULL)) continue;
            if (PmTryList(v, layerOff, listOff, 0, player, px, py, &cand))
            {
                if (logged < 8) { PmLogCandidate(&cand, logged); logged++; }
                if (!found || PmBetter(&cand, &best)) { best = cand; found = 1; }

            }
            if (PmTryArray(v, layerOff, listOff, 1, player, px, py, &cand))
            {
                if (logged < 8) { PmLogCandidate(&cand, logged); logged++; }
                if (!found || PmBetter(&cand, &best)) { best = cand; found = 1; }

            }
        }
    }

    if (!found)
    {
        if (budgetHit)
        {
            // Keep the progress: the next attempt continues at this offset.
            g_pmScanOff = layerOff;
            LogFmt("projfind resume at layeroff=0x%x (containers=%llu so far)\n",
                   (unsigned)layerOff, containers);
            return 0;
        }
        g_pmScanPasses++;
        g_pmScanOff = 8;
        LogFmt("projfind full pass %d found nothing: world=0x%llx containers=%llu "
               "player=0x%llx\n", g_pmScanPasses, world, containers, player);
        if (!g_pmWorldDumped)
        {
            // One dump of the World's own fields, so a failed discovery on a new
            // build still says what is in there instead of only that it failed.
            g_pmWorldDumped = 1;
            PmDumpObject("world", world, 0x400);
        }
        return 0;
    }

    g_pmLayerFound = best.layerOff;
    g_pmListFound = best.listOff;
    g_pmModeFound = best.mode;
    g_pmPinned = 0;             // these offsets are now measured, not assumed
    g_pmState = 2;
    g_pmCount = best.count;
    LogFmt("projfind FOUND layeroff=0x%x listoff=%d mode=%d count=%d playeridx=%d "
           "playerpos=%d arr=0x%llx list=0x%llx\n",
           (unsigned)best.layerOff, best.listOff, best.mode, best.count,
           best.playerIndex, best.playerPosOk, best.arr, best.list);
    return 1;
}

// Re-read the live child list.  The World and the layer can both be replaced
// between frames (a zone change), so nothing here is cached across one.
static int PmResolve(int layerOff, int listOff, int mode,
                     unsigned long long* arrOut, int* countOut)
{
    unsigned long long world = g_worldPtr ? g_worldPtr : g_pmWorldAddr;
    unsigned long long container = 0;
    unsigned long long list = 0;
    unsigned long long arr = 0;
    unsigned int size = 0;

    if (world == 0 || layerOff < 0) return 0;
    if (mode == 2)
    {
        if (!ReadFast(world + (unsigned long long)layerOff, &list, 8)) return 0;
        if (!PmObjectMtFast(list, NULL)) return 0;
        if (!ReadFast(list + 8, &arr, 8)) return 0;
        if (!ReadU32(list + 16, &size)) return 0;
    }
    else
    {
        if (!ReadFast(world + (unsigned long long)layerOff, &container, 8)) return 0;
        if (!PmObjectMtFast(container, NULL)) return 0;
        if (mode == 1)
        {
            if (!ReadFast(container + (unsigned long long)listOff, &arr, 8)) return 0;
            if (!ReadU32(arr + 8, &size)) return 0;
        }
        else
        {
            if (!ReadFast(container + (unsigned long long)listOff, &list, 8)) return 0;
            if (!PmObjectMtFast(list, NULL)) return 0;
            if (!ReadFast(list + 8, &arr, 8)) return 0;
            if (!ReadU32(list + 16, &size)) return 0;
        }
    }
    if (!PmObjectMtFast(arr, NULL)) return 0;
    if (size > 8192u) return 0;
    *arrOut = arr;
    *countOut = (int)size;
    // The layer's identity for the zone generation: the objects, not their array.
    g_pmResolvedContainer = container;
    g_pmResolvedList = list;
    return 1;
}

static int PmLocate(unsigned long long* arrOut, int* countOut)
{
    return PmResolve(g_pmLayerFound, g_pmListFound, g_pmModeFound, arrOut, countOut);
}

// The pinned layer is trusted only after its own witness: the local player must
// still be an element of that list (the same identity witness discovery uses).
// A pin that stops verifying falls back to the scan, so a build with a moved
// field cannot publish garbage -- it just pays for the scan.
static int PmVerifyPinned(void)
{
    unsigned long long world = g_worldPtr ? g_worldPtr : g_pmWorldAddr;
    unsigned long long arr = 0;
    unsigned long long player = 0;
    unsigned long long node = 0;
    int count = 0;
    int n;
    int i;
    int idx = -1;

    if (world == 0) return 0;
    if (!PmResolve(g_pmLayerFound, g_pmListFound, g_pmModeFound, &arr, &count)) return 0;
    // The witness scan reads at most PM_MAX_NODES array slots; against the layer
    // PmResolve just re-verified, every slot is earned, so it uses the SEH read. A
    // checked read here was up to 3072 VirtualQuery calls per verification attempt.
    if (!ReadFast(world + g_playerOff, &player, 8)) return 0;
    if (player == 0 || !PmObjectMtFast(player, NULL)) return 0;

    n = count;
    if (n > PM_MAX_NODES) n = PM_MAX_NODES;
    for (i = 0; i < n; i++)
    {
        if (!ReadFast(arr + 16 + (unsigned long long)i * 8, &node, 8)) break;
        if (node == player)
        {
            idx = i;
            break;
        }
    }
    if (idx < 0) return 0;

    g_pmState = 2;
    g_pmCount = 0;
    g_pmDiscoverLogged = 1;     // the `projfind start` dump is for a scan
    if (!g_pmPinLogged)
    {
        g_pmPinLogged = 1;
        LogFmt("projmem pinned layer verified layeroff=0x%x listoff=%d mode=%d "
               "count=%d playeridx=%d (no scan)\n",
               (unsigned)g_pmLayerFound, g_pmListFound, g_pmModeFound, count, idx);
    }
    return 1;
}

// The last few spawn records, with their age, for the learning pass.
static int PmRecentSpawns(unsigned long long nowQpc, ProjRec* out, int max)
{
    long long head;
    int got = 0;
    int i;
    if (!g_proj) return 0;
    head = g_proj->head;
    for (i = 0; i < max && i < 32; i++)
    {
        long long slot = head - 1 - i;
        ProjRec rec;
        if (slot < 0) break;
        memcpy(&rec, &g_proj->rec[(unsigned long long)slot % PROJ_RECORDS], sizeof rec);
        if (rec.qpc == 0) break;
        if (nowQpc > rec.qpc && (double)(nowQpc - rec.qpc) / g_qpf > 1.2) break;
        out[got++] = rec;
    }
    return got;
}

static void PmVoteMt(unsigned long long nowQpc, unsigned long long mt,
                     unsigned long long node, const ProjRec* spawn, float x, float y,
                     float age, float dist, float nodeAge)
{
    int i;
    if (mt == 0) return;
    for (i = 0; i < g_pmVoteUsed; i++)
    {
        if (g_pmVote[i].mt == mt)
        {
            g_pmVote[i].votes++;
            break;
        }
    }
    if (i == g_pmVoteUsed && g_pmVoteUsed < (int)(sizeof g_pmVote / sizeof g_pmVote[0]))
    {
        g_pmVote[g_pmVoteUsed].mt = mt;
        g_pmVote[g_pmVoteUsed].votes = 1;
        g_pmVote[g_pmVoteUsed].moved = 0;
        g_pmVote[g_pmVoteUsed].firstVoteQpc = nowQpc;
        g_pmVoteUsed++;
    }
    g_pmVotes++;
    if (g_pmVotes <= 16)
    {
        LogFmt("projvote mt=0x%llx node=0x%llx pos=(%.2f,%.2f) spawn=(%.2f,%.2f) "
               "start=%d age=%.3f dist=%.2f delay=%.3f vote=%lld\n",
               mt, node, (double)x, (double)y, (double)spawn->x, (double)spawn->y,
               spawn->startId, (double)age, (double)dist, (double)nodeAge, g_pmVotes);
    }
    if (g_pmDump && g_pmDumps < 4 && g_pmVotes <= 4)
    {
        g_pmDumps++;
        PmDumpObject("bullet", node, 0x180);
    }
}

// Which vote table this MethodTable belongs to, or -1.  While learning, the walk
// reads the position of every node of a voted table (not only the new ones) so a
// table can be credited with movement.
static int PmVoteIndexForMt(unsigned long long mt)
{
    int i;
    for (i = 0; i < g_pmVoteUsed; i++)
    {
        if (g_pmVote[i].mt == mt) return i;
    }
    return -1;
}

// If one MethodTable is the projectile filter, learn it.  Two signals, in order:
//   * MOVEMENT -- a table whose nodes are seen to move is a live object class,
//     which is what a projectile is.  It needs corroborating votes, and since run 7
//     it needs THREE: one vote on a class with fifty nodes that also moved decided
//     the filter for a whole run, and the class was not the projectiles (the survey
//     shows it moving with no spawns in the first 28 s).  A single coincidence
//     between a moving node and a spawn position is not evidence.
//   * VOTES -- the old rule, kept as the fallback for the case where nothing ever
//     moves within the observation window (then the log says so, and the filter
//     may be a static class: runs 3 and B learned exactly that).
//
// The fallback also waits for its own observation window (PM_VOTE_WATCH_SEC after
// the table's first vote).  Without it the run-6 burst was decided in the walk the
// votes were cast in, where `moved=0` only means "these nodes have not been read
// twice yet": the class learned there did move on the next walk.  Waiting lets the
// movement rule take the decision whenever the class is alive, and makes a
// fallback `moved=0` a measurement instead of ignorance.
#define PM_VOTE_WATCH_SEC 0.75
#define PM_MOVE_MIN_VOTES 3

static double PmWatchedSec(int idx, unsigned long long nowQpc)
{
    if (idx < 0 || idx >= g_pmVoteUsed) return 0.0;
    if (nowQpc <= g_pmVote[idx].firstVoteQpc) return 0.0;
    return (double)(nowQpc - g_pmVote[idx].firstVoteQpc) / g_qpf;
}

static void PmConsiderMt(unsigned long long nowQpc)
{
    int i;
    int bestIdx = -1;
    int bestMoved = 0;
    int total = 0;
    double watched = 0.0;
    char tables[256];
    char one[48];

    for (i = 0; i < g_pmVoteUsed; i++) total += g_pmVote[i].votes;

    for (i = 0; i < g_pmVoteUsed; i++)
    {
        if (g_pmVote[i].votes < PM_MOVE_MIN_VOTES || g_pmVote[i].moved < 3) continue;
        if (g_pmVote[i].moved > bestMoved)
        {
            bestMoved = g_pmVote[i].moved;
            bestIdx = i;
        }
    }
    if (bestIdx < 0)
    {
        // Nothing has moved yet: keep watching, then fall back to the vote
        // majority so a run on a quiet zone still arms eventually.
        if (g_pmLearningFrames < 600) return;
        if (total < 6) return;
        for (i = 0; i < g_pmVoteUsed; i++)
        {
            if (bestIdx < 0 || g_pmVote[i].votes > g_pmVote[bestIdx].votes) bestIdx = i;
        }
        if (bestIdx < 0 || g_pmVote[bestIdx].votes * 4 < total * 3) return;
        if (PmWatchedSec(bestIdx, nowQpc) < PM_VOTE_WATCH_SEC) return;
    }

    watched = PmWatchedSec(bestIdx, nowQpc);

    tables[0] = 0;
    for (i = 0; i < g_pmVoteUsed; i++)
    {
        _snprintf_s(one, sizeof one, _TRUNCATE, "%s0x%llx:%d/%d",
                    i ? " " : "", g_pmVote[i].mt, g_pmVote[i].votes, g_pmVote[i].moved);
        strcat_s(tables, sizeof tables, one);
    }

    g_pmMt = g_pmVote[bestIdx].mt;
    if (g_pm)
    {
        g_pm->mt = (int)(g_pmMt & 0xFFFFFFFFull);
    }
    LogFmt("projfind mt=0x%llx LEARNED from %d/%d votes moved=%d after %lld frames "
           "watched=%.2fs (of %d tables: %s)\n",
           g_pmMt, g_pmVote[bestIdx].votes, total, g_pmVote[bestIdx].moved,
           g_pmLearningFrames, watched, g_pmVoteUsed, tables);
}

static void PmPublish(float playerX, float playerY, int playerOk)
{
    int i;
    g_pmPlayerX = playerX;
    g_pmPlayerY = playerY;
    g_pmPlayerOk = playerOk;
    if (!g_pm) return;
    InterlockedIncrement64(&g_pm->seq);
    g_pm->count = g_pmCount;
    g_pm->state = (int)g_pmState;
    g_pm->mt = (int)(g_pmMt & 0xFFFFFFFFull);
    g_pm->nodes = g_pmNodeCount;
    g_pm->layeroff = g_pmLayerFound;
    g_pm->listoff = g_pmListFound;
    g_pm->listmode = g_pmModeFound;
    g_pm->costUs = g_pmCostUs;
    g_pm->maxCostUs = g_pmCostMax;
    g_pm->spawnsSeen = g_pmSpawnsSeen;
    g_pm->votes = g_pmVotes;
    g_pm->frames = g_pmFrames;
    g_pm->zone = g_pmZone;
    g_pm->playerX = playerX;
    g_pm->playerY = playerY;
    g_pm->playerOK = playerOk;
    g_pm->hitsOff = g_pmHitsOff;
    g_pm->ownOff = g_pmOwnOff;
    g_pm->damageOff = g_pmDmgOff;
    g_pm->radiusOff = g_pmRadiusOff;
    for (i = 0; i < g_pmCount; i++) g_pm->rec[i] = g_pmRecs[i];
    InterlockedIncrement64(&g_pm->seq);
}

// The local player's live position, straight from the same object graph.
// Best effort: the walk still publishes if this read fails.
static int PmReadPlayerPos(float* px, float* py)
{
    unsigned long long world = g_worldPtr ? g_worldPtr : g_pmWorldAddr;
    unsigned long long player = 0;
    if (world == 0) return 0;
    if (!ReadFast(world + g_playerOff, &player, 8)) return 0;
    if (player == 0) return 0;
    return PmReadPos(player, px, py);
}

// ---------------------------------------------------------------------------
//  Projectile field read: collision disc, rolled damage, ownership.
//
//  WHY THIS EXISTS.  The decision path needs three facts the wire cannot carry per
//  projectile: the COLLISION DISC, the rolled DAMAGE, and whether the shot can hit
//  the local player at all.  All three are plain fields on the live object:
//
//      UpdateRadius        Radius = (float)Desc.Size * 0.2 * Affix * QualitySize
//      ProcessProjectileData   Damage = the 0x56 spawn's `damage`
//      ProcessProjectileData   HitsPlayer / PlayerOwned from the owner entity,
//                              LocalSeedDerived from the client's own prediction
//
//  WHAT THE 2026-12-10 RUNS PROVED (and why the previous anchor could not work).
//  The first version of this block assumed the 5.8.2 declaration order verbatim:
//  four CONSECUTIVE ownership booleans, `Desc` 8 bytes before them, `Damage` 40
//  bytes before them, and `Desc.Size` inside the descriptor.  Two live runs
//  (`projdesc1`, `projfilter`) never adopted it -- no `projdesc adopted` line in
//  either, on thousands of published bullets -- so the host fell back to
//  `--bullet-radius`, never fired the Escape gate, and dodged the player's own
//  shots.  The full-object dumps those runs left behind (`objdump bullet-*`, 0x5c0
//  bytes) say why: the NativeAOT layout groups and reorders the class's booleans
//  into a hole near the end of the object.  The four are NOT consecutive, and
//  neither the descriptor pointer nor `Damage` sits at a fixed delta from them.
//  Measured from six distinct enemy bullets, plus two independent dumps of a
//  recycled node holding the local player's own shot:
//
//      +0x328  float  Projectile.Radius            0.180 / 0.220 / 0.250 for the
//                                                  size 0.9 / 1.1 / 1.25 types
//      +0x510  int    Projectile.Damage            equals the young spawn's `dmg`
//      +0x55c  bool   Projectile.LocalSeedDerived  1 for the local player's shot
//      +0x55e  bool   Projectile.HitsPlayer        1 for every enemy shot
//      +0x55f  bool   Projectile.lockRotation
//      +0x560  bool   Projectile.CriticalHit       varies per shot
//      +0x561  bool   Projectile.PlayerOwned       1 for the local player's shot
//      +0x562  bool   Projectile.IsAbility
//
//  So each field is DISCOVERED on its own evidence, and each is re-validated on
//  every read:
//
//    Radius   `Radius == 0.2 * size`, and `size` must be a float the SAME object
//             repeats -- `SetSize` writes Size.X, Size.Y and ObjSize.  A candidate
//             is adopted only after two bullets with DIFFERENT sizes agree on the
//             offset, so a constant that happens to be a fifth of one type's size
//             (the node also carries 0.1 next to a repeated 0.5) never wins.
//    Damage   an `int` equal to a young 0x56 spawn's `dmg`, at the same offset for
//             two bullets with DIFFERENT damages.  The wire validates the value, as
//             before; it is now read where it lives instead of at a delta from a
//             boolean run that does not exist.
//    Owner    a byte pair (h, h+d) with `b[h] ^ b[h+d] == 1` for EVERY bullet,
//             `b[h] == 1` for every bullet a young wire announcement explains, and
//             `(b[h], b[h+d]) == (0, 1)` for a NEW bullet NO announcement explains
//             -- the local player's own, client-predicted shot.  The server never
//             broadcasts those (both runs show exactly that: the unannounced node
//             carries the player's high damage and no spawn line at all).  The
//             negative vote only counts while the spawn ring is NOT saturated, so a
//             dropped announcement cannot be mistaken for an own shot.
//
//  The ownership pair is re-checked on EVERY read: a wrong pin reads (0,0) or (1,1),
//  publishes no owner bit, and the host keeps its conservative `HitsPlayer = true`.
//  Every offset can be pinned (`projhits`, `projown`, `projdmg`, `projradius`) once a
//  run has reported it, so a later run reads it in its first armed frame.
// ---------------------------------------------------------------------------

// Node-relative offsets are all discovered; 0 means "not known yet".
#define PM_FIELD_SCANS_MAX  20000      /* NEW bullets usable for damage/ownership votes */
#define PM_RADIUS_SCANS_MAX 20000      /* DISTINCT bullets the radius search may read */
#define PM_RADIUS_SEEN      2048       /* node hash: a bullet votes once, not once a walk */
#define PM_FIELD_BUL_LIMIT  4          /* bullets READ per walk while searching */
#define PM_SPAWN_RING       32         /* young announcements read per walk (saturation) */
#define PM_FIELD_MAX        0x1000     /* bound for every offset and vote table */
#define PM_OWN_DELTA        3          /* PlayerOwned - HitsPlayer on this build */
#define PM_OWN_DELTA_MAX    4
#define PM_RADIUS_MIN       0.01f
#define PM_RADIUS_MAX       5.0f
#define PM_RADIUS_TOL       1e-4f      /* relative slack on `Radius == k * size` */
#define PM_SIZE_MIN         0.02f
#define PM_SIZE_MAX         64.0f
#define PM_SIZE_MAX_CAND    16         /* float values one node may offer as `size` */
#define PM_DAMAGE_MAX       65535

static float g_pmRadiusK = PM_DEFAULT_RADIUS_K;  // Size -> Radius factor (config)
static long long g_pmFieldScans = 0;             // NEW bullets billed to a vote
static int  g_pmFieldBul = 0;                    // bullets read this walk
static int  g_pmVoteRadius[PM_FIELD_MAX];        // votes per Radius offset
static int  g_pmVoteDmg[PM_FIELD_MAX];           // votes per Damage offset
static int  g_pmVoteHits[PM_FIELD_MAX];          // announced-bullet votes per HitsPlayer
static int  g_pmVoteOwn[PM_FIELD_MAX];           // own-shot votes per HitsPlayer
static int  g_pmOwnDelta[PM_FIELD_MAX];          // the delta the own-shot vote pinned
static float g_pmRadiusSize[PM_FIELD_MAX];       // last `size` a Radius offset matched
static int  g_pmDmgValue[PM_FIELD_MAX];          // last damage a Damage offset matched
// The nodes the radius search has already read, open-addressed.  ONE BULLET IS EVIDENCE
// FOR ONE SIZE ONLY, so re-reading it cannot advance the vote -- and the walk's first four
// bullets are the same four nodes on every walk until they die.  Without this, the whole
// budget was spent re-reading them: 600 reads at 4 per walk is ~150 walks (~2.6 s live),
// which is what starved the search in the runs of 2026-12-10 13:33, 16:19 and 20:06.
static unsigned long long g_pmRadiusSeen[PM_RADIUS_SEEN];
static unsigned char g_pmNodeBuf[PM_NODE_MAX_BYTES];
static int  g_pmNodeBytes = 0;                   // the learned class's base size, capped

// The learned class's object size, from its MethodTable (`u32 flags, u32 baseSize`).
static int PmNodeBytes(void)
{
    unsigned int bs = 0;
    if (g_pmNodeBytes > 0) return g_pmNodeBytes;
    if (!g_pmMt) return 0;
    if (!ReadU32((unsigned long long)g_pmMt + 4, &bs)) return 0;
    if (bs < 0x100u) return 0;
    if (bs > PM_NODE_MAX_BYTES) bs = PM_NODE_MAX_BYTES;
    g_pmNodeBytes = (int)bs;
    return g_pmNodeBytes;
}

static int PmI32At(const unsigned char* buf, int off)
{
    int v = 0;
    memcpy(&v, buf + off, 4);
    return v;
}

static float PmF32At(const unsigned char* buf, int off)
{
    float v = 0.0f;
    memcpy(&v, buf + off, 4);
    return v;
}

// How many 4-aligned copies of `f` the object holds, ignoring one offset.  A return
// of 1 means the value appears twice, which is `SetSize`'s signature.
static int PmFloatCopies(const unsigned char* node, int nodeBytes, float f, int skip)
{
    int i;
    int n = 0;
    for (i = 8; i + 4 <= nodeBytes; i += 4)
    {
        if (i == skip) continue;
        if (PmF32At(node, i) == f) n++;
    }
    return n;
}

// The two-byte ownership pair: which byte is `HitsPlayer`.  `announced` says a young
// wire spawn explains this node (an enemy shot: HitsPlayer == 1); otherwise it is a
// candidate local shot (HitsPlayer == 0, PlayerOwned == 1), which also pins the delta.
static void PmVoteOwner(const unsigned char* node, int nodeBytes, int announced, int saturated)
{
    int h;
    int d;
    int bestOff = 0;
    int bestScore = 0;

    for (h = 8; h + PM_OWN_DELTA_MAX < nodeBytes; h++)
    {
        unsigned char b0 = node[h];
        if (b0 > 1) continue;
        if (announced)
        {
            // The delta is pinned by the own-shot class; until then an announced bullet
            // says only "this byte is 1", which is not enough to identify a pair.  Once
            // pinned, the announced class must read (1,0) at that exact pair.
            d = g_pmOwnDelta[h];
            if (d == 0) continue;
            if (b0 != 1) continue;
            if (node[h + d] != 0) continue;
            g_pmVoteHits[h]++;
        }
        else if (!saturated)
        {
            if (b0 != 0) continue;
            for (d = 1; d <= PM_OWN_DELTA_MAX; d++)
            {
                if (node[h + d] != 1) continue;  // PlayerOwned is the complement
                g_pmVoteOwn[h]++;
                g_pmOwnDelta[h] = d;
                break;
            }
        }
    }
    for (h = 8; h + PM_OWN_DELTA_MAX < nodeBytes; h++)
    {
        int score;
        if (g_pmVoteHits[h] < 2 || g_pmVoteOwn[h] < 1 || g_pmOwnDelta[h] == 0) continue;
        score = g_pmVoteHits[h] + g_pmVoteOwn[h];
        if (score > bestScore)
        {
            bestScore = score;
            bestOff = h;
        }
    }
    if (bestOff == 0 || g_pmHitsOff != 0) return;
    g_pmHitsOff = bestOff;
    g_pmOwnOff = bestOff + g_pmOwnDelta[bestOff];
    LogFmt("projfield owner hits=+0x%x owned=+0x%x (%d announced, %d own)\n",
           g_pmHitsOff, g_pmOwnOff, g_pmVoteHits[bestOff], g_pmVoteOwn[bestOff]);
}

// One bullet's contribution to the Radius search.  Adopted after two DIFFERENT
// sizes agree, which is what rejects a constant that is a fifth of one type's size.
//
// `sizes` is capped, but the cap is a bound on the WORK, not on the evidence: the live
// node repeats its size in three places (SetSize writes Size.X, Size.Y, ObjSize) and the
// first copy is reached long before eleven other duplicated floats are.
static int PmRadiusMatches(float value, float want)
{
    float diff = value - want;
    if (diff < 0.0f) diff = -diff;
    // 1e-4 relative is ~800 ULP: far tighter than the 0.18/0.22/0.25 spacing of the discs
    // this has to tell apart, and far wider than one rounding difference in the low bits.
    return diff <= PM_RADIUS_TOL * (want > 1.0f ? want : 1.0f);
}

static int PmRadiusSizeIndex(const float* sizes, int nSizes, float v)
{
    int j;
    for (j = 0; j < nSizes; j++) if (sizes[j] == v) return j;
    return -1;
}

static void PmVoteRadius(const unsigned char* node, int nodeBytes)
{
    float sizes[PM_SIZE_MAX_CAND];
    int nSizes = 0;
    int i;
    int k;
    int r;
    int bestOff = 0;
    int bestVotes = 0;

    for (i = 8; i + 4 <= nodeBytes && nSizes < PM_SIZE_MAX_CAND; i += 4)
    {
        float v = PmF32At(node, i);
        if (!(v >= PM_SIZE_MIN && v <= PM_SIZE_MAX)) continue;
        if (PmRadiusSizeIndex(sizes, nSizes, v) >= 0) continue;
        if (PmFloatCopies(node, nodeBytes, v, i) < 1) continue;  // needs a second copy
        sizes[nSizes++] = v;
    }
    for (k = 0; k < nSizes; k++)
    {
        float want = g_pmRadiusK * sizes[k];
        if (!(want >= PM_RADIUS_MIN && want <= PM_RADIUS_MAX)) continue;
        for (r = 8; r + 4 <= nodeBytes; r += 4)
        {
            if (!PmRadiusMatches(PmF32At(node, r), want)) continue;
            if (g_pmVoteRadius[r] == 0)
            {
                g_pmVoteRadius[r] = 1;
                g_pmRadiusSize[r] = sizes[k];
            }
            else if (g_pmRadiusSize[r] != sizes[k])
            {
                g_pmVoteRadius[r]++;
                g_pmRadiusSize[r] = sizes[k];
            }
        }
    }
    for (r = 8; r + 4 <= nodeBytes; r += 4)
    {
        if (g_pmVoteRadius[r] > bestVotes)
        {
            bestVotes = g_pmVoteRadius[r];
            bestOff = r;
        }
    }
    if (bestOff == 0 || bestVotes < 2 || g_pmRadiusOff != 0) return;
    g_pmRadiusOff = bestOff;
    LogFmt("projfield radius=+0x%x (%.3f = %.1f * size %.3f, %d sizes)\n",
           bestOff, (double)(g_pmRadiusK * g_pmRadiusSize[bestOff]), (double)g_pmRadiusK,
           (double)g_pmRadiusSize[bestOff], bestVotes);
}

// Why the radius search has not adopted anything: the size evidence it saw, and the best
// offset the vote holds.  A run that never adopts a disc used to leave NO trace at all
// (silence is exactly what made the 2026-12-10 20:06 run read as "it always falls back"),
// so the search says what it was missing -- one size only, no repeated size at all, or a
// candidate that never got a second size.
static void PmRadiusReport(const char* why)
{
    int r;
    int best[3];
    int bestVotes[3];
    int n = 0;
    int i;

    for (i = 0; i < 3; i++) { best[i] = 0; bestVotes[i] = 0; }
    for (r = 8; r + 4 <= PM_FIELD_MAX; r += 4)
    {
        int v = g_pmVoteRadius[r];
        int k;
        if (v <= 0) continue;
        for (k = 0; k < 3; k++)
        {
            if (v > bestVotes[k])
            {
                int m;
                for (m = 2; m > k; m--) { best[m] = best[m - 1]; bestVotes[m] = bestVotes[m - 1]; }
                best[k] = r;
                bestVotes[k] = v;
                if (n < k + 1) n = k + 1;
                break;
            }
        }
    }
    LogFmt("projdisc %s after %lld distinct bullets, best candidate has %d size%s\n",
           why, g_pmRadiusScans, bestVotes[0], bestVotes[0] == 1 ? "" : "s");
    if (n == 0)
    {
        Log("projdisc  no candidate at all: `value == 0.2 * size` never matched, so either the\n"
            "projdisc  object repeats no float of its own or `projradiusk` is wrong for this build\n");
        return;
    }
    for (i = 0; i < n; i++)
    {
        LogFmt("projdisc  candidate +0x%x: %d size%s, last %.4f (= 0.2 * %.4f)\n",
               best[i], bestVotes[i], bestVotes[i] == 1 ? "" : "s",
               (double)(g_pmRadiusK * g_pmRadiusSize[best[i]]), (double)g_pmRadiusSize[best[i]]);
    }
    Log("projdisc  the disc needs two DIFFERENT sizes on the same offset before it is adopted\n");
}

// The open-addressed seen set.  A pointer is never 0 here (checked by the walk), so 0 is
// "empty".  A probe run of 8 that finds no empty slot is treated as unseen: it costs one
// redundant read, and it can only happen if the table is saturated.
static int PmRadiusSeen(unsigned long long node)
{
    unsigned int h = (unsigned int)((node >> 4) * 2654435761u) & (PM_RADIUS_SEEN - 1);
    int i;
    for (i = 0; i < 8; i++)
    {
        unsigned long long v = g_pmRadiusSeen[(h + (unsigned int)i) & (PM_RADIUS_SEEN - 1)];
        if (v == node) return 1;
        if (v == 0) return 0;
    }
    return 0;
}

static void PmRadiusSeenAdd(unsigned long long node)
{
    unsigned int h = (unsigned int)((node >> 4) * 2654435761u) & (PM_RADIUS_SEEN - 1);
    int i;
    for (i = 0; i < 8; i++)
    {
        unsigned long long* slot = &g_pmRadiusSeen[(h + (unsigned int)i) & (PM_RADIUS_SEEN - 1)];
        if (*slot == node) return;
        if (*slot == 0) { *slot = node; return; }
    }
    g_pmRadiusSeen[h] = node;   // saturated: replace the first slot
}

// The strongest vote in the table: the number of distinct sizes that have agreed on one
// offset (what the adoption rule needs to reach 2).  Published on the periodic line so a
// run's `disc=1/9600` says "one size only" without reading the accumulation out of the log.
static int PmRadiusBestVotes(void)
{
    int r;
    int best = 0;
    for (r = 8; r + 4 <= PM_FIELD_MAX; r += 4)
    {
        if (g_pmVoteRadius[r] > best) best = g_pmVoteRadius[r];
    }
    return best;
}

// One announced bullet's contribution to the Damage search.
static void PmVoteDamage(const unsigned char* node, int nodeBytes, int wireDamage)
{
    int o;
    int bestOff = 0;
    int bestVotes = 0;

    if (wireDamage <= 0 || wireDamage > PM_DAMAGE_MAX) return;
    for (o = 8; o + 4 <= nodeBytes; o += 4)
    {
        int v = PmI32At(node, o);
        if (v != wireDamage) continue;
        if (g_pmVoteDmg[o] == 0)
        {
            g_pmVoteDmg[o] = 1;
            g_pmDmgValue[o] = v;
        }
        else if (g_pmDmgValue[o] != v)
        {
            g_pmVoteDmg[o]++;
            g_pmDmgValue[o] = v;
        }
    }
    for (o = 8; o + 4 <= nodeBytes; o += 4)
    {
        if (g_pmVoteDmg[o] > bestVotes)
        {
            bestVotes = g_pmVoteDmg[o];
            bestOff = o;
        }
    }
    if (bestOff == 0 || bestVotes < 2 || g_pmDmgOff != 0) return;
    g_pmDmgOff = bestOff;
    LogFmt("projfield damage=+0x%x (wire damage %d, %d distinct)\n",
           bestOff, wireDamage, bestVotes);
}

// The youngest announcement that explains this node, or -1.  Same age/distance gate
// the method-table vote uses, so "announced" means the same thing everywhere.
static int PmSpawnForNode(float x, float y, const ProjRec* spawns, int spawnCount,
                          unsigned long long nowQpc, float* distOut, int* damageOut)
{
    int i;
    int best = -1;
    float bestDist = 1.0e9f;
    for (i = 0; i < spawnCount; i++)
    {
        double age = (double)(nowQpc - spawns[i].qpc) / g_qpf;
        float dx;
        float dy;
        float d;
        if (age < 0.0 || age >= 0.35) continue;
        dx = x - spawns[i].x;
        dy = y - spawns[i].y;
        d = (float)sqrt((double)(dx * dx + dy * dy));
        if (d > 1.5f + 8.0f * (float)age) continue;
        if (d < bestDist)
        {
            bestDist = d;
            best = i;
        }
    }
    if (best >= 0)
    {
        if (distOut) *distOut = bestDist;
        if (damageOut) *damageOut = spawns[best].damage;
    }
    return best;
}

// One bullet's descriptor-half fill.  Discovers what is still unknown, then reads
// what is known with a validity check on every field.
static int PmFieldFill(unsigned long long node, float x, float y,
                       const ProjRec* spawns, int spawnCount, unsigned long long nowQpc,
                       int isNew, PmRec* rec)
{
    int nodeBytes;
    int open;
    int announced;
    int saturated;
    int spawnIndex;
    int wantRadius = 0;
    int wantField = 0;
    int wireDamage = 0;
    float spawnDist = 0.0f;

    nodeBytes = PmNodeBytes();
    if (nodeBytes <= 0) return 0;

    open = (g_pmRadiusOff == 0 || g_pmDmgOff == 0 || g_pmHitsOff == 0);

    // Discovery reads the WHOLE object, so it is budgeted per walk.  Only a NEW bullet
    // can carry the damage/ownership evidence (it is the one a young announcement
    // explains), and the radius search only needs a bullet it has NOT read yet (one
    // bullet is evidence for one size).  Both gates are therefore per distinct bullet:
    // re-reading the same node used to burn the radius budget without adding a vote.
    if (open && g_pmFieldBul < PM_FIELD_BUL_LIMIT)
    {
        wantRadius = (g_pmRadiusOff == 0 && g_pmRadiusScans < PM_RADIUS_SCANS_MAX)
                     ? !PmRadiusSeen(node) : 0;
        wantField = (isNew && g_pmFieldScans < PM_FIELD_SCANS_MAX)
                    && (g_pmDmgOff == 0 || g_pmHitsOff == 0);
    }
    if (wantRadius || wantField)
    {
        int billed = 0;
        // "Saturated" means the spawn ring may have hidden a young announcement: only
        // when the OLDEST record it returned is still inside the age window can an
        // unannounced node be explained by a spawn the ring could not show.  A ring whose
        // last record is older than 0.35 s is complete for that window.
        saturated = 0;
        if (spawnCount >= PM_SPAWN_RING && spawns != NULL)
        {
            double oldest = (double)(nowQpc - spawns[spawnCount - 1].qpc) / g_qpf;
            saturated = (oldest < 0.35);
        }
        spawnIndex = PmSpawnForNode(x, y, spawns, spawnCount, nowQpc, &spawnDist, &wireDamage);
        announced = (spawnIndex >= 0);

        g_pmFieldBul++;
        if (ReadFast(node, g_pmNodeBuf, (unsigned int)nodeBytes))
        {
            // The radius search is the only expensive one (`O(size copies)` per bullet),
            // so it keeps its own budget.  Damage/ownership only cost a full-node read on
            // a NEW bullet, and they may have to WAIT for the right evidence (a different
            // damage, one own shot), so they must not be starved by the radius pass.
            if (wantRadius)
            {
                g_pmRadiusScans++;
                PmRadiusSeenAdd(node);
                PmVoteRadius(g_pmNodeBuf, nodeBytes);
                // The budget is the last thing that can stop the search, so a run that
                // spends it without adopting a disc must say so instead of going quiet.
                if (g_pmRadiusOff == 0 && g_pmRadiusScans >= PM_RADIUS_SCANS_MAX)
                {
                    PmRadiusReport("budget spent ");
                }
            }
            if (isNew && announced && g_pmDmgOff == 0)
            {
                PmVoteDamage(g_pmNodeBuf, nodeBytes, wireDamage);
                billed = 1;
            }
            if (isNew && g_pmHitsOff == 0)
            {
                PmVoteOwner(g_pmNodeBuf, nodeBytes, announced, saturated);
                billed = 1;
            }
            if (billed) g_pmFieldScans++;
        }
    }

    if (g_pmRadiusOff != 0)
    {
        float r = 0.0f;
        if (ReadFast(node + g_pmRadiusOff, &r, 4) && r >= PM_RADIUS_MIN && r <= PM_RADIUS_MAX)
        {
            rec->radius = r;
            rec->size = r / g_pmRadiusK;
        }
    }
    if (g_pmDmgOff != 0)
    {
        int v = 0;
        if (ReadFast(node + g_pmDmgOff, &v, 4) && v > 0 && v <= PM_DAMAGE_MAX) rec->damage = v;
    }
    if (g_pmHitsOff != 0 && g_pmOwnOff != 0)
    {
        unsigned char hb = 0;
        unsigned char pb = 0;
        // The client's own invariant, checked on EVERY read: exactly one of the pair.
        // A wrong pin therefore never sets bit 5 and can never withhold a threat.
        if (ReadFast(node + g_pmHitsOff, &hb, 1) && ReadFast(node + g_pmOwnOff, &pb, 1)
            && hb <= 1 && pb <= 1 && ((hb ^ pb) == 1))
        {
            rec->owner |= 32u;
            if (hb) rec->owner |= 1u;   // HitsPlayer
            if (pb) rec->owner |= 2u;   // PlayerOwned
        }
    }
    if (rec->radius > 0.0f || rec->damage > 0) rec->owner |= 16u;  // field read valid
    (void)spawnDist;
    return 1;
}

// The learned class's object size, rounded up to a whole 32-byte log row, so a dump
// covers the WHOLE object (the live class BaseSize is 0x5c0, and the ownership bytes
// sit at the very end of it, past the old 0x180 cap).  Clamped to the dump buffer.
static int PmDumpNodeBytes(void)
{
    unsigned int bs = 0;
    if (g_pmMt && ReadU32(g_pmMt + 4, &bs) && bs >= 0x80u && bs <= 0x1000u)
    {
        return (int)((bs + 31u) & ~31u);
    }
    return 0x180;
}

// Whether a young announcement explains this node: the same age/distance gate the
// vote pass uses.  Evidence only -- it labels the dump, it does not adopt anything.
static int PmYoungSpawn(float x, float y, const ProjRec* spawns, int spawnCount,
                        unsigned long long nowQpc)
{
    int i;
    for (i = 0; i < spawnCount; i++)
    {
        double age = (double)(nowQpc - spawns[i].qpc) / g_qpf;
        float dx;
        float dy;
        float d;
        if (age < 0.0 || age >= 0.35) continue;
        dx = x - spawns[i].x;
        dy = y - spawns[i].y;
        d = (float)sqrt((double)(dx * dx + dy * dy));
        if (d <= 1.5f + 8.0f * (float)age) return 1;
    }
    return 0;
}

// A vote used to require "the node is new in THIS walk AND a young spawn record
// already exists".  A client that predicts its own projectiles creates the node
// before (or in the same tick as) the packet arrives, and then the node is no
// longer new when the record appears -- which is exactly what the 04:13 run shows:
// one burst of six static votes and then nothing for 220 s.  So new nodes are kept
// for a short window and voted when a matching young spawn shows up, either way
// round.  The position is re-read at vote time (the node may have moved since).
static void PmVotePending(unsigned long long nowQpc, const ProjRec* spawns, int spawnCount)
{
    int i;
    int s;
    long long votes = 0;

    if (spawnCount <= 0) return;
    if (g_pmSkipVotes > 0) return;
    __try
    {
        for (i = 0; i < PM_PEND; i++)
        {
            PmPending* pp = &g_pmPend[i];
            double nodeAge;
            float x;
            float y;

            if (pp->node == 0 || pp->voted) continue;
            nodeAge = (double)(nowQpc - pp->qpc) / g_qpf;
            if (nodeAge > 0.6) { pp->node = 0; g_pmPendExpired++; continue; }

            x = pp->x;
            y = pp->y;
            {
                // Prefer the node's position now: it may have moved since it was
                // first seen, and the tolerance is measured against the spawn.
                float nx = *(volatile float*)(pp->node + g_posXOff);
                float ny = *(volatile float*)(pp->node + g_posXOff + 4);
                if (PmPlausibleCoord(nx) && PmPlausibleCoord(ny)) { x = nx; y = ny; }
            }

            for (s = 0; s < spawnCount; s++)
            {
                double age = (double)(nowQpc - spawns[s].qpc) / g_qpf;
                float dx;
                float dy;
                float dist;
                float tol;
                if (age < 0.0 || age >= 0.35) continue;
                dx = x - spawns[s].x;
                dy = y - spawns[s].y;
                dist = (float)sqrt((double)(dx * dx + dy * dy));
                tol = 1.5f + 8.0f * (float)age;
                if (dist > tol) continue;
                PmVoteMt(nowQpc, pp->mt, pp->node, &spawns[s], x, y, (float)age, dist,
                         (float)nodeAge);
                pp->voted = 1;
                g_pmPendVoted++;
                votes++;
                break;
            }
        }
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        /* a node was freed between the push and the vote: the rest of the ring is
           checked on the next walk */
    }
    if (votes > 0) g_pmVotesHere += (int)votes;
}

// The survey's previous-snapshot index.  Each node is looked up by pointer in O(1);
// the index is built once per survey.
static unsigned int PmSurveySlot(unsigned long long p)
{
    unsigned long long h = (p >> 4) * 2654435761ull;
    return (unsigned int)(h ^ (h >> 13)) & (PM_SURVEY_SLOTS - 1);
}

static int PmSurveyLookup(unsigned long long p)
{
    unsigned int slot = PmSurveySlot(p);
    int i;
    for (i = 0; i < 8; i++)
    {
        unsigned int at = (slot + (unsigned int)i) & (PM_SURVEY_SLOTS - 1);
        int v = g_pmSurveyPrevIdx[at];
        if (v == 0) return -1;
        if (g_pmSurveyPrevPtr[v - 1] == p) return v - 1;
    }
    return -1;
}

// Once a second, while learning: which MethodTables in this layer actually move?
// The 04:13 run learned a class with `moved=0` after 1356 frames and then published
// 39 nodes that never changed position.  Nothing said whether a *moving* class was
// even in the list, which is the one fact the next run needs.
static void PmMoveSurvey(unsigned long long nowQpc, unsigned long long arr, int count)
{
    typedef struct { unsigned long long mt; int seen; int moved; } Tally;
    Tally t[8];
    int used = 0;
    int i;
    int n;
    char line[256];
    char one[48];

    if (g_pmSurveyQpc != 0 && nowQpc - g_pmSurveyQpc < (unsigned long long)(g_qpf * 2.0))
        return;
    g_pmSurveyQpc = nowQpc;
    memset(t, 0, sizeof t);

    n = count < PM_SURVEY ? count : PM_SURVEY;
    // Hash the previous snapshot once; the per-node match below is then O(1)
    // instead of a scan over every previous pointer.
    memset(g_pmSurveyPrevIdx, 0, sizeof g_pmSurveyPrevIdx);
    for (i = 0; i < g_pmSurveyCount; i++)
    {
        unsigned long long p = g_pmSurveyPrevPtr[i];
        unsigned int slot;
        int probe;
        if (p == 0) continue;
        slot = PmSurveySlot(p);
        for (probe = 0; probe < 8; probe++)
        {
            unsigned int at = (slot + (unsigned int)probe) & (PM_SURVEY_SLOTS - 1);
            if (g_pmSurveyPrevIdx[at] == 0)
            {
                g_pmSurveyPrevIdx[at] = i + 1;
                break;
            }
        }
    }
    for (i = 0; i < n; i++)
    {
        unsigned long long node = 0;
        unsigned long long mt = 0;
        float x = 0.0f;
        float y = 0.0f;
        int k;
        int moved = 0;

        if (!ReadFast(arr + 16 + (unsigned long long)i * 8, &node, 8)) break;
        if (node < 0x10000ull || (node & 7ull) != 0) continue;
        if (!ReadFast(node, &mt, 8)) continue;
        mt &= ~7ull;
        if (mt == 0 || !PmInImage(mt)) continue;

        for (k = 0; k < used; k++) if (t[k].mt == mt) break;
        if (k == used)
        {
            if (used >= (int)(sizeof t / sizeof t[0])) continue;
            t[used].mt = mt;
            t[used].seen = 0;
            t[used].moved = 0;
            used++;
        }
        t[k].seen++;

        // Match the node by POINTER, not by array index: the array is reordered
        // as objects are added, so an index holds a different node 2 s later.
        if (PmReadPos(node, &x, &y))
        {
            int p = PmSurveyLookup(node);
            if (p >= 0)
            {
                float dx = x - g_pmSurveyPrevX[p];
                float dy = y - g_pmSurveyPrevY[p];
                // 2 s apart: a walking enemy or a bullet covers several units,
                // so the per-tick 4 u gate does not apply here.
                if (dx > -200.0f && dx < 200.0f && dy > -200.0f && dy < 200.0f &&
                    (dx > 0.001f || dx < -0.001f || dy > 0.001f || dy < -0.001f))
                {
                    moved = 1;
                }
            }
        }
        if (moved) t[k].moved++;

        if (i < PM_SURVEY && PmReadPos(node, &x, &y))
        {
            g_pmSurveyCurPtr[i] = node;
            g_pmSurveyCurX[i] = x;
            g_pmSurveyCurY[i] = y;
        }
        else if (i < PM_SURVEY)
        {
            g_pmSurveyCurPtr[i] = 0;
        }
    }
    g_pmSurveyCount = n;
    memcpy(g_pmSurveyPrevPtr, g_pmSurveyCurPtr, sizeof g_pmSurveyPrevPtr);
    memcpy(g_pmSurveyPrevX, g_pmSurveyCurX, sizeof g_pmSurveyPrevX);
    memcpy(g_pmSurveyPrevY, g_pmSurveyCurY, sizeof g_pmSurveyPrevY);

    // Log the three tables with the most movement, biggest first.
    {
        int a;
        int b;
        for (a = 0; a < used; a++)
        {
            for (b = a + 1; b < used; b++)
            {
                if (t[b].moved > t[a].moved)
                {
                    Tally tmp = t[a];
                    t[a] = t[b];
                    t[b] = tmp;
                }
            }
        }
    }
    line[0] = 0;
    {
        // The three busiest movers, plus the learned table even when it is not
        // among them: `learned=NONE` over many seconds is the signature of a list
        // that no longer holds the bullets, which the top-three line hid.
        int show[4];
        int nshow = 0;
        int learnedAt = -1;
        int k;
        int dup;

        for (i = 0; i < used && i < 3; i++) show[nshow++] = i;
        for (i = 0; i < used; i++) if (t[i].mt == g_pmMt) learnedAt = i;
        if (g_pmMt != 0 && learnedAt >= 0)
        {
            dup = 0;
            for (k = 0; k < nshow; k++) if (show[k] == learnedAt) dup = 1;
            if (!dup)
            {
                if (nshow >= 3) nshow = 2;
                show[nshow++] = learnedAt;
            }
        }
        for (i = 0; i < nshow; i++)
        {
            _snprintf_s(one, sizeof one, _TRUNCATE, "%s0x%llx:%d/%d",
                        i ? " " : "", t[show[i]].mt, t[show[i]].moved, t[show[i]].seen);
            strcat_s(line, sizeof line, one);
        }
    }
    LogFmt("projmove moved/seen %s (learned=0x%llx)\n", line, g_pmMt);

    // While learning, the same window also says whether the vote gate is reachable:
    // `new` nodes first seen, of which `near` fell inside a young announcement's
    // tolerance (the vote test), `spawns` announcements seen, `votes` actually cast,
    // and `min` the smallest new-node-to-spawn distance.  Run 7 cast three votes in
    // ten minutes; this line says which of the three explanations applies.
    if (g_pmMt == 0)
    {
        float minDist = (g_pmGateMin < 1.0e8f) ? g_pmGateMin : 0.0f;
        LogFmt("projgate new=%lld near=%lld spawns=%lld votes=%lld min=%.2f\n",
               g_pmGateNew, g_pmGateNear, g_pmGateSpawns, g_pmGateVotes,
               (double)minDist);
        g_pmGateNew = 0;
        g_pmGateNear = 0;
        g_pmGateSpawns = 0;
        g_pmGateVotes = 0;
        g_pmGateMin = 1.0e9f;
    }
}

// The World object itself is replaced on a zone change: the client hands a NEW
// `World*` to the movement integrator and the old object is freed.  Run 3 latched
// the first pointer forever, so after the dungeon transition every discovery
// attempt failed with `projfind World=... is not an object` and the reader stayed
// blind to the end of the run even though the client was in a live zone with 414
// more spawns.  The layer offset and the learned MethodTable are build-stable, so
// they survive; the per-frame caches do not.
static void PmWorldChanged(unsigned long long world)
{
    unsigned long long old = g_worldPtr;
    if (world == 0 || world == old) return;
    g_worldPtr = world;
    if (old == 0)
    {
        // The first sighting is not a change: nothing has been cached yet.
        return;
    }
    g_pmWorldChanges++;
    g_pmZone++;                 // a new World is a new zone, whatever the layer says
    g_pmZoneValid = 0;          // the next successful locate adopts its layer objects

    // Node pointers from the old zone are dead (and their memory may be reused),
    // so every cached identity and position goes with them.
    PmPrevClear();
    g_pmNodeCount = 0;
    g_pmCount = 0;
    g_pmLastWalkQpc = 0;            // no bogus dt across the transition
    g_pmVelCount = 0;
    g_pmVelMax = 0.0f;
    g_pmLocateFails = 0;
    g_pmBulletsLogged = 0;          // one evidence line per zone
    g_pmDumpFirstNode = 0;          // one identity dump pair per zone
    g_pmDumpSecond = 0;
    g_pmDumpPeerDone = 0;
    g_pmDumpWireDone = 0;           // one labelled node pair per zone
    g_pmDumpNoWireDone = 0;
    g_pmNearLogs = 0;               // a new zone gets its own announcement windows
    g_pmVelLogged = 0;
    g_pmVelNoneLogged = 0;
    g_pmVelNoneSince = 0;
    g_pmSkipVotes = 1;              // the first walk after a change is all "new"

    if (g_pmWorldChanges <= 8)
    {
        LogFmt("projmem world changed 0x%llx -> 0x%llx (state=%d layeroff=0x%x "
               "mt=0x%llx zone=%d); re-reading the layer\n",
               old, world, g_pmState, (unsigned)g_pmLayerFound, g_pmMt, g_pmZone);
    }
    else if (g_pmWorldChanges == 9)
    {
        Log("projmem world changed again; further changes are not logged "
            "(a flapping World pointer would show as frames= not advancing)\n");
    }
}

static void PmWalk(unsigned long long nowQpc)
{
    unsigned long long arr = 0;
    int count = 0;
    int i;
    int bullets = 0;
    int nodeCount = 0;
    int fault = 0;
    int learning = (g_pmMt == 0);
    ProjRec spawns[PM_SPAWN_RING];
    int spawnCount = 0;
    float px = 0.0f;
    float py = 0.0f;
    int playerOk = 0;              // the live player-object read succeeded this walk
    // Candidates for `projnear`: new nodes within 15 u of a young announcement.
    typedef struct
    {
        unsigned long long mt;
        float d;
        float dirX;
        float dirY;
        int hasDir;
    } PmNear;
    PmNear cand[PM_NEAR_MAX];
    int candCount = 0;
    int candSpawn = -1;

    if (!PmLocate(&arr, &count))
    {
        // A zone change replaces the layer (the first run's walk froze after one).
        // After a few seconds of failure, discover again instead of staying blind.
        g_pmLocateFails++;
        if (g_pmLocateFails > 150 && g_pmState == 2)
        {
            g_pmState = 1;
            g_pmDiscoverTries = 0;
            g_pmGiveUpLogged = 0;
            g_pmLocateFails = 0;
            g_pmSkipVotes = 3;
            g_pmScanOff = 8;
            g_pmScanPasses = 0;
            g_pmWorldDumped = 0;
            // The pinned offsets just failed to resolve for 150 walks, so they are
            // not this world's layout: let the scan find it again.
            g_pmPinned = 0;
            g_pmPinFails = 0;
            PmPrevClear();
            g_pmNodeCount = 0;
            g_pmCount = 0;
            g_pmVelCount = 0;
    g_pmVelMax = 0.0f;
            g_pmZone++;             // the layer was lost: the next find is a new zone
            g_pmZoneValid = 0;
            // The next layer is a new set of projectile types; see the layer-change block.
            if (g_pmRadiusOff == 0 && g_pmRadiusScans >= PM_RADIUS_SCANS_MAX) g_pmRadiusScans = 0;
            Log("projmem: the layer moved (zone change?); rediscovering\n");
        }
        return;
    }
    g_pmLocateFails = 0;
    if (count > PM_MAX_NODES) count = PM_MAX_NODES;
    g_pmVelCount = 0;
    g_pmVelMax = 0.0f;
    g_pmDescrRadius = 0;
    g_pmDescrDamage = 0;
    g_pmOwnerFlagged = 0;
    g_pmOwnerKnownCount = 0;
    g_pmFieldBul = 0;            // the discovery budget is per walk

    // A zone change that does NOT replace the World (runs 6 and 10: same pointer,
    // 672 -> 347 nodes, and 767 -> 371) is invisible in the World pointer, but the
    // layer object or its child List is replaced.  Adopting the pair here (and
    // bumping `zone` when it changes) is what lets a consumer reset a serial map
    // exactly once per zone instead of guessing from a node count that also moves
    // when the list reallocates.
    if (!g_pmZoneValid)
    {
        g_pmZoneContainer = g_pmResolvedContainer;
        g_pmZoneList = g_pmResolvedList;
        g_pmZoneValid = 1;
        if (g_pmZone == 0) g_pmZone = 1;
    }
    else if (g_pmResolvedContainer != g_pmZoneContainer || g_pmResolvedList != g_pmZoneList)
    {
        g_pmZoneContainer = g_pmResolvedContainer;
        g_pmZoneList = g_pmResolvedList;
        g_pmZone++;
        // A layer-only zone change must also retire the per-zone dumps: the previous
        // zone's first node pointer is dead, and the labelled pair belongs to the zone.
        g_pmDumpFirstNode = 0;
        g_pmDumpSecond = 0;
        g_pmDumpPeerDone = 0;
        g_pmDumpWireDone = 0;
        g_pmDumpNoWireDone = 0;
        // A zone change is a new set of projectile types: a search that ran out of budget
        // in the last one gets a fresh window here, because the next dungeon is exactly
        // where the missing second size may live.  The votes (the evidence) are kept.
        if (g_pmRadiusOff == 0 && g_pmRadiusScans >= PM_RADIUS_SCANS_MAX)
        {
            g_pmRadiusScans = 0;
            Log("projdisc  new zone: the radius search gets a fresh budget\n");
        }
        if (g_pmZone <= 9)
        {
            LogFmt("projmem layer changed (zone=%d container=0x%llx list=0x%llx "
                   "nodes=%d mt=0x%llx)\n",
                   g_pmZone, g_pmZoneContainer, g_pmZoneList, g_pmNodeCount, g_pmMt);
        }
        else if (g_pmZone == 10)
        {
            Log("projmem layer changed again; further layer changes are not logged\n");
        }
    }

    if (learning)
    {
        g_pmLearningFrames++;
    }
    // The descriptor search needs the spawn ring too (its damage is the validation), so
    // it is read while the layer search or the descriptor search is still open.  The
    // dump tags also use it, so a capture keeps reading it while `projdump=1`.
    if (learning || g_pmHitsOff == 0 || g_pmDmgOff == 0 || g_pmDump)
    {
        spawnCount = PmRecentSpawns(nowQpc, spawns, PM_SPAWN_RING);
    }
    g_pmSpawnsSeen += spawnCount;
    g_pmGateSpawns += spawnCount;

    // Best effort: the walk still publishes with playerOk=0 when this fails, and a host
    // must then fall back to the wire position rather than steer on (0,0).
    playerOk = PmReadPlayerPos(&px, &py) ? 1 : 0;

    // The time between this walk and the previous one is the velocity's dt.
    {
        double dt = 0.0;
        if (g_pmLastWalkQpc != 0 && nowQpc > g_pmLastWalkQpc)
        {
            dt = (double)(nowQpc - g_pmLastWalkQpc) / g_qpf;
        }
        g_pmWalkDtSec = (dt > 0.001 && dt < 0.5) ? (float)dt : 0.0f;
    }
    g_pmLastWalkQpc = nowQpc;

    __try
    {
        for (i = 0; i < count; i++)
        {
            unsigned long long node = *(volatile unsigned long long*)
                (arr + 16 + (unsigned long long)i * 8);
            unsigned long long mt;
            int isBullet;
            int isNew;
            int voteIdx;
            float x = 0.0f;
            float y = 0.0f;
            int havePos = 0;

            if (node < 0x10000ull || (node & 7ull) != 0) continue;
            mt = *(volatile unsigned long long*)node;
            mt &= ~7ull;
            if (mt == 0 || !PmInImage(mt)) continue;

            isBullet = (g_pmMt != 0 && mt == g_pmMt);
            isNew = (PmPrevFind(node, NULL, NULL) < 0);
            voteIdx = learning ? PmVoteIndexForMt(mt) : -1;

            if (isBullet || (learning && isNew) || voteIdx >= 0)
            {
                float nx = *(volatile float*)(node + g_posXOff);
                float ny = *(volatile float*)(node + g_posXOff + 4);
                if (PmPlausibleCoord(nx) && PmPlausibleCoord(ny))
                {
                    x = nx;
                    y = ny;
                    havePos = 1;
                }
            }

            // Credit movement to the vote table this node belongs to.  The >4 u
            // guard rejects the "no previous position" sentinel (0,0) a node has
            // on the first frame its table is watched.
            if (voteIdx >= 0 && havePos)
            {
                float ox2 = 0.0f;
                float oy2 = 0.0f;
                if (PmPrevFind(node, &ox2, &oy2) >= 0)
                {
                    float sx = x - ox2;
                    float sy = y - oy2;
                    if (sx > -4.0f && sx < 4.0f && sy > -4.0f && sy < 4.0f &&
                        (sx > 0.001f || sx < -0.001f || sy > 0.001f || sy < -0.001f))
                    {
                        g_pmVote[voteIdx].moved++;
                    }
                }
            }

            if (isBullet && havePos && bullets < g_pmMax && bullets < PM_MAX_REC)
            {
                float ox = 0.0f;
                float oy = 0.0f;
                float vx = 0.0f;
                float vy = 0.0f;
                // Every "no velocity" case is counted: a run that publishes
                // positions with vel=(0,0) for ever must say which of the three
                // reasons it hit (no previous frame, a jump >4 u, a bad dt).
                if (PmPrevFind(node, &ox, &oy) < 0)
                {
                    g_pmPrevMiss++;
                }
                else if (g_pmWalkDtSec <= 0.0f)
                {
                    g_pmDtZero++;
                }
                else
                {
                    float ddx = x - ox;
                    float ddy = y - oy;
                    float moveDist = (float)sqrt((double)(ddx * ddx + ddy * ddy));
                    // A bullet moves a fraction of a unit per frame; a "delta"
                    // larger than this is not motion but a stale or recycled
                    // previous entry, so the velocity stays unknown for one frame
                    // rather than claiming 9000 u/s.
                    if (moveDist < 4.0f)
                    {
                        if (moveDist == 0.0f) g_pmSame++;
                        vx = ddx / g_pmWalkDtSec;
                        vy = ddy / g_pmWalkDtSec;
                        if (vx * vx + vy * vy > 3600.0f) { vx = 0.0f; vy = 0.0f; }
                    }
                    else
                    {
                        g_pmPrevJump++;
                    }
                }
                if (vx != 0.0f || vy != 0.0f)
                {
                    float speed = (float)sqrt((double)(vx * vx + vy * vy));
                    g_pmVelCount++;
                    if (speed > g_pmVelMax) g_pmVelMax = speed;
                    g_pmVelSampleX = x;
                    g_pmVelSampleY = y;
                    g_pmVelSampleVx = vx;
                    g_pmVelSampleVy = vy;
                }
                g_pmRecs[bullets].x = x;
                g_pmRecs[bullets].y = y;
                g_pmRecs[bullets].vx = vx;
                g_pmRecs[bullets].vy = vy;
                g_pmRecs[bullets].mt = (int)(mt & 0xFFFFFFFFull);
                g_pmRecs[bullets].radius = 0.0f;
                g_pmRecs[bullets].speed = 0.0f;
                g_pmRecs[bullets].lifetime = 0.0f;
                g_pmRecs[bullets].damage = 0;
                g_pmRecs[bullets].owner = 0;
                g_pmRecs[bullets].size = 0.0f;
                // Read inside the SEH block: the node is live right now.  `serial`
                // carries the zone-scoped object serial the consumer keys on; the
                // `+0x15C` value stays as the refuted tripwire.
                {
                    unsigned int ser = 0;
                    unsigned int id = 0;
                    if (!ReadU32(node + g_pmSerialOff, &ser)) ser = 0;
                    if (!ReadU32(node + g_pmIdOff, &id)) id = 0;
                    g_pmRecs[bullets].serial = (int)ser;
                    if (bullets < 8)
                    {
                        g_pmBulletSer[bullets] = ser;
                        g_pmBulletId[bullets] = id;
                    }
                }
                // The field half: collision disc (`Projectile.Radius`), the node's rolled
                // `Damage`, and the ownership pair.  Each offset is discovered from its own
                // evidence and re-validated on every read (PmFieldFill); a run that never
                // adopts one says so in the log.
                if (PmFieldFill(node, x, y, spawns, spawnCount, nowQpc, isNew,
                                &g_pmRecs[bullets]))
                {
                    if (g_pmRecs[bullets].radius > 0.0f) g_pmDescrRadius++;
                    if (g_pmRecs[bullets].damage > 0) g_pmDescrDamage++;
                }
                if ((g_pmRecs[bullets].owner & 2u) != 0) g_pmOwnerFlagged++;
                if ((g_pmRecs[bullets].owner & 32u) != 0) g_pmOwnerKnownCount++;
                // The first bullet of the zone is also the node of the identity
                // dump pair (first and +20 walks), which is how the next live run
                // recovers the identity field.  The SECOND bullet of that walk is
                // dumped too: two nodes of the same class at the same tick are what
                // proves a candidate field is unique per node rather than per class.
                if (g_pmDump && g_pmDumpFirstNode == 0)
                {
                    g_pmDumpFirstNode = node;
                    g_pmDumpFirstFrame = g_pmFrames;
                    PmDumpObject("bullet-first", node, PmDumpNodeBytes());
                }
                else if (g_pmDump && !g_pmDumpPeerDone && node != g_pmDumpFirstNode)
                {
                    g_pmDumpPeerDone = 1;
                    PmDumpObject("bullet-peer", node, PmDumpNodeBytes());
                }
                // The labelled pair the own-shot filter needs: one NEW node a young wire
                // announcement explains, and one NEW node no live announcement explains.
                // The dump is the whole object, so a run where an offset was not adopted
                // still yields the bytes to diff (wire-explained = enemy spawn, no-wire =
                // the client's own predicted shot).  The bullet-first node is excluded from
                // both: an earlier run dumped the SAME node as `bullet-nowire` twenty walks
                // later, when its announcement had simply aged out of the window.
                if (g_pmDump && !learning && isNew && node != g_pmDumpFirstNode)
                {
                    int wire = PmYoungSpawn(x, y, spawns, spawnCount, nowQpc);
                    if (wire && !g_pmDumpWireDone)
                    {
                        g_pmDumpWireDone = 1;
                        PmDumpObject("bullet-wire", node, PmDumpNodeBytes());
                    }
                    else if (!wire && !g_pmDumpNoWireDone)
                    {
                        g_pmDumpNoWireDone = 1;
                        PmDumpObject("bullet-nowire", node, PmDumpNodeBytes());
                    }
                }
                bullets++;
            }

            if (learning && isNew && havePos)
            {
                // Coverage of the vote gate, for the survey line.  This is the same
                // test PmVotePending applies (young announcement, 1.5 + 8*age), but
                // measured on the node's first sight, before the pending hold; the
                // smallest distance says whether the gate is merely too tight.
                int s;
                int matched = 0;
                int bestS = -1;
                float best = 1.0e9f;
                g_pmGateNew++;
                for (s = 0; s < spawnCount; s++)
                {
                    double age = (double)(nowQpc - spawns[s].qpc) / g_qpf;
                    float dx;
                    float dy;
                    float d;
                    if (age < 0.0 || age >= 0.35) continue;
                    dx = x - spawns[s].x;
                    dy = y - spawns[s].y;
                    d = (float)sqrt((double)(dx * dx + dy * dy));
                    if (d < best) { best = d; bestS = s; }
                    if (d <= 1.5f + 8.0f * (float)age) matched = 1;
                }
                if (matched) g_pmGateNear++;
                if (best < g_pmGateMin) g_pmGateMin = best;

                // The first few announcement windows, spelled out: a new node's class,
                // distance and unit direction, for the run that has to decide where the
                // live bullets actually are.
                if (g_pmNearLogs < PM_NEAR_LOGS && bestS >= 0 && best < 15.0f &&
                    candCount < PM_NEAR_MAX)
                {
                    float dx2 = 0.0f;
                    float dy2 = 0.0f;
                    float len2;
                    cand[candCount].mt = mt;
                    cand[candCount].d = best;
                    cand[candCount].hasDir = 0;
                    cand[candCount].dirX = 0.0f;
                    cand[candCount].dirY = 0.0f;
                    if (ReadFast(node + 0xB8, &dx2, 4) && ReadFast(node + 0xBC, &dy2, 4))
                    {
                        len2 = dx2 * dx2 + dy2 * dy2;
                        if (len2 > 0.25f && len2 < 2.25f)
                        {
                            cand[candCount].hasDir = 1;
                            cand[candCount].dirX = dx2;
                            cand[candCount].dirY = dy2;
                        }
                    }
                    if (candSpawn < 0) candSpawn = bestS;
                    candCount++;
                }

                // Hold the node for the pending-vote pass instead of voting here:
                // the announcement may arrive a few ticks later than the node.
                PmPending* pp = &g_pmPend[g_pmPendAt];
                pp->node = node;
                pp->mt = mt;
                pp->qpc = nowQpc;
                pp->x = x;
                pp->y = y;
                pp->voted = 0;
                g_pmPendAt = (g_pmPendAt + 1) % PM_PEND;

                if (spawnCount > 0 && !g_pmLearnProbeLogged)
                {
                    // One line from the first candidate the learning pass ever
                    // looks at, measured against the newest spawn record:
                    // "votes never start" was otherwise a silent failure.
                    double age = (double)(nowQpc - spawns[0].qpc) / g_qpf;
                    float dx = x - spawns[0].x;
                    float dy = y - spawns[0].y;
                    float dist = (float)sqrt((double)(dx * dx + dy * dy));
                    float tol = 1.5f + 8.0f * (float)age;
                    g_pmLearnProbeLogged = 1;
                    LogFmt("projlearn first new node=0x%llx pos=(%.2f,%.2f) "
                           "age=%.3f dist=%.2f tol=%.2f spawns=%d\n",
                           node, (double)x, (double)y, age, (double)dist,
                           (double)tol, spawnCount);
                }
            }

            if (nodeCount < PM_MAX_NODES)
            {
                g_pmNodeCur[nodeCount] = node;
                g_pmNodeX[nodeCount] = x;
                g_pmNodeY[nodeCount] = y;
                nodeCount++;
            }
        }
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        fault = 1;
    }

    if (fault)
    {
        g_pmFaults++;
        if (g_pmFaults <= 3)
        {
            LogFmt("projwalk fault #%d count=%d arr=0x%llx (read aborted, nothing published)\n",
                   g_pmFaults, count, arr);
        }
        return;
    }

    // The first few announcement windows, spelled out.  One line per window:
    //   projnear spawn=(x,y) ang=A n=K 0xMT@D dir=(x,y) | ...
    // This is the evidence that decides whether the live bullets are near the muzzle
    // (the gate's tolerance is the problem) or in another child list (`listoff=392`).
    if (candCount > 0 && candSpawn >= 0 && g_pmNearLogs < PM_NEAR_LOGS)
    {
        char line[512];
        char one[112];
        int k;
        g_pmNearLogs++;
        _snprintf_s(line, sizeof line, _TRUNCATE, "projnear spawn=(%.2f,%.2f) ang=%.3f n=%d",
                    (double)spawns[candSpawn].x, (double)spawns[candSpawn].y,
                    (double)spawns[candSpawn].angle, candCount);
        for (k = 0; k < candCount; k++)
        {
            if (cand[k].hasDir)
            {
                _snprintf_s(one, sizeof one, _TRUNCATE, " | 0x%llx@%.2f dir=(%.2f,%.2f)",
                            cand[k].mt, (double)cand[k].d,
                            (double)cand[k].dirX, (double)cand[k].dirY);
            }
            else
            {
                _snprintf_s(one, sizeof one, _TRUNCATE, " | 0x%llx@%.2f dir=--",
                            cand[k].mt, (double)cand[k].d);
            }
            strcat_s(line, sizeof line, one);
        }
        LogFmt("%s\n", line);
    }

    // The current node set becomes the previous one for the next frame.
    PmPrevClear();
    for (i = 0; i < nodeCount; i++)
    {
        PmPrevInsert(g_pmNodeCur[i], g_pmNodeX[i], g_pmNodeY[i]);
    }
    g_pmNodeCount = nodeCount;
    g_pmCount = bullets;
    g_pmFrames++;
    if (g_pmSkipVotes > 0) g_pmSkipVotes--;

    // Vote the nodes held from this and the last few walks (either order of node
    // creation and spawn announcement), then survey what actually moves.
    if (learning)
    {
        g_pmVotesHere = 0;
        PmVotePending(nowQpc, spawns, spawnCount);
        g_pmGateVotes += g_pmVotesHere;
    }
    PmMoveSurvey(nowQpc, arr, count);

    if (learning) PmConsiderMt(nowQpc);
    PmPublish(px, py, playerOk);

    // Identity probe: the first published bullet is dumped once, and again after
    // twenty walks.  Diffing the two dumps names the field that is unique per node
    // and changes with the position -- the consumer's identity key (the pointer is
    // not one: a recycled node would inherit a position).
    if (g_pmDump && !g_pmDumpSecond && g_pmDumpFirstNode != 0 &&
        g_pmFrames - g_pmDumpFirstFrame >= 20)
    {
        g_pmDumpSecond = 1;
        PmDumpObject("bullet-later", g_pmDumpFirstNode, PmDumpNodeBytes());
    }
    // The first published bullet is worth a line even when its velocity is not
    // known yet: run 3 published a dozen bullets and printed nothing, which left
    // "does the velocity work?" unanswerable from the log.  This line now carries
    // the dt and the evidence line below says when a velocity was measured.
    if (bullets > 0 && !g_pmBulletsLogged)
    {
        char idbuf[64];
        char one[16];
        int k;
        idbuf[0] = 0;
        for (k = 0; k < bullets && k < 4; k++)
        {
            _snprintf_s(one, sizeof one, _TRUNCATE, "%s%08x", k ? "," : "", g_pmBulletSer[k]);
            strcat_s(idbuf, sizeof idbuf, one);
        }
        g_pmBulletsLogged = 1;
        LogFmt("projmem bullets n=%d first=(%.3f,%.3f) vel=(%.2f,%.2f) mt=0x%llx dt=%.4f "
               "ser=0x%s\n",
               bullets, (double)g_pmRecs[0].x, (double)g_pmRecs[0].y,
               (double)g_pmRecs[0].vx, (double)g_pmRecs[0].vy,
               g_pmMt, (double)g_pmWalkDtSec, idbuf);
    }
    if (g_pmVelCount > 0 && !g_pmVelLogged)
    {
        g_pmVelLogged = 1;
        LogFmt("projmem vel ok n=%d at=(%.2f,%.2f) vel=(%.2f,%.2f) max=%.2f dt=%.4f\n",
               g_pmVelCount, (double)g_pmVelSampleX, (double)g_pmVelSampleY,
               (double)g_pmVelSampleVx, (double)g_pmVelSampleVy,
               (double)g_pmVelMax, (double)g_pmWalkDtSec);
    }
    if (bullets > 0)
    {
        if (g_pmVelCount > 0)
        {
            g_pmVelNoneSince = 0;
        }
        else if (g_pmVelNoneSince == 0)
        {
            g_pmVelNoneSince = g_pmFrames;
        }
        else if (!g_pmVelNoneLogged && g_pmFrames - g_pmVelNoneSince > 180)
        {
            // ~2 s of bullets with no measured velocity: say which gate rejected
            // them, because "vel=0 forever" is otherwise indistinguishable from a
            // missing log line (which is exactly what run 3 looked like).
            g_pmVelNoneLogged = 1;
            LogFmt("projmem vel NONE: %lld frames of %d bullets with no velocity "
                   "(dt=%.4f prevmiss=%lld jumps=%lld dtzero=%lld same=%lld)\n",
                   g_pmFrames - g_pmVelNoneSince, bullets, (double)g_pmWalkDtSec,
                   g_pmPrevMiss, g_pmPrevJump, g_pmDtZero, g_pmSame);
        }
    }
}

// The frame-anchor entry point.  Rate-limited by `projstride`; a discovery
// attempt is rate-limited to once every 30 walks so a wrong World pointer does
// not turn the frame hook into a scanner.
static int g_pmWalkTicks = 0;

static void ProjMemFrame(void)
{
    LARGE_INTEGER t0;
    LARGE_INTEGER t1;
    unsigned long long now;
    unsigned long long freq;

    // The collision grid is published on the game's own tick and must not depend
    // on projmode: run it before the projmem gate so a host reading
    // `drelayMapGrid` works even when the projectile walk is off.
    MapGridFrame();

    if (!g_pmWant) return;
    if (g_pmStride > 1 && ((unsigned long long)(g_pmWalkTicks++) % g_pmStride) != 0) return;

    QueryPerformanceCounter(&t0);
    now = (unsigned long long)t0.QuadPart;
    freq = (unsigned long long)(g_qpf > 0.0 ? g_qpf : 1.0);

    if (g_pmState != 2)
    {
        g_pmAttempts++;
        if (g_pmAttempts == 1 || (g_pmAttempts % 30) == 0)
        {
            // A pinned layer is verified against its own witness before it is
            // trusted, and only then does the (expensive) scan run.  Run B spent
            // 45 s slicing a scan while the client sat in a live zone; with the
            // offsets this build has shown in every run, that wait is avoidable.
            if (g_pmPinned)
            {
                if (!PmVerifyPinned())
                {
                    if (++g_pmPinFails >= 3)
                    {
                        g_pmPinned = 0;
                        LogFmt("projmem: the pinned layer (0x%x/%d/%d) did not verify "
                               "%d times; scanning for it instead\n",
                               (unsigned)g_pmLayerFound, g_pmListFound, g_pmModeFound,
                               g_pmPinFails);
                    }
                }
                else
                {
                    g_pmPinFails = 0;
                }
            }
            if (g_pmState != 2 && g_pmFind)
            {
                if (g_pmScanPasses < 8)
                {
                    g_pmDiscoverTries++;
                    if (!PmDiscover())
                    {
                        g_pmState = 1;
                        if (strcmp(g_pmWhy, "discovering") != 0)
                        {
                            strcpy_s(g_pmWhy, sizeof g_pmWhy, "discovering");
                            Log("projmem: discovering the game-object layer\n");
                        }
                    }
                }
                else if (!g_pmGiveUpLogged)
                {
                    g_pmGiveUpLogged = 1;
                    g_pmState = 3;
                    Log("projmem: eight full scans found no layer; the walk is off "
                        "(see the projfind lines and the world dump above)\n");
                }
            }
        }
    }

    if (g_pmState == 2)
    {
        PmWalk(now);
    }

    QueryPerformanceCounter(&t1);
    g_pmCostUs = (long long)(((unsigned long long)t1.QuadPart - now) * 1000000ull / freq);
    if (g_pmCostUs > g_pmCostMax) g_pmCostMax = g_pmCostUs;
}

// The radian values the WASD key vectors produce.  Angle.Normalize wraps into
// [0, 2*pi), which is why S is 3*pi/2 and not -pi/2 -- the single most expensive
// trap in this scan (docs/hook/aot/INPUT-ACTUATION-SPEC.md section 2).
//   W = atan2( 1, 0) = +pi/2 = 0x3FC90FDB
//   A = atan2( 0,-1) =  pi   = 0x40490FDB
//   S = normalize(atan2(-1,0)) = 3*pi/2 = 0x4096CBE4  (a float add of -pi/2+2pi)
//   D = atan2( 1, 0) = 0
// -pi/2 and -pi are kept as tolerated spellings for a build that normalises
// differently; they cost nothing because the phase test only needs "non-zero and
// different from every value this address has held before".
static const unsigned int kAngles[] =
{
    0x3FC90FDBu,   // +pi/2
    0x40490FDBu,   // +pi
    0x4096CBE4u,   // 3*pi/2
    0xBFC90FDBu,   // -pi/2 (not observed on 5.8.2; tolerated)
    0xC0490FDBu    // -pi
};
#define ANGLE_COUNT ((int)(sizeof kAngles / sizeof kAngles[0]))

static int IsNonZeroAngle(unsigned int bits)
{
    int i;
    if (bits == 0) return 0;
    for (i = 0; i < ANGLE_COUNT; i++)
        if (bits == kAngles[i]) return 1;
    return 0;
}

// Candidate table.  The scan deliberately does not assume which key produces
// which angle.  Each phase records which of the four values the address has
// taken, and the survivor is the address that took ALL FOUR across the four
// keys.  The values come from the decompiled Angle.Normalize, which wraps into
// [0, 2*pi) -- so S is 3*pi/2, not -pi/2 (docs/hook/aot/INPUT-ACTUATION-SPEC.md
// section 2; the exact bits are the float result of -pi/2 + 2*pi).
#define ANGBIT_ZERO  1u
#define ANGBIT_PI2   2u
#define ANGBIT_PI    4u
#define ANGBIT_3PI2  8u
#define ANGBIT_ALL   15u

typedef struct
{
    unsigned long long addr;
    unsigned int seen;      // bitmask of the angle values this address has held
    unsigned int last;      // the value read in the previous phase
} Cand;

static Cand*  g_cands = NULL;
static unsigned int g_candUsed = 0;
static unsigned int g_candCap = 0;

// Layout-anchored hits from the same pass: MoveAngle+4 == 1.0f and
// MoveAngle-10 == 1.  If the offsets are right, this finds GameInput with no
// phase sequence at all; the phases are the fallback when it finds nothing.
#define LAYOUT_KEEP 1024
static volatile LONG g_layoutHits = 0;
static unsigned long long g_layoutAddrs[LAYOUT_KEEP];
static volatile LONG g_layoutUsed = 0;

// Delta-test scratch: the MoveAngle candidates from phase 1, their W value, and
// their A value.  The four keys are orthogonal, so a real MoveAngle changes by
// exactly +/-pi/2 from one key to the next -- a behaviour, not an offset.
#define DELTA_KEEP 16384
static unsigned long long g_deltaAddrs[DELTA_KEEP];
static float g_deltaA[DELTA_KEEP];
static volatile LONG g_deltaN = 0;
static unsigned long long g_bigSkippedBytes = 0;
static LONG g_bigSkippedRegions = 0;

static int AngleIndex(unsigned int bits)
{
    switch (bits)
    {
    case 0x00000000u: return 0;                     // 0 rad
    case 0x3FC90FDBu: return 1;                     // +pi/2
    case 0x40490FDBu: case 0xC0490FDBu: return 2;    // +/- pi
    case 0x4096CBE4u:                               // 3*pi/2 (normalized -pi/2)
    case 0xBFC90FDBu: return 3;                     // opposite key, unnormalised build
    default: return -1;
    }
}

static unsigned int AngleBit(int index)
{
    return 1u << index;
}

static int CandPush(unsigned long long addr, unsigned int bits, int index)
{
    if (g_candUsed >= g_candCap) return 0;
    g_cands[g_candUsed].addr = addr;
    g_cands[g_candUsed].seen = AngleBit(index);
    g_cands[g_candUsed].last = bits;
    g_candUsed++;
    return 1;
}

// Scan an absolute range for occurrences of the non-zero candidate angles.  The
// read is one 64 KB block under one SEH handler, not a __try per dword: a
// per-read exception frame would make a gigabyte scan take minutes, and the
// probe's whole cost model is "one pass over the heap, once".
static void ScanRange(unsigned long long lo, unsigned long long hi, int firstPhase)
{
    static unsigned char block[65536];
    unsigned long long at = lo & ~0xFFFULL;

    if (!firstPhase) return;
    while (at < hi)
    {
        unsigned long long n = hi - at;
        int ok = 0;
        unsigned long long i;
        if (n > sizeof block) n = sizeof block;
        __try
        {
            memcpy(block, (const void*)at, (size_t)n);
            ok = 1;
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            ok = 0;
        }
        if (ok)
        {
            for (i = 0; i + 4 <= n; i += 4)
            {
                unsigned int bits;
                int idx;
                memcpy(&bits, block + i, 4);
                if (bits == 0) continue;
                idx = AngleIndex(bits);
                if (idx >= 0)
                {
                    if (!CandPush(at + i, bits, idx)) return;
                }
                // The layout signature, independent of the angle VALUE: while a
                // movement key is held the real GameInput has Moving == 1 at
                // MoveAngle-10 and MoveSpeed == 1.0 at MoveAngle+4.  Not assuming
                // the angle constants here matters because Angle is rotated by
                // WorldRotation before it reaches the movement law, so the object
                // need not hold an axis-aligned radian at all.
                if (i + 8 <= n)
                {
                    unsigned int speedBits;
                    unsigned char movingByte = 0xFFu;
                    unsigned long long mv = at + i - 10;
                    memcpy(&speedBits, block + i + 4, 4);
                    if (speedBits != 0x3F800000u) continue;
                    if (mv >= at && mv + 1 <= at + n) movingByte = block[mv - at];
                    else { unsigned int w = 0; if (ReadU32(mv, &w)) movingByte = (unsigned char)w; }
                    if (movingByte == 1)
                    {
                        LONG slot = InterlockedIncrement(&g_layoutHits) - 1;
                        if (slot >= 0 && slot < LAYOUT_KEEP)
                        {
                            g_layoutAddrs[slot] = at + i;
                            if (slot + 1 > g_layoutUsed) g_layoutUsed = slot + 1;
                        }
                    }
                }
            }
        }
        at += n;
        if (!n) break;
    }
}

// Walk committed RW private memory.  Modules are skipped: a constant in .rdata
// is not a mutable input field.
static void ScanHeapFirstPhase(void)
{
    unsigned long long at = 0x10000ULL;
    MEMORY_BASIC_INFORMATION mbi;

    while (at < 0x7FFFFFFFFFF0ULL)
    {
        SIZE_T got = VirtualQuery((LPCVOID)at, &mbi, sizeof mbi);
        unsigned long long step;
        if (!got) break;
        step = (unsigned long long)mbi.RegionSize;
        if (!step) break;

        if (mbi.State == MEM_COMMIT &&
            mbi.Type == MEM_PRIVATE &&
            !(mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) &&
            (mbi.Protect == PAGE_READWRITE || mbi.Protect == PAGE_EXECUTE_READWRITE) &&
            (unsigned long long)mbi.BaseAddress != g_base)
        {
            unsigned long long lo = (unsigned long long)mbi.BaseAddress;
            unsigned long long hi = lo + (unsigned long long)mbi.RegionSize;
            if ((unsigned long long)mbi.RegionSize > 0x40000000ULL)
            {
                g_bigSkippedBytes += (unsigned long long)mbi.RegionSize;
                g_bigSkippedRegions++;
                at = hi;
                continue;
            }
            ScanRange(lo, hi, 1);
            if (g_candUsed >= g_candCap) break;
        }
        at += step;
    }
}

// ---------------------------------------------------------------------------
//  Coverage check / N2 first step: find the player's position pair in memory.
//  The client's own Move packet carries (x,y); while the character stands still
//  every copy of its position is stable, so an exact float-pair scan is a clean
//  test of whether the heap walk reaches the game's managed objects at all.
// ---------------------------------------------------------------------------
#define PAIR_KEEP 32
static volatile LONG g_pairHits = 0;
static unsigned long long g_pairAddrs[PAIR_KEEP];

static void ScanForPositionPair(void)
{
    unsigned int bx, by;
    unsigned long long at = 0x10000ULL;
    MEMORY_BASIC_INFORMATION mbi;
    static unsigned char block[65536];
    float fx = g_playerX, fy = g_playerY;

    memcpy(&bx, &fx, 4);
    memcpy(&by, &fy, 4);
    g_pairHits = 0;

    while (at < 0x7FFFFFFFFFF0ULL)
    {
        SIZE_T got = VirtualQuery((LPCVOID)at, &mbi, sizeof mbi);
        unsigned long long step;
        if (!got) break;
        step = (unsigned long long)mbi.RegionSize;
        if (!step) break;
        if (mbi.State == MEM_COMMIT &&
            mbi.Type == MEM_PRIVATE &&
            !(mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) &&
            (mbi.Protect == PAGE_READWRITE || mbi.Protect == PAGE_EXECUTE_READWRITE) &&
            (unsigned long long)mbi.BaseAddress != g_base &&
            (unsigned long long)mbi.RegionSize <= 0x40000000ULL)
        {
            unsigned long long lo = (unsigned long long)mbi.BaseAddress;
            unsigned long long hi = lo + (unsigned long long)mbi.RegionSize;
            unsigned long long p = lo & ~0xFFFULL;
            while (p < hi)
            {
                unsigned long long n = hi - p;
                int ok = 0;
                if (n > sizeof block) n = sizeof block;
                __try { memcpy(block, (const void*)p, (size_t)n); ok = 1; }
                __except (EXCEPTION_EXECUTE_HANDLER) { ok = 0; }
                if (ok)
                {
                    unsigned long long i;
                    for (i = 0; i + 8 <= n; i += 4)
                    {
                        unsigned int a, b;
                        memcpy(&a, block + i, 4);
                        memcpy(&b, block + i + 4, 4);
                        if ((a == bx && b == by) || (a == by && b == bx))
                        {
                            LONG slot = InterlockedIncrement(&g_pairHits) - 1;
                            if (slot >= 0 && slot < PAIR_KEEP)
                                g_pairAddrs[slot] = p + i;
                        }
                    }
                }
                p += n;
            }
        }
        at += step;
    }
}
static void PhaseScan(int phase)
{
    if (phase == 1)
    {
        g_candUsed = 0;
        if (g_synthPhaseRva && g_scanHi > g_scanLo)
            ScanRange(g_scanLo, g_scanHi, 1);
        else
            ScanHeapFirstPhase();
        return;
    }
    if (phase >= 2 && phase <= 4)
    {
        unsigned int i, out = 0;
        for (i = 0; i < g_candUsed; i++)
        {
            float f;
            unsigned int bits;
            int idx;
            if (!ReadField(g_cands[i].addr, &f, 4)) continue;
            memcpy(&bits, &f, 4);
            idx = AngleIndex(bits);
            if (idx < 0) continue;
            if (bits == g_cands[i].last) continue;   // the key did not reach this field
            g_cands[out].addr = g_cands[i].addr;
            g_cands[out].seen = g_cands[i].seen | AngleBit(idx);
            g_cands[out].last = bits;
            out++;
        }
        g_candUsed = out;
    }
}

// A survivor must have taken all four values.  This is the filter that removes
// every address that merely happened to hold one of them while an unrelated
// animation moved it.
static void PhaseFinal(void)
{
    unsigned int i, out = 0;
    for (i = 0; i < g_candUsed; i++)
    {
        if (g_cands[i].seen != ANGBIT_ALL) continue;
        g_cands[out] = g_cands[i];
        out++;
    }
    g_candUsed = out;
}
// ---------------------------------------------------------------------------
//  Key injection.  Only ever while the foreground window is our process.
// ---------------------------------------------------------------------------
typedef UINT (WINAPI *FnSendInput)(UINT, LPINPUT, int);
static FnSendInput g_SendInput = NULL;

// The probe can put its own game window in the foreground.  Everything else in
// the session (a browser, the harness) can steal it between steps, and unfocused
// input is silently dropped: that is why a steering test can move the character
// and the run immediately after it cannot.  Doing it in-process removes the race.
static HWND g_ownWindow = NULL;

static BOOL CALLBACK FindOwnWindowProc(HWND h, LPARAM lp)
{
    DWORD pid = 0;
    RECT r;
    (void)lp;
    GetWindowThreadProcessId(h, &pid);
    if (pid != GetCurrentProcessId()) return TRUE;
    if (!IsWindowVisible(h)) return TRUE;
    if (GetWindow(h, GW_OWNER) != NULL) return TRUE;
    if (!GetWindowRect(h, &r)) return TRUE;
    if (r.right - r.left < 200 || r.bottom - r.top < 200) return TRUE;
    g_ownWindow = h;
    return FALSE;
}

static void EnsureFocus(void)
{
    HWND fg = GetForegroundWindow();
    DWORD pid = 0;
    DWORD otherTid;
    if (fg)
    {
        GetWindowThreadProcessId(fg, &pid);
        if (pid == GetCurrentProcessId()) return;
    }
    g_ownWindow = NULL;
    EnumWindows(FindOwnWindowProc, 0);
    if (!g_ownWindow) return;
    otherTid = fg ? GetWindowThreadProcessId(fg, NULL) : 0;
    if (otherTid) AttachThreadInput(GetCurrentThreadId(), otherTid, TRUE);
    BringWindowToTop(g_ownWindow);
    SetForegroundWindow(g_ownWindow);
    if (otherTid) AttachThreadInput(GetCurrentThreadId(), otherTid, FALSE);
    Sleep(200);
}

static int GameHasFocus(void)
{
    HWND fg = GetForegroundWindow();
    DWORD pid = 0;
    if (!fg) return 0;
    GetWindowThreadProcessId(fg, &pid);
    return pid == GetCurrentProcessId();
}

// Live steering needs the game foreground: the client gates keyboard input on
// focus (darza.log "[Focus] ... input gated"), and in an agent session the DSH
// GUI takes the foreground between tool calls.  SetForegroundWindow is normally
// refused for a background process, so attach to the foreground thread for the
// duration of the call.  Only ever called while a host has commanded steering.
static BOOL CALLBACK FindGameWindowProc(HWND h, LPARAM lp)
{
    DWORD pid = 0;
    if (!IsWindowVisible(h)) return TRUE;
    GetWindowThreadProcessId(h, &pid);
    if (pid != GetCurrentProcessId()) return TRUE;
    if (GetWindowTextLengthA(h) == 0) return TRUE;
    *(HWND*)lp = h;
    return FALSE;
}

static void FocusGameWindow(void)
{
    HWND fg = GetForegroundWindow();
    HWND h = NULL;
    DWORD fpid = 0;
    DWORD ftid = 0;
    if (fg)
    {
        ftid = GetWindowThreadProcessId(fg, &fpid);
        if (fpid == GetCurrentProcessId()) return;
    }
    EnumWindows(FindGameWindowProc, (LPARAM)&h);
    if (!h) return;
    if (ftid) AttachThreadInput(GetCurrentThreadId(), ftid, TRUE);
    ShowWindow(h, SW_SHOW);
    BringWindowToTop(h);
    SetForegroundWindow(h);
    if (ftid) AttachThreadInput(GetCurrentThreadId(), ftid, FALSE);
}

static void SendKey(unsigned short vk, int up)
{
    INPUT in;
    if (!g_SendInput) return;
    ZeroMemory(&in, sizeof in);
    in.type = INPUT_KEYBOARD;
    in.ki.wVk = vk;
    in.ki.wScan = (WORD)MapVirtualKeyA(vk, MAPVK_VK_TO_VSC);
    in.ki.dwFlags = up ? KEYEVENTF_KEYUP : 0;
    g_SendInput(1, &in, sizeof in);
}

static void ReleaseAllKeys(void)
{
    SendKey((unsigned short)g_steerKey, 1); SendKey('A', 1); SendKey('S', 1); SendKey('D', 1);
}

// ---------------------------------------------------------------------------
//  Discovery thread.  Two drivers:
//    * live   -- SendInput W/A/S/D (the foreground must be this process)
//    * synth  -- a host-owned phase cell at g_synthPhaseRva (offline test)
// ---------------------------------------------------------------------------
static int ReadPhaseCell(void)
{
    unsigned int v = 0;
    if (!g_synthPhaseRva) return -1;
    if (!ReadU32(g_base + g_synthPhaseRva, &v)) return -1;
    return (int)v;
}

static void LogCandidateDump(void)
{    unsigned int i;
    LogFmt("discover candidates after phase 4: %u\n", g_candUsed);
    for (i = 0; i < g_candUsed && i < 24; i++)
    {
        unsigned char dump[96];
        char hex[3 * 96 + 1];
        unsigned long long a = g_cands[i].addr;
        unsigned long long lo = (a > 48) ? a - 48 : 0;
        if (!ReadBytes(lo, dump, sizeof dump)) continue;
        Hex(hex, sizeof hex, dump, sizeof dump);
        LogFmt("candidate addr=0x%llx rva=0x%llx seen=0x%x around=%s\n",
               a, a > g_base ? a - g_base : 0, g_cands[i].seen, hex);
    }
}

// The Moving byte is the one that reads 0 with no key held and 1 with a key
// held.  The layout says it is 10 bytes before MoveAngle, which is inside this
// 96-byte window; that offset is preferred when it flips.
static void FindMovingByte(const unsigned char* before, const unsigned char* during,
                           unsigned int n, unsigned long long baseAddr)
{
    unsigned int i;
    if (n > 38 && before[38] == 0 && during[38] == 1)
    {
        g_movingAddr = baseAddr + 38;
        return;
    }
    for (i = 0; i + 1 <= n; i++)
    {
        if (before[i] == 0 && during[i] == 1)
        {
            g_movingAddr = baseAddr + i;
            return;
        }
    }
}
// The rest of the input struct (Moving, MoveSpeed, the aim floats) is not in the
// trimmed metadata, and the 5.8.2 relative layout did not verify on 5.9.0.  So the
// probe does not guess an offset: it dumps the object around the field it DID
// identify -- in two states, a movement key held and idle -- and the layout is read
// offline.  A Movement bool is a byte that is 1 in the first dump and 0 in the
// second; MoveSpeed is the 1.0f that survives both.
static void DumpAround(const char* tag)
{
    LONG i, n = g_steerAddrCount;
    int k, used;
    if (n <= 0 && g_moveAngleAddr) { g_steerAddrs[0] = g_moveAngleAddr; n = 1; }
    for (i = 0; i < n && i < STEER_COPIES; i++)
    {
        unsigned long long a = g_steerAddrs[i];
        unsigned char buf[128];
        char hex[3 * 128 + 1];
        char words[1000];
        unsigned long long lo = (a > 64) ? (a - 64) : 0;
        if (!ReadBytes(lo, buf, sizeof buf))
        {
            LogFmt("dump %s copy=%ld addr=0x%llx unreadable\n", tag, i, a);
            continue;
        }
        Hex(hex, sizeof hex, buf, sizeof buf);
        words[0] = 0;
        used = 0;
        for (k = 0; k + 4 <= (int)sizeof buf && used < (int)sizeof words - 48; k += 4)
        {
            unsigned int u;
            float f;
            long long off = (long long)(lo + (unsigned long long)k) - (long long)a;
            int wrote;
            memcpy(&u, buf + k, 4);
            memcpy(&f, buf + k, 4);
            wrote = _snprintf_s(words + used, sizeof words - (size_t)used, _TRUNCATE,
                                "%+lld=%u/%.4g ", off, u, (double)f);
            if (wrote <= 0) break;
            used += wrote;
        }
        LogFmt("dump %s copy=%ld addr=0x%llx lo=0x%llx hex=%s\n", tag, i, a, lo, hex);
        LogFmt("dwords %s copy=%ld %s\n", tag, i, words);
    }
}

static void RunDiscovery(void)
{
    if (g_synthPhaseRva)
    {
        // ---- synthetic: the host owns the clock and the fake input struct ----
        int last = -1;
        int deadline = 200;
        g_discoverState = 1;
        LogFmt("discover synthetic: phase cell 0x%llx\n", g_base + g_synthPhaseRva);
        while (g_running && deadline-- > 0)
        {
            int p = ReadPhaseCell();
            if (p != last && p >= 1 && p <= 6)
            {
                last = p;
                LogFmt("discover synthetic phase %d\n", p);
                if (p <= 4)
                {
                    PhaseScan(p);
                    if (p == 4) PhaseFinal();
                }
            }
            if (p >= 5) break;
            Sleep(100);
        }
    }
    else
    {
        // ---- live: keys, with a foreground check at every press ----
        static const unsigned short keys[4] = { 'W', 'A', 'S', 'D' };
        double x0, y0;
        int phase;
        unsigned int i;

        g_discoverState = 1;
        Step(1, "live start");
        EnsureFocus();
        if (!g_SendInput)
        {
            g_discoverState = 3;
            Log("discover failed: SendInput unavailable\n");
            return;
        }

        ReleaseAllKeys();
        Sleep(600);
        if (!GameHasFocus() && g_focusGuard)
        {
            FocusGameWindow();
            Sleep(300);
        }
        if (!GameHasFocus())
        {
            g_discoverState = 3;
            Log("discover failed: game does not have the foreground; input would go elsewhere\n");
            return;
        }

        // Coverage check before the scan proper: while standing still, every copy
        // of the player's position is stable, so an exact float-pair scan says
        // whether the heap walk reaches the game's managed objects.  If this finds
        // nothing, the fault is the scanner, not the MoveAngle phases.
        ScanForPositionPair();
        LogFmt("position scan: (%f, %f) hits=%ld\n",
               (double)g_playerX, (double)g_playerY, (long)g_pairHits);
        Step(2, "position scan done");
        for (i = 0; i < (unsigned int)g_pairHits && i < 8; i++)
            LogFmt("position hit addr=0x%llx rva=0x%llx\n",
                   g_pairAddrs[i],
                   g_pairAddrs[i] > g_base ? g_pairAddrs[i] - g_base : 0);

        // A soft witness first: how far does W move us?  It cannot be a hard
        // gate, because the character may be against a wall while the input poll
        // still writes Moving=1 and MoveAngle every frame.  The hard gate is the
        // layout check below; the witness is what tells that check's failure
        // apart from a keyboard that never reached the game.
        x0 = (double)g_playerX;
        y0 = (double)g_playerY;
        SendKey(keys[0], 0);   // the phase sequence below assumes W is first
        Sleep(600);
        {
            double dx = (double)g_playerX - x0;
            double dy = (double)g_playerY - y0;
            LogFmt("discover witness: holding W moved (%.3f, %.3f), |d|=%.3f units\n",
                   dx, dy, sqrt(dx * dx + dy * dy));
        }
        Log("discover: phase 1 starts with W held\n");

        // Phase 1 runs with W already held; 2..4 change the key.  Only phase 1 is
        // a full-heap scan -- the rest re-read the survivors.
        for (phase = 1; phase <= 4; phase++)
        {
            if (!g_running) { ReleaseAllKeys(); g_discoverState = 3; return; }
            if (phase > 1)
            {
                if (!GameHasFocus() && g_focusGuard)
                {
                    FocusGameWindow();
                    Sleep(200);
                }
                if (!GameHasFocus())
                {
                    ReleaseAllKeys();
                    g_discoverState = 3;
                    Log("discover failed: game lost the foreground mid-scan\n");
                    return;
                }
                SendKey(keys[phase - 1], 0);
                Sleep(450);
            }
            g_discoverStep = 10 + phase;
            PhaseScan(phase);
            if (phase == 4) PhaseFinal();
            LogFmt("discover phase %d key=%c candidates=%u\n",
                   phase, (char)keys[phase - 1], g_candUsed);
            if (phase == 1)
            {
                LogFmt("scan: layoutHits=%ld bigSkippedRegions=%ld bigSkippedBytes=%llu\n",
                       (long)g_layoutHits, (long)g_bigSkippedRegions, g_bigSkippedBytes);
                for (i = 0; i < (unsigned int)g_layoutUsed && i < 16; i++)
                    LogFmt("layout hit addr=0x%llx\n", g_layoutAddrs[i]);
                if (g_useLayout && g_layoutHits > 0 && g_layoutUsed > 0)
                {
                    // The one-pass layout probe found candidates while W was
                    // held.  Do not trust the first one: a different key must
                    // change its float, because that is what MoveAngle does and
                    // an unrelated 1.0f/byte pair does not.
                    unsigned int keep = 0;
                    float wValues[LAYOUT_KEEP];
                    unsigned int k;

                    for (k = 0; k < (unsigned int)g_layoutUsed && k < LAYOUT_KEEP; k++)
                        ReadF32(g_layoutAddrs[k], &wValues[k]);
                    SendKey(keys[0], 1);
                    Sleep(150);
                    SendKey(keys[1], 0);   // A
                    Sleep(400);
                    for (k = 0; k < (unsigned int)g_layoutUsed && k < LAYOUT_KEEP; k++)
                    {
                        float aValue = 0.0f, speed = 0.0f;
                        double d;
                        if (!ReadField(g_layoutAddrs[k], &aValue, 4)) continue;
                        if (aValue == wValues[k]) continue;
                        // The four keys are orthogonal, so a genuine MoveAngle
                        // changes by exactly +/-pi/2 between W and A.  That, plus
                        // MoveSpeed still 1.0 at +4, is what separates it from an
                        // unrelated float that happened to animate.
                        d = (double)aValue - (double)wValues[k];
                        while (d > 3.14159265358979) d -= 2 * 3.14159265358979;
                        while (d < -3.14159265358979) d += 2 * 3.14159265358979;
                        ReadField(g_layoutAddrs[k] + 4, &speed, 4);
                        LogFmt("layout candidate addr=0x%llx w=%.5f a=%.5f d=%.5f speed=%.3f\n",
                               g_layoutAddrs[k], (double)wValues[k], (double)aValue, d, (double)speed);
                        if (fabs(fabs(d) - 1.57079632679490) < 0.05 &&
                            fabs((double)speed - 1.0) < 1e-6)
                        {
                            g_layoutAddrs[keep] = g_layoutAddrs[k];
                            keep++;
                        }
                    }
                    SendKey(keys[1], 1);
                    ReleaseAllKeys();
                    LogFmt("layout: %ld hits, %u survived the pi/2 + MoveSpeed test\n",
                           (long)g_layoutHits, keep);
                    if (keep == 1)
                    {
                        g_moveAngleAddr = g_layoutAddrs[0];
                        g_movingAddr = g_moveAngleAddr - 10;
                        g_candidateCount = (LONG)g_candUsed;
                        g_discoverState = 2;
                        LogFmt("discover FOUND (layout fast path) moveangle=0x%llx "
                               "rva=0x%llx moving=0x%llx\n",
                               g_moveAngleAddr,
                               g_moveAngleAddr > g_base ? g_moveAngleAddr - g_base : 0,
                               g_movingAddr);
                        {
                            float speed = 0.0f;
                            unsigned int movingWord = 0;
                            ReadF32(g_moveAngleAddr + 4, &speed);
                            ReadU32(g_moveAngleAddr - 10, &movingWord);
                            LogFmt("discover layout speed=%.3f moving@-10=0x%02x\n",
                                   (double)speed, movingWord & 0xFFu);
                        }
                        return;
                    }
                    g_layoutHits = 0;   // ambiguous: fall through to the phases
                }

                // Layout offsets did not confirm an object.  Identify MoveAngle
                // by BEHAVIOUR: record each phase-1 candidate's value with W
                // held, press A (orthogonal) and keep only addresses whose float
                // changed by +/-pi/2, then repeat with S.  No offset is assumed.
                {
                    unsigned int n = (unsigned int)g_candUsed;
                    unsigned int k, keep;
                    if (n > DELTA_KEEP) n = DELTA_KEEP;
                    // The layout attempt above left every key up, so establish
                    // the W state again before recording the baseline: MoveAngle
                    // keeps its last value while idle, and comparing against that
                    // stale value is what made the first delta run find zero.
                    Step(20, "delta baseline");
                    SendKey(keys[0], 0);   // W
                    Sleep(400);
                    for (k = 0; k < n; k++)
                    {
                        float v = 0.0f;
                        if (!ReadField(g_cands[k].addr, &v, 4)) v = 0.0f;
                        g_deltaA[k] = v;
                    }
                    SendKey(keys[0], 1);
                    Sleep(150);
                    SendKey(keys[1], 0);   // A
                    Sleep(400);
                    Step(21, "delta A read");
                    keep = 0;
                    for (k = 0; k < n; k++)
                    {
                        float v = 0.0f;
                        double d;
                        if (!ReadField(g_cands[k].addr, &v, 4)) continue;
                        d = (double)v - (double)g_deltaA[k];
                        while (d > 3.14159265358979) d -= 2 * 3.14159265358979;
                        while (d < -3.14159265358979) d += 2 * 3.14159265358979;
                        if (fabs(fabs(d) - 1.57079632679490) < 0.05)
                        {
                            g_deltaAddrs[keep] = g_cands[k].addr;
                            g_deltaA[keep] = v;
                            keep++;
                        }
                    }
                    SendKey(keys[1], 1);
                    Sleep(100);
                    SendKey(keys[2], 0);   // S
                    Sleep(400);
                    {
                        Step(22, "delta S read");
                        unsigned int keep2 = 0;
                        for (k = 0; k < keep; k++)
                        {
                            float v = 0.0f;
                            double d;
                            if (!ReadField(g_deltaAddrs[k], &v, 4)) continue;
                            d = (double)v - (double)g_deltaA[k];
                            while (d > 3.14159265358979) d -= 2 * 3.14159265358979;
                            while (d < -3.14159265358979) d += 2 * 3.14159265358979;
                            if (fabs(fabs(d) - 1.57079632679490) < 0.05)
                            {
                                g_deltaAddrs[keep2] = g_deltaAddrs[k];
                                g_deltaA[keep2] = v;
                                keep2++;
                            }
                        }
                        keep = keep2;
                    }
                    SendKey(keys[2], 1);
                    ReleaseAllKeys();
                    Step(23, "delta done");
                    g_deltaN = (LONG)keep;
                    LogFmt("delta: %u phase-1 candidates, %u pass the W-A-S pi/2 test\n", n, keep);
                    for (k = 0; k < keep && k < 16; k++)
                        LogFmt("delta candidate addr=0x%llx\n", g_deltaAddrs[k]);
                    if (keep >= 1)
                    {
                        g_moveAngleAddr = g_deltaAddrs[0];
                        g_movingAddr = 0;
                        g_layoutConfirmed = 0;
                        g_steerAddrCount = (LONG)(keep > STEER_COPIES ? STEER_COPIES : keep);
                        for (k = 0; k < (unsigned int)g_steerAddrCount; k++)
                            g_steerAddrs[k] = g_deltaAddrs[k];
                        g_candidateCount = (LONG)keep;
                        g_discoverState = 2;
                        LogFmt("discover FOUND (delta) moveangle=0x%llx rva=0x%llx copies=%u\n",
                               g_moveAngleAddr,
                               g_moveAngleAddr > g_base ? g_moveAngleAddr - g_base : 0, keep);
                        // The layout dump is the input to the next derivation: which
                        // byte beside the angle is Moving, where MoveSpeed lives.
                        Step(24, "dump held");
                        SendKey((unsigned short)g_steerKey, 0);
                        Sleep(300);
                        DumpAround("held");
                        SendKey((unsigned short)g_steerKey, 1);
                        Sleep(300);
                        DumpAround("idle");
                        return;
                    }
                }
            }
            SendKey(keys[phase - 1], 1);
            Sleep(200);
        }
        ReleaseAllKeys();
        if (g_candUsed == 0)
        {
            g_discoverState = 3;
            Log("discover failed: no address took all four WASD angles "
                "(the scan assumes the four keys map to 0, pi/2, pi and 3pi/2)\n");
            return;
        }
    }

    LogCandidateDump();
    if (!g_candUsed)
    {
        g_discoverState = 3;
        Log("discover failed: no candidates left\n");
        return;
    }

    // Confirm the layout the scan claims: with a key held, a real GameInput has
    // Moving (MoveAngle-10) == 1 and MoveSpeed (MoveAngle+4) == 1.0.  Nothing is
    // written to the game unless a candidate passes this; the 2026-12-08 run that
    // skipped this check wrote through a false positive and killed the client.
    if (g_synthPhaseRva)
    {
        unsigned char before[96], during[96];
        int waited = 0;
        while (g_running && waited < 50 && ReadPhaseCell() < 5) { Sleep(100); waited++; }
        if (g_candUsed)
        {
            unsigned long long a = g_cands[0].addr;
            unsigned long long lo = (a > 48) ? a - 48 : 0;
            if (ReadBytes(lo, before, sizeof before))
            {
                waited = 0;
                while (g_running && waited < 50 && ReadPhaseCell() < 6) { Sleep(100); waited++; }
                if (ReadBytes(lo, during, sizeof during))
                    FindMovingByte(before, during, sizeof before, lo);
            }
            g_moveAngleAddr = a;
        }
    }
    else
    {
        unsigned int i;
        int best = -1;
        int bestScore = -1;
        int considered = 0;

        if (!GameHasFocus() && g_focusGuard)
        {
            FocusGameWindow();
            Sleep(200);
        }
        if (!GameHasFocus())
        {
            g_discoverState = 3;
            Log("discover failed: game lost the foreground before layout validation\n");
            return;
        }

        SendKey((unsigned short)g_steerKey, 0);
        Sleep(400);
        for (i = 0; i < g_candUsed; i++)
        {
            unsigned long long a = g_cands[i].addr;
            float angle = 0.0f, speed = 0.0f;
            unsigned int movingWord = 0;
            unsigned int movingWordRaw = 0;
            int score = 0;
            unsigned int bits;

            if (!ReadField(a, &angle, 4)) continue;
            if (!ReadField(a + g_moveSpeedOffset, &speed, 4)) continue;
            if (!ReadField(a - 10, &movingWordRaw, 4)) movingWord = 0xFFFFFFFFu;
            else movingWord = movingWordRaw;
            considered++;
            if (fabs((double)speed - 1.0) < 1e-6) score += 2;
            if ((movingWord & 0xFFu) == 1) score += 3;
            memcpy(&bits, &angle, 4);
            if (IsNonZeroAngle(bits)) score += 1;
            LogFmt("candidate %u addr=0x%llx angle=%.6f speed=%.4f moving@-10=%u score=%d\n",
                   i, a, (double)angle, (double)speed, movingWord & 0xFFu, score);
            // Where is the nearest 1.0f?  If the build inserted a field, or the
            // struct is padded differently, this says what the real MoveSpeed
            // offset would be without another live run.
            {
                unsigned char win[128];
                int k;
                if (ReadBytes(a - 64, win, sizeof win))
                {
                    for (k = 0; k + 4 <= (int)sizeof win; k += 4)
                    {
                        unsigned int w;
                        memcpy(&w, win + k, 4);
                        if (w == 0x3F800000u) LogFmt("  1.0f at %+d\n", k - 64);
                    }
                }
            }
            if (score > bestScore) { bestScore = score; best = (int)i; }
        }
        SendKey((unsigned short)g_steerKey, 1);
        ReleaseAllKeys();

        if (best >= 0 && bestScore >= 5)
        {
            g_moveAngleAddr = g_cands[best].addr;
            g_movingAddr = g_cands[best].addr - 10;
            LogFmt("discover: layout confirmed on candidate %d (score %d)\n", best, bestScore);
        }
        else
        {
            g_discoverState = 3;
            LogFmt("discover failed: %d candidates, none with Moving=1 and "
                   "MoveSpeed=1.0 (best score %d). Steering disabled; nothing written.\n",
                   considered, bestScore);
            return;
        }
    }

    ReleaseAllKeys();
    g_candidateCount = (LONG)g_candUsed;
    g_discoverState = 2;
    LogFmt("discover FOUND moveangle=0x%llx rva=0x%llx moving=0x%llx\n",
           g_moveAngleAddr,
           g_moveAngleAddr > g_base ? g_moveAngleAddr - g_base : 0,
           g_movingAddr);
    if (g_moveAngleAddr)
    {
        float angle = 0.0f, speed = 0.0f;
        unsigned int movingWord = 0xFFFFFFFFu;
        ReadF32(g_moveAngleAddr, &angle);
        ReadF32(g_moveAngleAddr + 4, &speed);
        ReadU32(g_moveAngleAddr - 10, &movingWord);
        LogFmt("discover layout angle=%.6f speed=%.3f moving@-10=0x%02x\n",
               (double)angle, (double)speed, movingWord & 0xFFu);
    }
}

// ---------------------------------------------------------------------------
//  Steering.  Command the heading for N seconds, then verify from the client's
//  own Move packets: displacement direction vs the commanded angle.  The
//  actuator is the movement integrator's own entry (a direct call); the legacy
//  MoveAngle write at the frame anchor is only used when the hook is absent.
// ---------------------------------------------------------------------------
static double g_steerStartX, g_steerStartY;

static void RunSteer(void)
{
    LARGE_INTEGER t0, t1, f;
    double elapsed;
    double dx, dy, moved;
    double actual;

    if (!g_moveAngleAddr && g_hookState != 1)
    {
        g_steerState = 3;
        Log("steer skipped: no moveangle address and no integrator hook\n");
        return;
    }

    QueryPerformanceFrequency(&f);
    g_qpf = (double)f.QuadPart;

    g_steerStartX = (double)g_playerX;
    g_steerStartY = (double)g_playerY;
    g_steerAngleLive = (float)g_steerAngle;
    InterlockedExchange64(&g_steerWrites, 0);

    LogFmt("steer start angle=%.5f rad hook=%ld addr=0x%llx moving=0x%llx seconds=%.1f\n",
           g_steerAngle, (long)g_hookState, g_moveAngleAddr, g_movingAddr, g_steerSeconds);

    if (g_hookState == 1)
    {
        // Keyboard-free: the integrator detour writes MoveAngle/Moving/MoveSpeed
        // on the client's own logic tick.  No key, no focus.
        g_runSteerAngle = (float)g_steerAngle;
        InterlockedExchange(&g_runSteerActive, 1);
        Log("steer actuator: direct drive (movement integrator hook)\n");
    }
    else
    {
        // Fallback for a run whose hook failed: the frame anchor writes the
        // discovered MoveAngle copies.  This still needs a confirmed Moving byte,
        // because without one the client's input poll overrides the angle.
        if (!g_movingAddr)
        {
            g_steerState = 3;
            Log("steer skipped: no integrator hook and no confirmed Moving byte\n");
            return;
        }
        Log("steer actuator: frame-anchor write (fallback; no hook)\n");
    }

    g_steerState = 1;
    QueryPerformanceCounter(&t0);
    for (;;)
    {
        QueryPerformanceCounter(&t1);
        elapsed = (double)(t1.QuadPart - t0.QuadPart) / g_qpf;
        if (elapsed >= g_steerSeconds) break;
        if (!g_running) break;
        Sleep(100);
    }
    g_steerState = 2;
    InterlockedExchange(&g_runSteerActive, 0);
    ReleaseAllKeys();

    dx = (double)g_playerX - g_steerStartX;
    dy = (double)g_playerY - g_steerStartY;
    moved = sqrt(dx * dx + dy * dy);
    actual = atan2(dy, dx);

    LogFmt("steer done writes=%lld moved=%.3f start=(%.2f,%.2f) end=(%.2f,%.2f) "
           "commanded=%.4f actual=%.4f\n",
           (long long)g_steerWrites, moved, g_steerStartX, g_steerStartY,
           (double)g_playerX, (double)g_playerY, g_steerAngle, actual);

    if (moved < 0.5)
    {
        g_steerState = 3;
        Log("steer VERDICT: FAIL (the character did not move; the angle write is "
            "not in the movement law's phase, or the address is not MoveAngle)\n");
    }
    else
    {
        double err = actual - g_steerAngle;
        while (err > 3.14159265358979) err -= 2 * 3.14159265358979;
        while (err < -3.14159265358979) err += 2 * 3.14159265358979;
        if (fabs(err) < 0.25)
            LogFmt("steer VERDICT: PASS (residual %.4f rad)\n", err);
        else
            LogFmt("steer VERDICT: FAIL (moved %.3f but heading residual %.4f rad; "
                   "the write is being overwritten by the input poll)\n", moved, err);
    }
}

// ---------------------------------------------------------------------------
//  Live control: a decision host writes cmdAngle/cmdSteer in the shared block.
//  This thread is only the bookkeeping half -- the actuator is the movement
//  integrator detour (IntegratorDetour), which writes GameInput.MoveAngle/
//  Moving/MoveSpeed immediately before the client's own movement law runs.
//  No key is synthesised and the window does not need the foreground.
//  It is deliberately separate from RunSteer (the one-shot validation) and only
//  runs with live=1.
// ---------------------------------------------------------------------------
static DWORD WINAPI ControlThread(LPVOID param)
{
    (void)param;
    RegisterSelfTid();
    while (g_running)
    {
        if (g_shared && g_shared->magic == SHARED_MAGIC)
        {
            if (g_shared->cmdSteer)
            {
                // Say it once, loudly, if there is no actuator: a host that sets
                // cmdSteer and sees nothing move should find the reason in the log.
                if (g_hookState != 1 && !g_warnedNoHook)
                {
                    Log("live: cmdSteer set but the movement integrator is not hooked "
                        "(hook=0 or hook failed); the command will not move the player\n");
                    g_warnedNoHook = 1;
                }
                g_steerAngleLive = g_shared->cmdAngle;
                g_steerState = 1;
                g_shared->steerAngle = g_steerAngleLive;
            }
            else if (g_steerState == 1)
            {
                g_steerState = 2;
            }
        }
        Sleep(8);
    }
    g_steerState = 0;
    return 0;
}
// ===========================================================================
//  The watchpoint: known data -> the code that touches it.
//
//  The behavioural scan names one address (MoveAngle).  Everything else about the
//  input struct -- the Moving bool, the MoveSpeed float, the offsets the movement
//  law reads -- is code knowledge, not data knowledge, so this instrument asks the
//  CPU: set a hardware data breakpoint (Dr0..Dr3) on the discovered angle field and
//  record the instruction pointer of every read and write.
//
//  A read is the movement integrator (it consumes MoveAngle once per logic tick);
//  a write is the input poll (DesktopInput.Update, once per frame).  Each hit is an
//  instruction whose displacement operand *is* the field's offset in the object, so
//  an offline disassembly of the two addresses yields the layout with no guessing
//  and no write to the game at all.
//
//  Rules encoded here:
//    * DR breakpoints are per-thread; every thread is armed, and re-armed while the
//      window is open (a new thread is not born with its parent's DRs).
//    * The resume flag (EFlags.RF) is set on the way out or the same instruction
//      would fault forever.
//    * Our own threads are never armed, and steering is off while watching: a
//      breakpoint on a field the probe itself writes would be self-inflicted noise.
// ===========================================================================
typedef struct
{
    unsigned long long rip;
    long long          hits;
    unsigned long long rax, rbx, rcx, rdx, rsi, rdi;
    unsigned long long r8, r9, r12, r13, r14, r15;
    unsigned char      code[24];
    int                codeOk;
} WatchSite;

#define WATCH_SITES 64
static WatchSite g_watchSites[WATCH_SITES];
static volatile LONG g_watchUsed = 0;
static volatile LONG g_watchActive = 0;
static volatile LONG64 g_watchTotal = 0;
static unsigned long long g_watchAddr[4];
static volatile LONG g_watchN = 0;
static unsigned long long g_watchMs = 1500;
static int  g_wantWatch = 0;
static unsigned long long g_watchExplicit = 0;
static int  g_watchPos = 0;          // also watch the first N player-position hits (find the integrator)
static unsigned long long g_objOff = 0xC0; // object base = angle - this, once the watch named the offset
static int  g_wantObjDump = 0;
static int  g_watchPosOnly = 0;
static unsigned short g_activeKey = 0;
static volatile LONG g_watchSelf = 0;          // count of armed threads in the last pass
static DWORD g_selfTids[8];
static volatile LONG g_selfTidCount = 0;

static void WatchSitePush(EXCEPTION_POINTERS* ep)
{
    CONTEXT* c = ep->ContextRecord;
    LONG n = g_watchUsed;
    LONG i;
    InterlockedIncrement64(&g_watchTotal);
    for (i = 0; i < n; i++)
    {
        if (g_watchSites[i].rip == c->Rip)
        {
            InterlockedIncrement64(&g_watchSites[i].hits);
            return;
        }
    }
    if (n >= WATCH_SITES) return;
    {
        LONG slot = InterlockedIncrement(&g_watchUsed) - 1;
        WatchSite* s;
        if (slot < 0 || slot >= WATCH_SITES) return;
        s = &g_watchSites[slot];
        ZeroMemory(s, sizeof *s);
        s->rip = c->Rip;
        s->hits = 1;
        s->rax = c->Rax; s->rbx = c->Rbx; s->rcx = c->Rcx; s->rdx = c->Rdx;
        s->rsi = c->Rsi; s->rdi = c->Rdi;
        s->r8 = c->R8; s->r9 = c->R9; s->r12 = c->R12;
        s->r13 = c->R13; s->r14 = c->R14; s->r15 = c->R15;
        s->codeOk = ReadBytes(c->Rip, s->code, sizeof s->code);
    }
}

static LONG CALLBACK ProbeVeh(EXCEPTION_POINTERS* ep)
{
    DWORD code = ep->ExceptionRecord->ExceptionCode;
    if (code == (DWORD)EXCEPTION_SINGLE_STEP && g_watchActive)
    {
        CONTEXT* c = ep->ContextRecord;
        if (c->Dr6 & 0x0F)
        {
            WatchSitePush(ep);
            c->Dr6 = 0;
            c->EFlags |= 0x10000;   // RF: do not fault on this instruction again
            return EXCEPTION_CONTINUE_EXECUTION;
        }
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

static void RegisterSelfTid(void)
{
    LONG n = g_selfTidCount;
    if (n >= 0 && n < (LONG)(sizeof g_selfTids / sizeof g_selfTids[0]))
    {
        g_selfTids[n] = GetCurrentThreadId();
        InterlockedIncrement(&g_selfTidCount);
    }
}

static int IsSelfTid(DWORD tid)
{
    LONG i, n = g_selfTidCount;
    for (i = 0; i < n; i++)
        if (g_selfTids[i] == tid) return 1;
    return 0;
}

// Arm one thread.  `slot->armed` is the DR slot index, so the caller can tell which
// address was hit from Dr6 -- but the *instruction* is what we log, and the offline
// disassembly of it names the offset, so the slot mapping is only a cross-check.
static void ArmThread(DWORD tid)
{
    HANDLE th;
    CONTEXT ctx;
    if (tid == GetCurrentThreadId()) return;
    if (IsSelfTid(tid)) return;
    th = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_SET_CONTEXT,
                    FALSE, tid);
    if (!th) return;
    if (SuspendThread(th) == (DWORD)-1) { CloseHandle(th); return; }
    ZeroMemory(&ctx, sizeof ctx);
    ctx.ContextFlags = CONTEXT_DEBUG_REGISTERS;
    if (GetThreadContext(th, &ctx))
    {
        DWORD dr7 = 0x00000001u | (0xFu << 16);    // L0, RW0=RW, LEN0=4
        LONG n = g_watchN;
        ctx.Dr0 = g_watchAddr[0];
        ctx.Dr1 = (n > 1) ? g_watchAddr[1] : 0;
        ctx.Dr2 = (n > 2) ? g_watchAddr[2] : 0;
        ctx.Dr3 = (n > 3) ? g_watchAddr[3] : 0;
        if (n > 1) dr7 |= 0x00000004u | (0xFu << 20);
        if (n > 2) dr7 |= 0x00000010u | (0xFu << 24);
        if (n > 3) dr7 |= 0x00000040u | (0xFu << 28);
        ctx.Dr7 = dr7;
        ctx.Dr6 = 0;
        if (SetThreadContext(th, &ctx)) InterlockedIncrement(&g_watchSelf);
    }
    ResumeThread(th);
    CloseHandle(th);
}

static void ArmAllThreads(void)
{
    HANDLE snap;
    THREADENTRY32 te;
    InterlockedExchange(&g_watchSelf, 0);
    snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE) return;
    te.dwSize = sizeof te;
    if (Thread32First(snap, &te))
    {
        do
        {
            if (te.dwSize >= FIELD_OFFSET(THREADENTRY32, th32OwnerProcessID) + sizeof te.th32OwnerProcessID &&
                te.th32OwnerProcessID == GetCurrentProcessId())
                ArmThread(te.th32ThreadID);
        } while (Thread32Next(snap, &te));
    }
    CloseHandle(snap);
}

static void DisarmAllThreads(void)
{
    HANDLE snap;
    THREADENTRY32 te;
    snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE) return;
    te.dwSize = sizeof te;
    if (Thread32First(snap, &te))
    {
        do
        {
            HANDLE th;
            CONTEXT ctx;
            if (te.th32OwnerProcessID != GetCurrentProcessId()) continue;
            if (te.th32ThreadID == GetCurrentThreadId()) continue;
            if (IsSelfTid(te.th32ThreadID)) continue;
            th = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_SET_CONTEXT,
                            FALSE, te.th32ThreadID);
            if (!th) continue;
            if (SuspendThread(th) != (DWORD)-1)
            {
                ZeroMemory(&ctx, sizeof ctx);
                ctx.ContextFlags = CONTEXT_DEBUG_REGISTERS;
                if (GetThreadContext(th, &ctx))
                {
                    ctx.Dr0 = ctx.Dr1 = ctx.Dr2 = ctx.Dr3 = 0;
                    ctx.Dr6 = 0;
                    ctx.Dr7 = 0;
                    SetThreadContext(th, &ctx);
                }
                ResumeThread(th);
            }
            CloseHandle(th);
        } while (Thread32Next(snap, &te));
    }
    CloseHandle(snap);
}

// The object the input field belongs to, dumped from its start.  The watchpoint
// named the field's offset inside the object (an operand displacement), so the base
// is `angle - offset` -- but the object is only there for as long as no collection
// moves it, which is why this dump happens *now*, live, and not in a later process.
static void DumpObject(const char* tag)
{
    unsigned long long a = (g_steerAddrCount > 0) ? g_steerAddrs[0] : g_moveAngleAddr;
    unsigned long long base = a - g_objOff;
    unsigned char buf[0x160];
    char hex[3 * 64 + 1];
    unsigned int off;

    if (!a) return;
    if (!ReadBytes(base, buf, sizeof buf))
    {
        LogFmt("objdump %s base=0x%llx unreadable\n", tag, base);
        return;
    }
    LogFmt("objdump %s base=0x%llx angleoff=0x%llx size=0x%x\n",
           tag, base, g_objOff, (unsigned)sizeof buf);
    for (off = 0; off + 64 <= sizeof buf; off += 64)
    {
        Hex(hex, sizeof hex, buf + off, 64);
        LogFmt("objhex %s +0x%03x %s\n", tag, off, hex);
    }
    for (off = 0; off + 4 <= sizeof buf; off += 4)
    {
        unsigned int u;
        float f;
        memcpy(&u, buf + off, 4);
        if (!u) continue;
        memcpy(&f, buf + off, 4);
        LogFmt("objdw %s +0x%03x u=0x%08x i=%d f=%.7g\n", tag, off, u, (int)u, (double)f);
    }
}

// Walls are the common false negative in every movement test here: a key held while
// the character is against a wall produces Moving=1 on every frame and zero
// displacement, which looks exactly like a broken actuator.  So try all four
// cardinal directions and keep the first that actually moves the character -- the
// displacement is read from the client's own Move packets, not from our write.
static void PickMovingKey(void)
{
    static const unsigned short keys[4] = { 'W', 'A', 'S', 'D' };
    int i;
    g_activeKey = 0;
    for (i = 0; i < 4; i++)
    {
        double x0 = (double)g_playerX;
        double y0 = (double)g_playerY;
        double dx, dy;
        SendKey(keys[i], 0);
        Sleep(700);
        SendKey(keys[i], 1);
        dx = (double)g_playerX - x0;
        dy = (double)g_playerY - y0;
        LogFmt("watch key %c moved (%.3f, %.3f) |d|=%.3f\n",
               (char)keys[i], dx, dy, sqrt(dx * dx + dy * dy));
        if (dx * dx + dy * dy > 0.09)
        {
            g_activeKey = keys[i];
            return;
        }
        Sleep(150);
    }
    Log("watch: no cardinal direction moved the character (a wall on all four?); "
        "holding W anyway\n");
}

static void RunWatch(void)
{
    LARGE_INTEGER t0, t1, freq;
    LONG i;
    int rearm = 0;

    if (!g_moveAngleAddr) { Log("watch skipped: no moveangle address\n"); return; }
    EnsureFocus();
    g_steerState = 0;                       // never write while watching
    g_watchN = 0;
    if (g_watchExplicit)
    {
        g_watchAddr[0] = g_watchExplicit;
        g_watchN = 1;
    }
    else
    {
        LONG n = g_steerAddrCount > 0 ? g_steerAddrCount : 1;
        for (i = 0; i < n && g_watchN < 4; i++)
        {
            unsigned long long a = (g_steerAddrCount > 0) ? g_steerAddrs[i] : g_moveAngleAddr;
            LONG k;
            int dup = 0;
            for (k = 0; k < g_watchN; k++)
                if (g_watchAddr[k] == a) dup = 1;
            if (!dup) g_watchAddr[g_watchN++] = a;
        }
    }
    if (g_watchPosOnly)
    {
        LONG want = g_watchPos > 0 ? g_watchPos : 3;
        LONG k;
        g_watchN = 0;
        for (k = 0; k < want && k < (LONG)g_pairHits && g_watchN < 4; k++)
        {
            g_watchAddr[g_watchN++] = g_pairAddrs[k];
            LogFmt("watch position-only addr=0x%llx\n", g_pairAddrs[k]);
        }
    }
    else if (g_watchPos > 0)
    {
        LONG k;
        for (k = 0; k < g_watchPos && k < (LONG)g_pairHits && g_watchN < 4; k++)
        {
            LONG m;
            int dup = 0;
            for (m = 0; m < g_watchN; m++)
                if (g_watchAddr[m] == g_pairAddrs[k]) dup = 1;
            if (!dup)
            {
                g_watchAddr[g_watchN++] = g_pairAddrs[k];
                LogFmt("watch position addr=0x%llx\n", g_pairAddrs[k]);
            }
        }
    }
    if (g_watchN <= 0) { Log("watch skipped: no addresses\n"); return; }

    for (i = 0; i < WATCH_SITES; i++) ZeroMemory(&g_watchSites[i], sizeof g_watchSites[i]);
    g_watchUsed = 0;
    g_watchTotal = 0;
    // Hold a movement key: then the poll writes the field every frame and the
    // integrator reads it every logic tick, so one window catches both.
    PickMovingKey();
    if (!g_activeKey) g_activeKey = (unsigned short)g_steerKey;
    SendKey(g_activeKey, 0);
    Sleep(250);
    if (g_wantObjDump) DumpObject("held");
    InterlockedExchange(&g_watchActive, 1);

    LogFmt("watch start: %ld address(es) for %llu ms\n", (long)g_watchN, g_watchMs);
    for (i = 0; i < g_watchN; i++)
        LogFmt("watch addr slot=%ld 0x%llx\n", i, g_watchAddr[i]);

    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&t0);
    for (;;)
    {
        QueryPerformanceCounter(&t1);
        if ((double)(t1.QuadPart - t0.QuadPart) * 1000.0 / (double)freq.QuadPart >= (double)g_watchMs)
            break;
        if (!g_running) break;
        ArmAllThreads();
        Sleep(120);
    }
    InterlockedExchange(&g_watchActive, 0);
    DisarmAllThreads();
    SendKey(g_activeKey, 1);
    ReleaseAllKeys();
    Sleep(250);
    if (g_wantObjDump) DumpObject("idle");
    (void)rearm;
    LogFmt("watch done: %lld hit(s), %ld distinct site(s), %ld thread-arms last pass\n",
           (long long)g_watchTotal, (long)g_watchUsed, (long)g_watchSelf);

    for (i = 0; i < g_watchUsed && i < WATCH_SITES; i++)
    {
        WatchSite* s = &g_watchSites[i];
        char hex[3 * 24 + 1];
        hex[0] = 0;
        if (s->codeOk) Hex(hex, sizeof hex, s->code, sizeof s->code);
        LogFmt("watch site addr=0x%llx hits=%lld code=%s\n",
               s->rip, (long long)s->hits, hex);
        LogFmt("watch regs addr=0x%llx rax=0x%llx rbx=0x%llx rcx=0x%llx rdx=0x%llx "
               "rsi=0x%llx rdi=0x%llx r8=0x%llx r9=0x%llx r12=0x%llx r13=0x%llx "
               "r14=0x%llx r15=0x%llx\n",
               s->rip, s->rax, s->rbx, s->rcx, s->rdx, s->rsi, s->rdi,
               s->r8, s->r9, s->r12, s->r13, s->r14, s->r15);
    }
}

// ===========================================================================
//  The direct call: invoking the client's own movement function.
//
//  The watchpoint on the player position named one function that runs once per
//  logic tick and both reads and writes the player position -- the movement
//  integrator (RVA 0x45b350 on 5.9.0, 3608 bytes, 693 instructions).  Its
//  prologue is `mov rbx,rcx` (this == World* in rcx) and it reaches the input
//  struct through two fixed hops:
//
//      World + 0x278            -> GameScene
//      GameScene + 0x2D0        -> GameInput
//      GameInput + 0x170        -> MoveSpeed  (float)
//      GameInput + 0x17B        -> Moving     (bool)
//      GameInput + 0x184        -> MoveAngle  (float)
//      World + 0x3E8            -> Player, position at +0x14C/+0x150
//
//  Those offsets are read out of the disassembly of that function (the exact
//  instructions are `movss xmm0,[rdx+8B8h]`-style operands at 0045b4d8..0045b52b
//  and the position store at 0045bb78), not guessed from the 5.8.2 layout -- the
//  5.8.2 layout did NOT transfer.
//
//  Two capabilities, and they answer two different questions:
//
//    drive  -- at the integrator's entry, write MoveAngle/Moving/MoveSpeed for the
//              commanded heading and let the client's own call run.  This is
//              keyboard-free and focus-free steering: no SendInput anywhere, and
//              the movement itself is still the client's, on the client's thread.
//
//    call   -- no per-tick write at all.  The frame anchor sets the input, invokes
//              the integrator *itself* (through the trampoline) with a chosen dt,
//              then clears Moving.  Any displacement in that window is produced by
//              that call, not by the client's tick -- the proof that the function
//              can be called directly.
// ===========================================================================


// The steady-state writes, for the GameInput fields the integrator detour sets every
// tick.  The object was just resolved from the measured two-hop chain, and a word that
// turns out to be unwritable is caught by SEH -- so the three VirtualQuery calls per
// tick a checked write would cost are pure overhead here (they were ~8 checked
// reads/writes per tick, i.e. the walk's own floor).  The write is the only place the
// probe touches the game, so the SEH arm is what keeps a moved field from faulting the
// client; nothing needs the pre-check.
static int WriteFastFloat(unsigned long long addr, float v)
{
    __try { *(volatile float*)addr = v; return 1; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return 0; }
}

static int WriteFastByte(unsigned long long addr, unsigned char v)
{
    __try { *(volatile unsigned char*)addr = v; return 1; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return 0; }
}

// World -> GameScene -> GameInput, both hops read (never assumed dereferenceable).
// The World came from the integrator's own argument, and the two offsets are measured
// per build, so the steady-state form is the SEH-only read; a hop that stops resolving
// is refused by the null/zero check or by the fault, exactly as before.
static unsigned long long ResolveGameInput(unsigned long long world)
{
    unsigned long long scene = 0, input = 0;
    if (!world) return 0;
    if (!ReadFast(world + g_sceneOff, &scene, 8) || !scene) return 0;
    if (!ReadFast(scene + g_inputOff, &input, 8) || !input) return 0;
    return input;
}

// The whole point: the fields the movement law reads, written where only the
// client's own tick can read them -- no key, no focus, no synthetic input.
static void WriteInput(unsigned long long gameInput, float angle, int moving, float speed)
{
    if (!gameInput) return;
    if (WriteFastFloat(gameInput + g_angleOff, angle)) g_lastAngle = angle;
    if (WriteFastFloat(gameInput + g_speedOff, speed)) g_lastSpeed = speed;
    if (WriteFastByte(gameInput + g_movingOff, moving ? 1 : 0)) g_lastMoving = moving ? 1 : 0;
}

static void IntegratorDetour(void* world, float logicDt, float frameDt)
{
    InterlockedIncrement64(&g_hookHits);
    // The World is refreshed on every tick, not latched once: a zone change hands
    // the integrator a NEW World and frees the old one.  Debounced over two ticks
    // so a call site that alternates two pointers cannot reset the walk per frame.
    {
        unsigned long long w = (unsigned long long)world;
        if (w == 0 || w == g_worldPtr)
        {
            g_pmWorldCand = 0;
            g_pmWorldCandHits = 0;
        }
        else if (g_worldPtr == 0)
        {
            // First sighting: latch it at once, there is nothing to distrust yet.
            PmWorldChanged(w);
            g_pmWorldCand = 0;
            g_pmWorldCandHits = 0;
        }
        else if (w == g_pmWorldCand)
        {
            if (++g_pmWorldCandHits >= 2)
            {
                PmWorldChanged(w);
                g_pmWorldCand = 0;
                g_pmWorldCandHits = 0;
            }
        }
        else
        {
            g_pmWorldCand = w;
            g_pmWorldCandHits = 1;
        }
    }
    if (world)
    {
        // Resolve the input object on every tick, not only while driving: call
        // mode needs it before the first drive, and re-resolving is also the
        // correct answer if a collection ever moves the world.
        unsigned long long gi = ResolveGameInput((unsigned long long)world);
        if (gi) g_gameInputPtr = gi;

        // ---- auto-aim and the attack actuator --------------------------------
        // Both writes happen HERE, at the integrator's entry, and the client's own
        // call then reads them later in the same World.Update:
        //   * `AimbotSystem.UpdateTarget` (which reads `Player.AimAssist`) runs
        //     BEFORE this integrator, so the aim write widens the cone the next
        //     frame actually selects with -- one tick of latency, measured.
        //   * `GameInput.Shooting` is read INSIDE this function, at 0x45bcdf,
        //     after the entry: the write is therefore in front of the read.
        // `World+0x3E8` is the Player; a zone change replaces both objects, so the
        // pointer is re-read every tick rather than latched.
        {
            unsigned long long player = 0;
            if (world && ReadFast((unsigned long long)world + g_playerOff, &player, 8) && player)
                g_playerPtr = player;

            if (g_wantAim && g_aimState != 2)
            {
                if (!g_aimAssistOff)
                {
                    g_aimState = 2;
                    Log("aim: refused -- aimassistoff=0 (the Player.AimAssist offset is not set)\n");
                }
                else if (player)
                {
                    float cur = 0.0f;
                    if (ReadFast(player + g_aimAssistOff, &cur, 4))
                    {
                        g_aimReadback = cur;
                        if (cur == g_aimAssistValue)
                        {
                            // Held from an earlier tick: the field is ours, not a bad read.
                            g_aimState = 1;
                            g_aimValueSeen = cur;
                        }
                        // A wrong offset is the one way this feature can hurt: it would
                        // write 100 over an unrelated float.  AimAssist is a sum of small
                        // gear values, so anything outside [-0.001, 20] is refused and
                        // named rather than written through.
                        else if (!(cur >= -0.001f && cur <= 20.0f))
                        {
                            g_aimState = 2;
                            if (!g_aimRefusedLogged)
                            {
                                g_aimRefusedLogged = 1;
                                LogFmt("aim: REFUSED -- Player+0x%llx read %.4f, which is not a "
                                       "plausible AimAssist; nothing was written\n",
                                       g_aimAssistOff, (double)cur);
                            }
                        }
                        else
                        {
                            if (WriteFastFloat(player + g_aimAssistOff, g_aimAssistValue))
                            {
                                InterlockedIncrement64(&g_aimWrites);
                                g_aimValueSeen = g_aimAssistValue;
                                g_aimState = 1;
                                if (!g_aimLogged)
                                {
                                    g_aimLogged = 1;
                                    LogFmt("aim: Player.AimAssist (+0x%llx) was %.4f, wrote %.1f "
                                           "-- the client's cone is min(AimAssist*pi/20, pi), so this "
                                           "is a full circle and FindTarget does the selection\n",
                                           g_aimAssistOff, (double)cur, (double)g_aimAssistValue);
                                }
                            }
                        }
                        // The shipped selection's own answer: AimbotSystem's current
                        // target. It is the witness that a target was CHOSEN, not just
                        // that the method was entered.  `statics` is the type's static
                        // block, `+0x10` the current Enemy* (the probe never dereferences
                        // the enemy itself here).
                        {
                            unsigned long long statics = 0, target = 0;
                            if (g_base && g_aimTargetRva &&
                                ReadFast(g_base + g_aimTargetRva, &statics, 8) &&
                                statics && !(statics & 7) && statics > 0x10000 &&
                                ReadFast(statics + g_aimTargetOff, &target, 8))
                            {
                                if (target && ((target & 7) || target < 0x10000)) target = 0;
                                g_aimTarget = target;
                                if (target && !g_targetLogged)
                                {
                                    g_targetLogged = 1;
                                    LogFmt("aim: the client's own AimbotSystem selected a target at "
                                           "0x%llx -- the shipped selection ran and found one\n",
                                           target);
                                }
                            }
                        }
                    }
                }
            }

            if (g_wantFire && gi && g_shootingOff)
            {
                unsigned char sh = 0;
                if (ReadFast(gi + g_shootingOff, &sh, 1)) g_shootingIn = (LONG)sh;
                // The client clears this byte on every frame it reports unfocused
                // (`DesktopInput.Update`), which is why auto-fire alone stops on an
                // alt-tab. It is written every tick, unconditionally, because the
                // focused poll may clear it too on a frame with no mouse button.
                if (WriteFastByte(gi + g_shootingOff, 1))
                {
                    InterlockedIncrement64(&g_fireWrites);
                    g_fireState = 1;
                    if (!g_fireLogged)
                    {
                        g_fireLogged = 1;
                        LogFmt("fire: GameInput.Shooting (+0x%llx) held true at the integrator "
                               "entry (it was %d); the client's own attack path reads it later "
                               "in the same call\n",
                               g_shootingOff, (int)g_shootingIn);
                    }
                }
            }
        }
        if (!gi)
        {
            // No input object this tick: the last reading is not evidence of the player's
            // input now. A stale `valid` would let the host obey a heading from before the
            // world changed.
            g_inputValid = 0;
            if (g_shared) g_shared->inputValid = 0;
        }
        if (gi)
        {
            // THE PLAYER'S OWN INPUT, READ BEFORE THIS PROBE WRITES ANYTHING. This is the
            // AOT replacement for `DodgeAdapter`'s `GameInput.MoveAngle`/`Moving` read: the
            // client's input poll has already run this tick, and the command below has not
            // been written yet, so the values are the player's. `inputValid` says the read
            // resolved; the host must not turn a failed read into a heading of zero.
            {
                float inAngle = 0.0f;
                float inSpeed = 0.0f;
                unsigned char inMoving = 0;
                int ok = ReadFast(gi + g_angleOff, &inAngle, 4)
                      && ReadFast(gi + g_movingOff, &inMoving, 1);
                if (ok) { if (!ReadFast(gi + g_speedOff, &inSpeed, 4)) inSpeed = 0.0f; }
                g_inputAngle = inAngle;
                g_inputMoving = (int)inMoving;
                g_inputSpeed = inSpeed;
                g_inputValid = ok ? 1 : 0;
                if (g_shared)
                {
                    g_shared->inputAngle = inAngle;
                    g_shared->inputMoving = (int)inMoving;
                    g_shared->inputSpeed = inSpeed;
                    g_shared->inputValid = ok ? 1 : 0;
                }
                if (ok && !g_inputLogged)
                {
                    g_inputLogged = 1;
                    LogFmt("input read angle=%.5f moving=%d speed=%.4f "
                           "(MoveAngle=+0x%llx Moving=+0x%llx MoveSpeed=+0x%llx)\n",
                           (double)inAngle, (int)inMoving, (double)inSpeed,
                           g_angleOff, g_movingOff, g_speedOff);
                }
            }
            // Two requesters, one actuator: a live host's cmdSteer, or the
            // one-shot steer=1 validation.  Both are keyboard-free.
            float angle = 0.0f;
            float scale = 1.0f;
            int moving = 1;
            int drive = 0;
            if (g_shared && g_shared->cmdSteer)
            {
                angle = g_shared->cmdAngle;
                // The solver's `SpeedScale` (0.35 / 0.7 / 1.0) is `MoveSpeed`'s multiplier --
                // the managed pilot wrote it there and `DodgeAdapter.UpdateSpeed` divided by
                // it to recover the real speed. A scale at or below the floor is the solver's
                // `stand` (`DodgeCommand.Stop`): the managed pilot CLEARED the input, because
                // leaving the player's own heading in place is walking on, not standing still.
                scale = g_shared->cmdScale;
                if (scale > 1.0f) scale = 1.0f;
                if (!(scale > 0.05f))
                {
                    moving = 0;     // the stop: not moving, whatever the heading says
                    scale = 1.0f;
                }
                drive = 1;
            }
            else if (g_runSteerActive)
            {
                angle = g_runSteerAngle;
                drive = 1;
            }
            if (drive)
            {
                WriteInput(gi, angle, moving, scale);
                g_steerAngleLive = angle;
                g_steerState = 1;
                InterlockedIncrement64(&g_steerWrites);
                InterlockedIncrement64(&g_driveWrites);
            }
        }
    }
    if (g_integratorOrig) g_integratorOrig(world, logicDt, frameDt);

    // The client's own answer, read AFTER its call: it consumed `Shooting` and
    // wrote `Player.Attacking`, which is what actually starts the attack path.
    // The reading is the fire actuator's witness; a held byte that never becomes
    // `Attacking` means the client's own gates (dead, knocked up, cutscene) refused
    // it, and that is a different fact from the write failing.
    if ((g_wantFire || g_wantAim) && g_playerPtr)
    {
        unsigned char attacking = 0;
        if (ReadFast(g_playerPtr + g_attackingOff, &attacking, 1))
        {
            LONG prev = g_attackingOut;
            g_attackingOut = (LONG)attacking;
            if (g_wantFire && attacking && prev != 1 && !g_attackLogged)
            {
                g_attackLogged = 1;
                LogFmt("fire: the client's own Player.Attacking (+0x%llx) became 1 after it read "
                       "the held Shooting -- the attack path is running\n", g_attackingOff);
            }
        }
    }

    // The memory walk runs here, on the client's own logic tick, because this is
    // the one anchor that always runs in a world and always has `World*` in hand.
    // The frame site is the fallback for a run whose integrator hook failed; the
    // guard keeps a tick from being walked twice when both are live.
    if (g_hookState == 1)
    {
        ProjMemFrame();
    }
}

// Called at the frame anchor.  While cmdCall is positive, one explicit integrator
// call per frame: Moving is set only for the duration of our call, so the client's
// own tick (which runs later in the frame) reads Moving=0 and does not move.
static void DirectCallsFromFrame(void)
{
    LONG64 remaining;
    if (!g_shared) return;
    remaining = g_shared->cmdCall;
    if (remaining <= 0) return;
    if (!g_worldPtr || !g_gameInputPtr || !g_integratorOrig) return;
    {
        unsigned long long gi = g_gameInputPtr;
        WriteInput(gi, g_shared->cmdAngle, 1, 1.0f);
        g_integratorOrig((void*)g_worldPtr, g_callDt, g_callDt);
        WriteInput(gi, g_shared->cmdAngle, 0, 1.0f);
        InterlockedDecrement64(&g_shared->cmdCall);
        InterlockedIncrement64(&g_callCount);
    }
}

static void InstallIntegratorHook(void)
{
    MH_STATUS st;
    if (!g_wantHook) return;
    if (!g_base) { g_hookState = 2; Log("hook skipped: no module base\n"); return; }
    st = MH_Initialize();
    if (st != MH_OK && st != MH_ERROR_ALREADY_INITIALIZED)
    {
        g_hookState = 2;
        LogFmt("hook: MH_Initialize failed %d\n", (int)st);
        return;
    }
    st = MH_CreateHook((LPVOID)(g_base + g_hookRva), (LPVOID)&IntegratorDetour,
                       (LPVOID*)&g_integratorOrig);
    if (st != MH_OK)
    {
        g_hookState = 2;
        LogFmt("hook: MH_CreateHook(0x%llx) failed %d\n", g_hookRva, (int)st);
        return;
    }
    st = MH_EnableHook((LPVOID)(g_base + g_hookRva));
    if (st != MH_OK)
    {
        g_hookState = 2;
        LogFmt("hook: MH_EnableHook failed %d\n", (int)st);
        return;
    }
    g_hookState = 1;
    LogFmt("hook: integrator 0x%llx hooked, trampoline=0x%llx\n",
           g_hookRva, (unsigned long long)g_integratorOrig);
}

static DWORD WINAPI DiscoveryThread(LPVOID param)
{
    (void)param;
    RegisterSelfTid();
    Sleep((DWORD)g_discoverDelayMs);
    if (!g_running) return 0;
    RunDiscovery();
    if (g_wantWatch && g_moveAngleAddr && g_running) RunWatch();
    if (g_wantSteer && !g_wantLive && g_running) RunSteer();
    return 0;
}

// ---------------------------------------------------------------------------
//  Writer thread: drain the rings, snapshot, then drive discovery/steering.
// ---------------------------------------------------------------------------
static DWORD WINAPI WriterThread(LPVOID param)
{
    LARGE_INTEGER now, freq;
    unsigned long long started, last;
    char header[1024];

    (void)param;
    RegisterSelfTid();
    QueryPerformanceFrequency(&freq);
    g_qpf = (double)freq.QuadPart;

    g_main = GetModuleHandleA(NULL);
    g_base = (unsigned long long)g_main;
    {
        // The MethodTable plausibility bound needs the image's own size, not a guess.
        MODULEINFO mi;
        if (g_main && GetModuleInformation(GetCurrentProcess(), g_main, &mi, sizeof mi))
        {
            g_imageSize = (unsigned long long)mi.SizeOfImage;
        }
    }

    HookModuleIat(g_main);
    InstallIntegratorHook();

    _snprintf_s(header, sizeof header, _TRUNCATE,
                "drelay state probe\n"
                "  pid=%lu base=0x%llx clock=%.0f Hz\n"
                "  frame=0x%llx frame2=0x%llx fnsize=%llu capture=%d dump=%d hexbytes=%u\n"
                "  anchors: qpc=%s send=%s recv=%s wsasend=%s wsarecv=%s\n"
                "  discover=%d steer=%d steerangle=%.5f steerseconds=%.1f watch=%d watchms=%llu live=%d focusguard=%d spawnlog=%d hitlog=%d\n"
                "  window=%.1fs limit=%llus\n\n",
                (unsigned long)GetCurrentProcessId(), g_base, g_qpf,
                g_frameRva, g_frameRva2, g_frameFnSize, g_captureWire, g_dumpWire,
                g_hexBytes,
                g_anchors[A_QPC].slot ? "yes" : "NO",
                g_anchors[A_SEND].slot ? "yes" : "NO",
                g_anchors[A_RECV].slot ? "yes" : "NO",
                g_anchors[A_WSASEND].slot ? "yes" : "NO",
                g_anchors[A_WSARECV].slot ? "yes" : "NO",
                g_wantDiscover, g_wantSteer, g_steerAngle, g_steerSeconds,
                g_wantWatch, g_watchMs,
                g_wantLive, g_focusGuard, g_logSpawns, g_logHits,
                (double)g_windowMs / 1000.0, g_seconds);
    Log(header);

    if (g_wantAim || g_wantFire)
    {
        _snprintf_s(header, sizeof header, _TRUNCATE,
                    "  aim=%d aimassistoff=0x%llx aimassistval=%.2f aimtargetrva=0x%llx\n"
                    "  fire=%d shootingoff=0x%llx attackingoff=0x%llx\n",
                    g_wantAim, g_aimAssistOff, (double)g_aimAssistValue, g_aimTargetRva,
                    g_wantFire, g_shootingOff, g_attackingOff);
        Log(header);
    }

    if (g_shared)
    {
        g_shared->magic = SHARED_MAGIC;
        g_shared->version = 1;
        g_shared->pid = (unsigned int)GetCurrentProcessId();
        g_shared->discoverState = 0;
        _snprintf_s(g_shared->note, sizeof g_shared->note, _TRUNCATE, "started");
    }

    QueryPerformanceCounter(&now);
    started = (unsigned long long)now.QuadPart;
    last = started;

    if (g_wantDiscover)
    {
        HANDLE d = CreateThread(NULL, 0, DiscoveryThread, NULL, 0, NULL);
        if (d) SetThreadPriority(d, THREAD_PRIORITY_NORMAL);
    }

    for (;;)
    {
        double elapsed, interval;
        Sleep((DWORD)g_windowMs);
        QueryPerformanceCounter(&now);
        elapsed = ((double)((unsigned long long)now.QuadPart - started)) / g_qpf;
        interval = ((double)((unsigned long long)now.QuadPart - last)) / g_qpf;
        last = (unsigned long long)now.QuadPart;

        if (g_captureWire)
        {
            DrainRing(&g_send, "S");
            DrainRing(&g_recv, "R");
        }
        Snapshot(elapsed, interval);
        Publish();

        // Stall watchdog: a discovery whose step stops changing names itself.
        {
            static LONG lastStep = -1;
            static int stalledWindows = 0;
            LONG s = g_discoverStep;
            if (g_discoverState == 1 && s == lastStep)
            {
                if (++stalledWindows >= 3)
                {
                    LogFmt("discover STALLED at step %ld reading=0x%llx copies=%ld\n",
                           s, g_readingAddr, (long)g_candidateCount);
                    stalledWindows = 0;
                }
            }
            else stalledWindows = 0;
            lastStep = s;
        }

        if (g_seconds && elapsed >= (double)g_seconds) break;
        if (!g_running) break;
    }

    if (g_captureWire)
    {
        DrainRing(&g_send, "S");
        DrainRing(&g_recv, "R");
    }
    Publish();
    UnhookAll();
    Log("== state probe finished, every slot restored ==\n");
    g_running = 0;
    InterlockedExchange(&g_done, 1);
    return 0;
}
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

static double CfgDouble(const char* ini, const char* key, const char* env, double def)
{
    char v[64];
    CfgStr(ini, key, env, v, sizeof v, "");
    if (!v[0]) return def;
    return atof(v);
}

static void Start(void)
{
    char dir[MAX_PATH];
    char ini[MAX_PATH + 32];
    char path[MAX_PATH * 2];

    g_anchors[A_QPC].replacement     = (void*)&State_Qpc;
    g_anchors[A_SEND].replacement    = (void*)&State_Send;
    g_anchors[A_RECV].replacement    = (void*)&State_Recv;
    g_anchors[A_WSASEND].replacement = (void*)&State_WSASend;
    g_anchors[A_WSARECV].replacement = (void*)&State_WSARecv;

    if (!DllDirectory(dir, sizeof dir)) return;
    _snprintf_s(ini, sizeof ini, _TRUNCATE, "%sdrelay-state.ini", dir);

    path[0] = 0;
    if (GetEnvironmentVariableA("DRELAY_STATE_LOG", path, sizeof path) == 0 ||
        path[0] == '\0')
    {
        if (!IniGet(ini, "log", path, sizeof path) || path[0] == '\0')
            _snprintf_s(path, sizeof path, _TRUNCATE, "%sdrelay-state.log", dir);
    }
    g_log = CreateFileA(path, GENERIC_WRITE, FILE_SHARE_READ, NULL,
                        CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (g_log == INVALID_HANDLE_VALUE) return;

    g_frameRva       = CfgU64(ini, "frameriva", "DRELAY_STATE_FRAMERIVA", 0x2c60e5);
    g_frameRva2      = CfgU64(ini, "frameriva2", "DRELAY_STATE_FRAMERIVA2", 0);
    g_frameFnSize    = CfgU64(ini, "framefnsize", "DRELAY_STATE_FRAMEFNSIZE", 0);
    g_windowMs       = CfgU64(ini, "window", "DRELAY_STATE_WINDOW", 2) * 1000;
    if (g_windowMs < 200) g_windowMs = 200;
    g_seconds        = CfgU64(ini, "seconds", "DRELAY_STATE_SECONDS", 0);
    g_captureWire    = (int)CfgU64(ini, "capture", "DRELAY_STATE_CAPTURE", 1);
    g_dumpWire       = (int)CfgU64(ini, "dumpwire", "DRELAY_STATE_DUMPWIRE", 1);
    g_dumpLimit      = (long long)CfgU64(ini, "dumpwirelimit", "DRELAY_STATE_DUMPWIRELIMIT", 40000);
    g_hexBytes       = (unsigned int)CfgU64(ini, "hexbytes", "DRELAY_STATE_HEXBYTES", 96);
    g_wantDiscover   = (int)CfgU64(ini, "discover", "DRELAY_STATE_DISCOVER", 0);
    g_wantSteer      = (int)CfgU64(ini, "steer", "DRELAY_STATE_STEER", 0);
    g_wantLive       = (int)CfgU64(ini, "live", "DRELAY_STATE_LIVE", 0);
    g_wantWatch      = (int)CfgU64(ini, "watch", "DRELAY_STATE_WATCH", 0);
    g_watchMs        = CfgU64(ini, "watchms", "DRELAY_STATE_WATCHMS", 1500);
    g_watchExplicit  = CfgU64(ini, "watchaddr", "DRELAY_STATE_WATCHADDR", 0);
    g_watchPos       = (int)CfgU64(ini, "watchpos", "DRELAY_STATE_WATCHPOS", 0);
    g_objOff         = CfgU64(ini, "objoff", "DRELAY_STATE_OBJOFF", 0xC0);
    g_wantObjDump    = (int)CfgU64(ini, "objdump", "DRELAY_STATE_OBJDUMP", 0);
    g_watchPosOnly   = (int)CfgU64(ini, "watchposonly", "DRELAY_STATE_WATCHPOSONLY", 0);
    g_wantHook       = (int)CfgU64(ini, "hook", "DRELAY_STATE_HOOK", 0);
    g_hookRva        = CfgU64(ini, "hookrva", "DRELAY_STATE_HOOKRVA", 0x45b350);
    g_sceneOff       = CfgU64(ini, "sceneoff", "DRELAY_STATE_SCENEOFF", 0x278);
    g_inputOff       = CfgU64(ini, "inputoff", "DRELAY_STATE_INPUTOFF", 0x2D0);
    g_angleOff       = CfgU64(ini, "angleoff", "DRELAY_STATE_ANGLEOFF", 0x184);
    g_movingOff      = CfgU64(ini, "movingoff", "DRELAY_STATE_MOVINGOFF", 0x17B);
    g_speedOff       = CfgU64(ini, "speedoff", "DRELAY_STATE_SPEEDOFF", 0x170);
    g_playerOff      = CfgU64(ini, "playeroff", "DRELAY_STATE_PLAYEROFF", 0x3E8);
    g_posXOff        = CfgU64(ini, "posxoff", "DRELAY_STATE_POSXOFF", 0x148);
    // Auto-aim: write `Player.AimAssist` wide enough that the client's own cone
    // (`AimAssist * pi / 20`, clamped to pi) is a full circle, and let the shipped
    // target selection / leading / shot geometry run.  `aimassistoff=0` disables it.
    // The attack actuator: hold the client's own `GameInput.Shooting` true at the
    // integrator entry, so it fires on an unfocused window where `DesktopInput.Update`
    // has just cleared that byte.
    g_wantAim        = (int)CfgU64(ini, "aim", "DRELAY_STATE_AIM", 0);
    g_aimAssistOff   = CfgU64(ini, "aimassistoff", "DRELAY_STATE_AIMASSISTOFF", 0x790);
    g_aimAssistValue = (float)CfgDouble(ini, "aimassistval", "DRELAY_STATE_AIMASSISTVAL", 100.0);
    g_aimTargetRva   = CfgU64(ini, "aimtargetrva", "DRELAY_STATE_AIMTARGETRVA", 0x5BE1140);
    g_aimTargetOff   = CfgU64(ini, "aimtargetoff", "DRELAY_STATE_AIMTARGETOFF", 0x10);
    g_wantFire       = (int)CfgU64(ini, "fire", "DRELAY_STATE_FIRE", 0);
    g_shootingOff    = CfgU64(ini, "shootingoff", "DRELAY_STATE_SHOOTINGOFF", 0x178);
    g_attackingOff   = CfgU64(ini, "attackingoff", "DRELAY_STATE_ATTACKINGOFF", 0x84B);
    if (g_aimAssistValue < 0.0f) g_aimAssistValue = 0.0f;
    g_callDt         = (float)CfgDouble(ini, "calldt", "DRELAY_STATE_CALLDT", 1.0 / 60.0);
    g_useLayout      = (int)CfgU64(ini, "layout", "DRELAY_STATE_LAYOUT", 1);
    g_steerAngle     = CfgDouble(ini, "steerangle", "DRELAY_STATE_STEERANGLE", 0.0);
    g_steerSeconds   = CfgDouble(ini, "steerseconds", "DRELAY_STATE_STEERSECONDS", 1.5);
    g_steerSpeed     = CfgDouble(ini, "steerspeed", "DRELAY_STATE_STEERSPEED", 1.0);
    g_moveSpeedOffset = CfgU64(ini, "movespeedoffset", "DRELAY_STATE_MOVESPEEDOFFSET", 4);
    g_discoverDelayMs = CfgU64(ini, "discoverdelayms", "DRELAY_STATE_DISCOVERDELAYMS", 3000);
    g_focusGuard      = (int)CfgU64(ini, "focusguard", "DRELAY_STATE_FOCUSGUARD", 1);
    g_logSpawns       = (int)CfgU64(ini, "spawnlog", "DRELAY_STATE_SPAWNLOG", 0);
    g_logHits         = (int)CfgU64(ini, "hitlog", "DRELAY_STATE_HITLOG", 0);
    // Optional verbose log for the collision grid: the world/tiles evidence lines
    // are always written (first packet per generation and every 100th); this only
    // adds the ~2 s window summary.
    g_mapGridLog      = (int)CfgU64(ini, "mapgridlog", "DRELAY_STATE_MAPGRIDLOG", 0);
    // The live projectile read (projmem).  `layeroff`/`listoff`/`listmode` pin a
    // discovery result so a later run skips the scan; `worldaddr` is the offline
    // host's seam for a fabricated object graph.
    g_pmWant          = (int)CfgU64(ini, "projmem", "DRELAY_STATE_PROJMEM", 0);
    g_pmFind          = (int)CfgU64(ini, "projfind", "DRELAY_STATE_PROJFIND", 1);
    // The layer offsets are measured facts on this build (`projfind FOUND
    // layeroff=0x728 listoff=8` in every live run), so they are the default and a
    // run starts in one verified frame instead of a 45 s scan.  `layeroff=0`
    // restores scan-first, and a pin that stops verifying falls back to it.
    g_pmLayerOff      = CfgU64(ini, "layeroff", "DRELAY_STATE_LAYEROFF", 0x728);
    g_pmListOff       = (long long)CfgU64(ini, "listoff", "DRELAY_STATE_LISTOFF", 8);
    g_pmListMode      = (int)CfgU64(ini, "listmode", "DRELAY_STATE_LISTMODE", 0);
    g_pmMtWanted      = CfgU64(ini, "projmt", "DRELAY_STATE_PROJMT", 0);
    g_pmWorldAddr     = CfgU64(ini, "worldaddr", "DRELAY_STATE_WORLDADDR", 0);
    g_pmNodeXOff      = CfgU64(ini, "nodexoff", "DRELAY_STATE_NODEXOFF", 0);
    g_pmIdOff         = CfgU64(ini, "projidoff", "DRELAY_STATE_PROJIDOFF", 0x15C);
    g_pmSerialOff     = CfgU64(ini, "projserialoff", "DRELAY_STATE_PROJSERIALOFF", 0xD0);
    g_pmMax           = (int)CfgU64(ini, "projmax", "DRELAY_STATE_PROJMAX", PM_MAX_REC);
    g_pmStride        = CfgU64(ini, "projstride", "DRELAY_STATE_PROJSTRIDE", 1);
    g_pmDump          = (int)CfgU64(ini, "projdump", "DRELAY_STATE_PROJDUMP", 0);
    // The four node offsets are DISCOVERED, each on its own evidence (a repeated size for
    // the disc, the wire's damage for `Damage`, an announced/own-shot contrast for the
    // ownership pair).  Any of them can be pinned once a run has reported it, so a later
    // run reads them in its first armed frame: `projhits`/`projown` are the node offsets
    // of HitsPlayer/PlayerOwned, `projdmg` of `Projectile.Damage`, `projradius` of
    // `Projectile.Radius`.  A pinned offset is still validated on every read.
    g_pmHitsOff       = (int)CfgU64(ini, "projhits", "DRELAY_STATE_PROJHITS", 0);
    g_pmOwnOff        = (int)CfgU64(ini, "projown", "DRELAY_STATE_PROJOWN", 0);
    g_pmDmgOff        = (int)CfgU64(ini, "projdmg", "DRELAY_STATE_PROJDMG", 0);
    g_pmRadiusOff     = (int)CfgU64(ini, "projradius", "DRELAY_STATE_PROJRADIUS", 0);
    if (g_pmHitsOff < 8 || g_pmHitsOff > PM_FIELD_MAX - PM_OWN_DELTA_MAX) g_pmHitsOff = 0;
    if (g_pmOwnOff < 9 || g_pmOwnOff > PM_FIELD_MAX) g_pmOwnOff = 0;
    if (g_pmDmgOff < 8 || g_pmDmgOff > PM_FIELD_MAX - 4) g_pmDmgOff = 0;
    if (g_pmRadiusOff < 8 || g_pmRadiusOff > PM_FIELD_MAX - 4) g_pmRadiusOff = 0;
    if (g_pmHitsOff && !g_pmOwnOff) g_pmOwnOff = g_pmHitsOff + PM_OWN_DELTA;
    if (g_pmHitsOff || g_pmOwnOff || g_pmDmgOff || g_pmRadiusOff)
    {
        LogFmt("projfield: pinned hits=+0x%x owned=+0x%x damage=+0x%x radius=+0x%x\n",
               g_pmHitsOff, g_pmOwnOff, g_pmDmgOff, g_pmRadiusOff);
    }
    // The Size -> collision-radius factor, 0.2 in `Projectile.UpdateRadius` on this
    // build.  A run reports `size` AND `radius`, so a different build is one log read away.
    {
        double k = CfgDouble(ini, "projradiusk", "DRELAY_STATE_PROJRADIUSK",
                             (double)g_pmRadiusK);
        if (k > 0.01 && k < 4.0) g_pmRadiusK = (float)k;
    }
    if (g_pmListOff == 0xFFFFFFFFll) g_pmListOff = -1;
    if (g_pmMax <= 0 || g_pmMax > PM_MAX_REC) g_pmMax = PM_MAX_REC;
    if (g_pmStride < 1) g_pmStride = 1;
    if (g_pmMtWanted)
    {
        g_pmMt = g_pmMtWanted;
    }
    if (g_pmLayerOff)
    {
        // A pinned discovery result: verified by its player witness on the first
        // walk, not trusted blindly, and the scan stays available as the fallback.
        g_pmLayerFound = (int)g_pmLayerOff;
        g_pmListFound = (int)g_pmListOff;
        g_pmModeFound = g_pmListMode;
        g_pmPinned = 1;
        g_pmState = 0;
        LogFmt("projmem: pinned layeroff=0x%llx listoff=%lld mode=%d mt=0x%llx (verifying)\n",
               g_pmLayerOff, g_pmListOff, g_pmListMode, g_pmMt);
    }
    {
        char keyName[16];
        CfgStr(ini, "steerkey", "DRELAY_STATE_STEERKEY", keyName, sizeof keyName, "w");
        if (keyName[0]) g_steerKey = toupper((unsigned char)keyName[0]);
    }
    g_synthPhaseRva  = CfgU64(ini, "syntheticphaserva", "DRELAY_STATE_SYNTHETICPHASERVA", 0);
    g_scanLo         = CfgU64(ini, "scanlo", "DRELAY_STATE_SCANLO", 0);
    g_scanHi         = CfgU64(ini, "scanhi", "DRELAY_STATE_SCANHI", 0);

    if (g_steerSeconds <= 0.0) g_steerSeconds = 1.5;
    g_steerAngleLive = (float)g_steerAngle;

    g_SendInput = (FnSendInput)GetProcAddress(GetModuleHandleA("user32.dll"), "SendInput");
    if (!g_SendInput)
        g_SendInput = (FnSendInput)GetProcAddress(LoadLibraryA("user32.dll"), "SendInput");

    if (g_synthPhaseRva && g_scanHi > g_scanLo)
    {
        // The synthetic host passes its own absolute VA range; touching one byte
        // proves the configuration before discovery relies on it.
        unsigned int probe = 0;
        if (ReadU32(g_scanLo, &probe))
            LogFmt("synthetic scan range 0x%llx..0x%llx readable\n", g_scanLo, g_scanHi);
        else
            LogFmt("synthetic scan range 0x%llx..0x%llx NOT readable\n", g_scanLo, g_scanHi);
    }

    if (g_cands == NULL)
    {
        g_candCap = MAX_CANDIDATES;
        g_cands = (Cand*)VirtualAlloc(NULL, sizeof(Cand) * (size_t)g_candCap,
                                      MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
        if (!g_cands) g_candCap = 0;
    }

    // Publish a shared block a harness can read live; failure is not fatal.
    g_map = CreateFileMappingA(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0,
                               (DWORD)sizeof(Shared), SHARED_NAME);
    if (g_map) g_shared = (Shared*)MapViewOfFile(g_map, FILE_MAP_ALL_ACCESS, 0, 0, 0);
    if (g_shared) ZeroMemory(g_shared, sizeof(Shared));

    // The projectile ring is a second mapping on purpose: a host consumes it as
    // an event queue and must not have to walk the state struct's layout.
    g_projMap = CreateFileMappingA(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0,
                                   (DWORD)sizeof(ProjShared), PROJ_NAME);
    if (g_projMap) g_proj = (ProjShared*)MapViewOfFile(g_projMap, FILE_MAP_ALL_ACCESS, 0, 0, 0);
    if (g_proj)
    {
        ZeroMemory(g_proj, sizeof(ProjShared));
        g_proj->magic = PROJ_MAGIC;
        g_proj->version = 1;
        g_proj->pid = (unsigned int)GetCurrentProcessId();
    }

    // The live projectile positions are a third mapping: a snapshot with a
    // sequence counter, not an event ring, because the host wants "where are
    // they now" every frame rather than a history.
    g_pmMap = CreateFileMappingA(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0,
                                 (DWORD)sizeof(PmShared), PM_NAME);
    if (g_pmMap) g_pm = (PmShared*)MapViewOfFile(g_pmMap, FILE_MAP_ALL_ACCESS, 0, 0, 0);
    if (g_pm)
    {
        ZeroMemory(g_pm, sizeof(PmShared));
        g_pm->magic = PM_MAGIC;
        g_pm->version = PM_VERSION;
        g_pm->pid = (unsigned int)GetCurrentProcessId();
        g_pm->layeroff = -1;
        g_pm->listoff = -1;
        g_pm->listmode = 3;
        g_pm->state = 0;
    }

    // The hit ring is a fourth mapping, the ProjHit sibling of the spawn ring: the
    // wire's only removal evidence, published as an event queue for the same reason.
    g_hitMap = CreateFileMappingA(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0,
                                  (DWORD)sizeof(HitShared), HIT_NAME);
    if (g_hitMap) g_hit = (HitShared*)MapViewOfFile(g_hitMap, FILE_MAP_ALL_ACCESS, 0, 0, 0);
    if (g_hit)
    {
        ZeroMemory(g_hit, sizeof(HitShared));
        g_hit->magic = HIT_MAGIC;
        g_hit->version = 1;
        g_hit->pid = (unsigned int)GetCurrentProcessId();
    }

    // The collision grid is a fifth mapping: a fixed 128x128 window around the
    // player, double-written under a sequence counter, so a host needs no map
    // dimensions to read it.  Created zeroed and explicitly marked absent until a
    // MapInfo names a world.
    g_mgMap = CreateFileMappingA(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0,
                                 (DWORD)sizeof(MapGridShared), MG_NAME);
    if (g_mgMap) g_mg = (MapGridShared*)MapViewOfFile(g_mgMap, FILE_MAP_ALL_ACCESS, 0, 0, 0);
    if (g_mg)
    {
        ZeroMemory(g_mg, sizeof(MapGridShared));
        g_mg->magic = MG_MAGIC;
        g_mg->version = MG_VERSION;
        g_mg->pid = (unsigned int)GetCurrentProcessId();
        g_mg->width = MG_WINDOW;
        g_mg->height = MG_WINDOW;
        g_mg->generation = 0;
        g_mg->present = 0;
    }

    RegisterSelfTid();
    AddVectoredExceptionHandler(1, ProbeVeh);

    InitializeCriticalSection(&g_wireLock);
    InterlockedExchange(&g_wireLockReady, 1);
    InitializeCriticalSection(&g_mgLock);
    InterlockedExchange(&g_mgLockReady, 1);
    g_running = 1;
    g_writer = CreateThread(NULL, 0, WriterThread, NULL, 0, NULL);
    if (g_writer) SetThreadPriority(g_writer, THREAD_PRIORITY_BELOW_NORMAL);
    if (g_wantLive)
    {
        HANDLE control = CreateThread(NULL, 0, ControlThread, NULL, 0, NULL);
        if (control) SetThreadPriority(control, THREAD_PRIORITY_NORMAL);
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
            ReleaseAllKeys();
            if (g_writer)
            {
                WaitForSingleObject(g_writer, 3000);
                CloseHandle(g_writer);
                g_writer = NULL;
            }
            UnhookAll();
        }
        if (g_wireLockReady) { InterlockedExchange(&g_wireLockReady, 0); DeleteCriticalSection(&g_wireLock); }
        if (g_mgLockReady) { InterlockedExchange(&g_mgLockReady, 0); DeleteCriticalSection(&g_mgLock); }
        if (g_log != INVALID_HANDLE_VALUE) CloseHandle(g_log);
        g_log = INVALID_HANDLE_VALUE;
        if (g_shared) { UnmapViewOfFile(g_shared); g_shared = NULL; }
        if (g_map) { CloseHandle(g_map); g_map = NULL; }
        if (g_proj) { UnmapViewOfFile(g_proj); g_proj = NULL; }
        if (g_projMap) { CloseHandle(g_projMap); g_projMap = NULL; }
        if (g_pm) { UnmapViewOfFile(g_pm); g_pm = NULL; }
        if (g_pmMap) { CloseHandle(g_pmMap); g_pmMap = NULL; }
        if (g_hit) { UnmapViewOfFile(g_hit); g_hit = NULL; }
        if (g_hitMap) { CloseHandle(g_hitMap); g_hitMap = NULL; }
        if (g_mgGrid) { free(g_mgGrid); g_mgGrid = NULL; }
        if (g_mg) { UnmapViewOfFile(g_mg); g_mg = NULL; }
        if (g_mgMap) { CloseHandle(g_mgMap); g_mgMap = NULL; }
    }
    return TRUE;
}
