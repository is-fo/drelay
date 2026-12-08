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
//  The third thing -- steering -- does need a memory write, and this probe finds
//  the address of it with a differential scan instead of a decompiler:
//
//    GameInput.MoveAngle is an `Angle`, i.e. one float Radians.  DesktopInput
//    writes it from the WASD key vector, and only while a movement key is held.
//    Holding W, then A, then S, then D makes that one address take four distinct
//    values, three of which are non-zero and belong to {+pi/2, pi, -pi/2} in some
//    key order (the mapping is not assumed).  A byte within a few hops of it,
//    `Moving`, is 1 while a key is held and 0 when none is.  Intersecting a full
//    RW scan across the four phases leaves a handful of candidates, and the
//    moving bool picks the input struct out of them.
//
//  MODES (ini `discover` / `steer`)
//
//    capture   wire ring -> log, always on.
//    discover  autonomous: press W/A/S/D, scan, intersect, find MoveAngle+Moving.
//    steer     after discover, write MoveAngle (and Moving) at the frame anchor
//              every frame and *verify* with the client's own Move packets.
//
//  The probe is defensive by rule: every read of game memory is under SEH, every
//  key is released on every exit path, and the IAT slots are restored on unload.
//  It must never be the reason a session dies.
// ============================================================================

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <winsock2.h>
#include <windows.h>
#include <intrin.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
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
    // live=1.  The probe applies the angle at the frame anchor every frame, and
    // holds a movement key when the layout did not yield a Moving byte, so the
    // host only has to say where to go.  These two fields are the only ones the
    // host writes; everything above is the probe's report.
    volatile float cmdAngle;
    volatile int   cmdSteer;
    // How many addresses the frame writer is steering (0 = the single
    // g_moveAngleAddr path).  A run that finds more copies than the writer
    // covers silently steers nothing, so the count is published for the host.
    volatile int   steerCopies;
    volatile int   focus;              // the game had the foreground at publish
    volatile int   held;               // the probe holds a movement key
} Shared;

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
static volatile float  g_steerAngleLive = 0.0f;
static unsigned long long g_moveAngleAddr = 0;
static unsigned long long g_movingAddr = 0;
static volatile LONG   g_candidateCount = 0;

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
        if (g_steerState == 1) WriteSteer();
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
    LogFmt("discover state=%ld moveangle=0x%llx moving=0x%llx candidates=%ld "
           "steer state=%ld writes=%lld copies=%ld focus=%ld held=%ld angle=%.5f\n",
           (long)g_discoverState, g_moveAngleAddr, g_movingAddr,
           (long)g_candidateCount, (long)g_steerState,
           (long long)g_steerWrites, (long)g_steerAddrCount,
           (long)g_hasFocus, (long)g_heldKey, (double)g_steerAngleLive);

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
            if (!ReadF32(g_cands[i].addr, &f)) continue;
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
{
    unsigned int i;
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
                if (g_layoutHits > 0 && g_layoutUsed > 0)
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
                        if (!ReadF32(g_layoutAddrs[k], &aValue)) continue;
                        if (aValue == wValues[k]) continue;
                        // The four keys are orthogonal, so a genuine MoveAngle
                        // changes by exactly +/-pi/2 between W and A.  That, plus
                        // MoveSpeed still 1.0 at +4, is what separates it from an
                        // unrelated float that happened to animate.
                        d = (double)aValue - (double)wValues[k];
                        while (d > 3.14159265358979) d -= 2 * 3.14159265358979;
                        while (d < -3.14159265358979) d += 2 * 3.14159265358979;
                        ReadF32(g_layoutAddrs[k] + 4, &speed);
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
                    SendKey(keys[0], 0);   // W
                    Sleep(400);
                    for (k = 0; k < n; k++)
                    {
                        float v = 0.0f;
                        if (!ReadF32(g_cands[k].addr, &v)) v = 0.0f;
                        g_deltaA[k] = v;
                    }
                    SendKey(keys[0], 1);
                    Sleep(150);
                    SendKey(keys[1], 0);   // A
                    Sleep(400);
                    keep = 0;
                    for (k = 0; k < n; k++)
                    {
                        float v = 0.0f;
                        double d;
                        if (!ReadF32(g_cands[k].addr, &v)) continue;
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
                        unsigned int keep2 = 0;
                        for (k = 0; k < keep; k++)
                        {
                            float v = 0.0f;
                            double d;
                            if (!ReadF32(g_deltaAddrs[k], &v)) continue;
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
            int score = 0;
            unsigned int bits;

            if (!ReadF32(a, &angle)) continue;
            if (!ReadF32(a + g_moveSpeedOffset, &speed)) continue;
            if (!ReadU32(a - 10, &movingWord)) continue;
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
//  Steering.  Write the heading each frame for N seconds, then verify from the
//  client's own Move packets: displacement direction vs the commanded angle.
// ---------------------------------------------------------------------------
static double g_steerStartX, g_steerStartY;

static void RunSteer(void)
{
    LARGE_INTEGER t0, t1, f;
    double elapsed;
    double dx, dy, moved;
    double actual;

    if (!g_moveAngleAddr)
    {
        g_steerState = 3;
        Log("steer skipped: no moveangle address\n");
        return;
    }

    QueryPerformanceFrequency(&f);
    g_qpf = (double)f.QuadPart;

    g_steerStartX = (double)g_playerX;
    g_steerStartY = (double)g_playerY;
    g_steerAngleLive = (float)g_steerAngle;
    InterlockedExchange64(&g_steerWrites, 0);

    LogFmt("steer start angle=%.5f rad addr=0x%llx moving=0x%llx seconds=%.1f\n",
           g_steerAngle, g_moveAngleAddr, g_movingAddr, g_steerSeconds);

    // With no confirmed Moving byte, hold a movement key so the poll keeps
    // Moving=1; the frame detour overwrites the angle it computed.
    if (!g_movingAddr)
    {
        if (!GameHasFocus() && g_focusGuard)
        {
            FocusGameWindow();
            Sleep(200);
        }
        if (!GameHasFocus())
        {
            g_steerState = 3;
            Log("steer skipped: no moving byte and the game is not focused\n");
            return;
        }
        SendKey((unsigned short)g_steerKey, 0);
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
    if (!g_movingAddr) { SendKey((unsigned short)g_steerKey, 1); }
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
//  Live control: a decision host writes cmdAngle/cmdSteer in the shared block
//  and this thread applies it.  It is deliberately separate from RunSteer (the
//  one-shot validation) and only runs with live=1.
// ---------------------------------------------------------------------------
static DWORD WINAPI ControlThread(LPVOID param)
{
    int held = 0;
    int wasFocused = 0;
    (void)param;
    while (g_running)
    {
        if (g_shared && g_shared->magic == SHARED_MAGIC)
        {
            if (g_shared->cmdSteer && g_moveAngleAddr)
            {
                int focused;
                g_steerAngleLive = g_shared->cmdAngle;
                if (!g_movingAddr)
                {
                    // The client only reads keys while it owns the foreground.
                    // An agent session loses it to the GUI between tool calls,
                    // so take it back while (and only while) a host is steering.
                    if (g_focusGuard && !GameHasFocus()) FocusGameWindow();
                    focused = GameHasFocus();
                    g_hasFocus = focused;
                    if (focused && !wasFocused)
                    {
                        // A fresh press on refocus: the client may have gated
                        // the old keydown while it was in the background.
                        SendKey((unsigned short)g_steerKey, 1);
                        SendKey((unsigned short)g_steerKey, 0);
                        held = 1;
                    }
                    else if (focused && !held)
                    {
                        SendKey((unsigned short)g_steerKey, 0);
                        held = 1;
                    }
                    wasFocused = focused;
                }
                else
                {
                    g_hasFocus = GameHasFocus();
                }
                g_heldKey = held;
                g_steerState = 1;
                g_shared->steerAngle = g_steerAngleLive;
            }
            else if (g_steerState == 1)
            {
                if (held) { SendKey((unsigned short)g_steerKey, 1); held = 0; }
                g_heldKey = 0;
                g_hasFocus = GameHasFocus();
                wasFocused = 0;
                g_steerState = 2;
            }
        }
        Sleep(8);
    }
    if (held) SendKey((unsigned short)g_steerKey, 1);
    g_heldKey = 0;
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
    QueryPerformanceFrequency(&freq);
    g_qpf = (double)freq.QuadPart;

    g_main = GetModuleHandleA(NULL);
    g_base = (unsigned long long)g_main;

    HookModuleIat(g_main);

    _snprintf_s(header, sizeof header, _TRUNCATE,
                "drelay state probe\n"
                "  pid=%lu base=0x%llx clock=%.0f Hz\n"
                "  frame=0x%llx frame2=0x%llx fnsize=%llu capture=%d dump=%d hexbytes=%u\n"
                "  anchors: qpc=%s send=%s recv=%s wsasend=%s wsarecv=%s\n"
                "  discover=%d steer=%d steerangle=%.5f steerseconds=%.1f live=%d focusguard=%d spawnlog=%d\n"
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
                g_wantLive, g_focusGuard, g_logSpawns,
                (double)g_windowMs / 1000.0, g_seconds);
    Log(header);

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
        Sleep((DWORD)g_discoverDelayMs);
        if (g_running) RunDiscovery();
        if (g_wantSteer && !g_wantLive) RunSteer();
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
    g_steerAngle     = CfgDouble(ini, "steerangle", "DRELAY_STATE_STEERANGLE", 0.0);
    g_steerSeconds   = CfgDouble(ini, "steerseconds", "DRELAY_STATE_STEERSECONDS", 1.5);
    g_steerSpeed     = CfgDouble(ini, "steerspeed", "DRELAY_STATE_STEERSPEED", 1.0);
    g_moveSpeedOffset = CfgU64(ini, "movespeedoffset", "DRELAY_STATE_MOVESPEEDOFFSET", 4);
    g_discoverDelayMs = CfgU64(ini, "discoverdelayms", "DRELAY_STATE_DISCOVERDELAYMS", 3000);
    g_focusGuard      = (int)CfgU64(ini, "focusguard", "DRELAY_STATE_FOCUSGUARD", 1);
    g_logSpawns       = (int)CfgU64(ini, "spawnlog", "DRELAY_STATE_SPAWNLOG", 0);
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

    InitializeCriticalSection(&g_wireLock);
    InterlockedExchange(&g_wireLockReady, 1);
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
        if (g_log != INVALID_HANDLE_VALUE) CloseHandle(g_log);
        g_log = INVALID_HANDLE_VALUE;
        if (g_shared) { UnmapViewOfFile(g_shared); g_shared = NULL; }
        if (g_map) { CloseHandle(g_map); g_map = NULL; }
        if (g_proj) { UnmapViewOfFile(g_proj); g_proj = NULL; }
        if (g_projMap) { CloseHandle(g_projMap); g_projMap = NULL; }
    }
    return TRUE;
}
