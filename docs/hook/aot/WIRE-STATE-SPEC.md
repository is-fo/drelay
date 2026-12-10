# WIRE-STATE-SPEC — what plaintext Telepathy traffic can tell an auto-dodge

**Question.** If an in-process hook copies the client's plaintext Telepathy traffic (send and recv)
to a decision host, can that host reconstruct everything an auto-dodge needs — local position,
enemies, projectiles — and at what completeness and latency?

**Method and scope.** Read-only static analysis of the 5.8.2 decompile (`hook/work/decomp`),
cross-checked against the proxy decoders validated against live 5.8.4/5.9.0 captures
(`proxy/src/main/java/networking/**`, `proxy/work/*.py`) and against the in-process hook already in
this tree (`hook/managed/Drelay.Bootstrap/TrajectorySampler.cs`). No game was run and no game file
was modified. Flattened `Read`/`Write` field orders are re-derived from the `while(true) switch`
state machine and cross-checked in **both** directions (`GameLaser`, `GameSweep`,
`GmLaserRetarget`); where that was not done, the report says so.

> **Framing premise is correct for the game service.** `[4-byte BE length][2-byte LE ushort type
> id][fields]`. `packets/Packet.java:11-13` still says "one byte of packet id"; that comment is
> stale. The code reads `bodyOffset(false) == 2` (`Relay.java:1277-1286`) and the id as
> `low | payload[1] << 8` (`Relay.java:1295-1303`); byte-level proof is an empty `GmEscape` =
> `00 00 00 02 42 00`, length including both id bytes (`Injection.java:30-38, 69-78`). The queue
> service differs (1-byte id, LE length) and nothing here depends on it.

> **Paths.** Decompile files are under `hook/work/decomp/` and cited by basename; `REPORT.md` =
> `proxy/work/capture-analysis/REPORT.md`; `report-handlers.md` = `proxy/work/report-handlers.md`.

---

## 1. Framing and primitive encoding (confirmed)

| claim | evidence |
|---|---|
| Frame = 4-byte **big-endian** length, then payload | `Telepathy/ThreadFunctions.cs:67-75` (`ReadExactly(headerBuffer, 4)`, `size = Utils.BytesToIntBigEndian(headerBuffer)`, then `ReadExactly(payloadBuffer, size)`); `Telepathy/Utils.cs:5-9, 47-50` |
| Length covers the type id | `Injection.java:34-38` (empty Escape is length 2); `GmPacket.GetData()` writes the id inside the serialized buffer (`GmPacket.cs:194-202`) |
| Payload begins with a **little-endian ushort** type id | `GmPacket.Parse` calls `Rent(byteReader.ReadUInt16())` (`GmPacket.cs:327-333`); `GmPacket.GetData` writes `TypeId` (`:202`); `TypeId => (ushort)Type` (`:106`); `UpdateScan.java:22-23, 117` starts every walk at offset 2 |
| Every multi-byte field after the id is **little-endian** | `ByteReader` wraps .NET `BinaryReader` (`ByteReader.cs:10, 14-17`), whose `ReadInt16/32/64`, `ReadSingle`, `ReadDouble` are little-endian. The relay mirrors this (`GameReader.java:38-74`) |
| `ReadPoint` = two LE `float32` (X, Y) | `ByteReader.cs:99-102` |
| `ReadString8/16/32` = 1/2/4-byte length (LE) + UTF-8 bytes | `ByteReader.cs:74-87` |
| `ReadBool` = one byte, **`== 1`** (not `!= 0`) | `ByteReader.cs:89-92` |
| Custom varint: first byte 6 value bits, bit 6 sign, bit 7 continue; later bytes 7 bits; groups 6,6,7,7… | `GameReader.java:121-153`; validated against 6 149 health readings (`TIMING.md:89-93`); mirrored in `UpdateScan.java:259-271` and every python decoder |
| `IntPoint` = two varints | `ByteReader.cs:104-107` |
| Protocol dispatch is per type id (reflection-built `Dictionary<ushort, Type>`) | `GmPacket.cs:68-84`; handler registry `Client.cs:140, 805-833` |

Packet ids below are ordinal positions in `GmPacketType` (`proxy/.../GmPacketType.java:21-343`,
confirmed name-for-name against `hook/work/decomp/DarzaGameNet.Packets/GmPacketType.cs`).

---

## 2. Server→client packets that carry dodge state

### 2.1 `Update` (id 1) — the delta stream

`GmUpdate.Read` is literal source order (`GmUpdate.cs:109-143`), not a flattened state machine, and
matches the independently validated walkers (`UpdateScan.java:118-138`, `decode_update.py:137-164`,
`world_model.py:139-176`).

| # | field | encoding |
|---|---|---|
| 1 | `UpdateId` | varint (monotonic tick; the client rejects a packet unless it is `World.UpdateId + 1`, `CLIENT-MAP.md` B.1 citing `World.cs:10105`) |
| 2 | `RemovedObjectsCount` | varint |
| 3 | `RemovedObjects[]` | that many varints — ids leaving interest range |
| 4 | `KilledCount` | varint |
| 5 | `Killed[]` | that many varints — entities that died this tick |
| 6 | `ObjectStatsCount` | varint |
| 7 | `ObjectStats[]` | `ExportedStats` per element, below |
| 8 | `Dt` | varint (tick delta ms, passed to `ProcessStat`) |

`ExportedStats` (`ExportedStats.cs:249-273`):

| # | field | encoding |
|---|---|---|
| 1 | `ObjectId` | varint |
| 2 | `NewObject` | 1 byte bool |
| 3 | `Type` | **int16 LE, present only when `NewObject`** (index into the game-object data table) |
| 4 | `StatsCount` | 1 byte (u8) |
| 5 | `Stats[]` | `Stat` per element |

`Stat` (`Stat.cs:460-541`): `u8 StatsType`, `u8 DataType`, then a value selected by `DataType`:

| DataType | value encoding |
|---|---|
| 0 Byte | u8 |
| 1 Short | i16 LE |
| 2 Int | i32 LE |
| 3 Long | i64 LE |
| 4 String | string8 (u8 length + UTF-8) |
| 5 Item | *not* the decompiled `Item.Read`; validated order in `UpdateScan.java:174-186` (i16 Type, u8 Count, i16 AffixType, u8 Flags, i64 CharacterId, string8 DroppedFor, u8 SpriteIndex, string8 SubDesc, i64 Traits, u16 Quality, u8 UpgradeProgress). `Item.Read` omits `CharacterId` and runs 8 bytes short |
| 6 Point | two f32 LE |
| 7 Color | 4 bytes (RGBA) |
| 8 StatusEffect | u8 count, then `count × 9 bytes`: i32 Effect, u8 Tier, f32 Duration (`UpdateScan.java:69-70, 188-198`; `verify_effect_ids.py:6-8`) |
| 9 Float | f32 LE |
| 10 Marks | u8 count, then `count × [varint ObjectId][u8 MarkColor]` (`UpdateScan.java:163-168`) |

Any walker must consume exactly to the last byte and treat a short/long walk as "discard the whole
packet" (`UpdateScan.java:112-142`), because an unknown DataType desynchronises every later stat.

### 2.2 `MapInfo` (id 5) — world identity and the local player id

Validated prefix (decoded from capture and confirmed by finding the resulting `PlayerId` in the
same session's `Update` stream — `decode_mapinfo.py:9-11, 98-116`):

`Name` string8 → `Width` varint → `Height` varint → bool → bool → `GameTime` f32 →
**`PlayerId` varint** → `ForceAngle` f32 → `SwapWindowSeconds` f32 → optional tail (asset, music,
levels, quote, lighting, weather, event sets). The two adjacent bools are
`ShowUI`/`ShowWorldDisplay`: the capture check proves their positions, not which name comes first,
and both are irrelevant to dodge state. The tail is conditionally present and has not been fully
re-derived here; for dodge state only `Width`, `Height` and `PlayerId` matter.
`MapInfo.PlayerId` is the client's own object id (`CLIENT-MAP.md` 4.1, citing `World.cs:10142`).

### 2.3 `HealthUpdate` (id 70) — the local player only

`varint MaxHealth → varint Health → varint Shield → varint Barrier`, all read as signed varints and
cast to `short` (`GmHealthUpdate.cs:61-101`; order independently derived in both directions,
`report-handlers.md:63`). There is no object id: the packet is always about the local player
(`TIMING.md:101-104`). It is the only packet that is unambiguously the local player's HP, and the
relay uses it as the anchor for identifying the local object (`PlayerLocator.java:10-38, 92-136`).

### 2.4 `Projectiles` (id 86) — spawn events, never position updates

`GmProjectiles.Read` is literal order (`GmProjectiles.cs:77-121`; `report-handlers.md:494-502`):

| # | field | encoding |
|---|---|---|
| 1 | `ProjectilesId` | varint (batch id, echoed by the client's ack) |
| 2 | projectile count | varint |
| 3 | `GameProjectile[]` | count × `GameProjectile.Read` |
| 4 | aoe count | varint |
| 5 | `AoeProjectile[]` | count × `AoeProjectile.Read` |

`GameProjectile` — exact order derived in both directions (`report-handlers.md:522-552`,
Read mask 115 / Write mask 110 agree), fields declared at `GameProjectile.cs:8-76`:

| # | field | encoding |
|---|---|---|
| 1 | `Position` | Point |
| 2 | `OwnerId` | varint |
| 3 | `StartId` | varint |
| 4 | `Index` | u8 |
| 5 | `SlotIndex` | u8 |
| 6 | `Angle` | f32 |
| 7-12 | damage block, in order | `Damage` varint(ushort), `DamageHealthPercent` f32, `ManaDamage` varint(ushort), `DamageManaPercent` f32, `BarrierDamage` varint(int), `DamageBarrierPercent` f32 |
| 13-14 | `Amount` (u8), `AngleGap` (**f32**) | `AngleGap` is present **only when `Amount > 1`** (else 0). **Correction, 2026-12-08:** this table first said `u8`; `GameProjectile.Read` reads `r.ReadFloat()` and 5 379 live frames only walk exactly with the float. See [wire_projectiles.py](../../../hook/tools/native/wire_projectiles.py) |
| 15-20 | cosmetic/combat block, in order | `AffixType` varint(short), `TextureIndex` u8, `OwnerType` i16 LE, `SpriteIndex` u8, `CriticalHit` bool, `CriticalDamage` f32 |
| 21 | proc block | `HasProcData` bool; if true: `HasProcAffixData` bool, then `ProcAffixType` i16 **or** `ProcItemType` i16, then `ProcType` u8, `ProcIndex` u8, `ProcProjIndex` u8 |
| 22-24 | targeting block, in order | `IsRicochet` bool; `HasTargetPosition` bool then `TargetPosition` Point if true; `HasHomingTarget` bool then `HomingTargetId` varint if true |

**Validated walk, 2026-12-08/09.** `hook/tools/native/wire_projectiles.py` decodes this table
from the relay's own logged hex and accepts a frame only when the walk consumes the payload
exactly (the same contract `UpdateScan.java` uses). Against
`proxy/work/logs/relay-20261208-022116-600.log` it decoded **6 654 of 6 697 frames**,
rejecting 43 — all of them the `AoeProjectile` bomb block below, which is not reversed. The
one field the prose above got wrong was `AngleGap` (float, not u8); with that fixed the other
23 fields land byte-exact on every projectile.

> **The first count was 5 379/12.** It silently skipped the relay's `Game_Slave#N` sessions:
> a dungeon instance's traffic is logged under `Game_Slave#`, not `Game#`, and the line
> pattern only accepted `Game#`. The pattern now takes any `Name#N` prefix, and those frames
> are where the dungeon's spawns are — the same mistake would have made a live capture look
> empty to the offline tool.

**`AngleGap` units.** The live volleys carry values like `45`, `72` and `90` next to
`Amount` 8, 5 and 2 — a fan in **degrees**, not radians (72 rad is not an angle the client
could use). Treat the wire field as degrees until the client's conversion is read out of the
decomp; the spread geometry is unusable otherwise.

That script is the specification the in-process C++ decoder was ported from. The DLL is
slightly more lenient by design: it publishes the normal `GameProjectile` array even when the
aoe tail cannot be walked, and logs `AOE-SKIP` (`ParseProjectiles`). The normal array precedes
the tail, so that is safe, and a dungeon capture showed 45 aoe-carrying frames where the
strict whole-frame reject would have thrown away their projectiles.

`AoeProjectile` — exact order derived (`report-handlers.md:557-576`), fields at
`AoeProjectile.cs:9-71`: `Target` Point, `OwnerId` varint, `OwnerType` varint(short), `ProjId`
varint, `Index` u8, `Value` varint(ushort), `DamageHealthPercent` f32, `ManaDamage`
varint(ushort), `DamageManaPercent` f32, `BarrierDamage` varint(ushort), `DamageBarrierPercent`
f32, `AffixType` varint(short), `HasBombData` bool; if true the bomb block (`BombColor`,
`BombLerpColor`, `BombParticles` u8, `BombHitsPlayer` bool, `BombKnockbackStrength` f32,
`BombIgnoreArmorPercentage` f32, `Heals` bool, `Radius` f32, `Delay` f32, proc block,
`HasCustomFrom` bool → `FromPosition` Point).

**There is no other server→client projectile packet.** The complete list of projectile-related S→C
classes is `GmProjectiles`, `GmAoes`, `GmAoes2`, `GmLasers`, `GmLaserRetarget`, `GmLasersEnd`,
`GmAllyLasers`, `GmSweeps`, `GmAllySweeps`, `GmShockwave`, `GmPlayEffect`; none re-sends a
projectile position (`CLIENT-MAP.md:1862-1910`). The client re-simulates the flight locally every
frame (`Projectile.LateUpdate`, `Projectile.cs:1091-1151`).

### 2.5 Lasers and sweeps

`Lasers` (id 267): `LasersId` varint, count varint, `GameLaser[count]` (`GmLasers.cs:64-101`).
`GameLaser` order re-derived here from the `Read` state machine (mask 112) and independently from
`Write` (mask 109); both directions give the same chain:

`LaserId` varint → `OwnerId` varint → `Index` u8 → `Origin` Point → `FollowOwner` bool →
`Angle` f32 → `RotateSpeed` f32 → `Curve` f32 → `CurveSpeed` f32 → `CurveDelay` f32 →
`CurveMax` f32 → `Warmup` f32 → `Duration` f32 → `Damage` varint(ushort) → `HasTrackTarget` bool →
if true: `TrackTargetId` varint, `TrackTurnRate` f32.

`LaserRetarget` (id 271): `LaserId` varint → `Angle` f32 → `RotateSpeed` f32 → `TurnRate` f32 →
`Curve` f32 → `CurveSpeed` f32 → `CurveRate` f32. (Re-derived from `Read` (mask 117) and
independently from `Write` (mask 119); both give the same chain, `GmLaserRetarget.cs:84-142`.)
`LasersEnd` (id 270): `LaserIdsCount` varint, then that many varint ids (`GmLasersEnd.cs:54-66`).

`Sweeps` (id 275): `SweepsId` varint, count varint, `GameSweep[count]` (`GmSweeps.cs:64-101`).
`GameSweep`: `SweepId` varint → `OwnerId` varint → `Index` u8 → `Origin` Point → `Angle` f32 →
`Warmup` f32 → `Damage` varint(ushort) (state-machine chain, consistent with declaration order
`GameSweep.cs:8-22`).

`AllyLasers` (273) and `AllySweeps` (279) are visual ally-only variants; `Shockwave` (131) is
`Position` Point followed by 10 floats (`GmShockwave.cs:6-28`). Their exact field order is **not**
re-derived here and is not needed for a first dodge (ally effects cannot hit the local player).

### 2.6 AoE telegraphs

- `Aoes` (id 157) is a legacy swept/pinned AoE: `OnObject`, `TargetId`, shape, positions, radius,
  thickness/height/width, offsets, duration, `AoeType`, `GrowType` (`GmAoes.cs:11-42`). Exact order
  is a flattened state machine and is not re-derived here.
- `Aoes2` (id 161) is the current AoE stream: **`int32 count` (four LE bytes, not a varint)**,
  then per element `u8 AoeType` followed by a common header and a shape-specific tail
  (`GmAoes2.cs:56-90`; `AoeData.ReadFrom`, `AoeData.cs:633-639`). `AoeType` is
  `None,Rectangle,Rectorus,Circle,Torus,Triangle,Arc,Polygon,Cross` (`DarzaCore.Enums/AoeType.cs`).
  Common state includes `Id` i32, `Index` u8, `HitTime` i32, `VisualType` i32, `GrowType` i32,
  `Damage` i16, damage percent floats, `Heals`/`IgnoreArmor` bools, `LifeTime` f32, `Position`
  Point, and a `u8` effect count followed by effects (`AoeData.cs:127-341, 491-625`); a circle
  adds `Radius` f32 (`AoeCircleData.cs:8-20`). This is the one genuinely irregular S→C family and
  needs its own decoder per shape.

### 2.7 Client→server packets a send+recv tap gets for free

| id | name | fields (order) | why it matters |
|---|---|---|---|
| 74 | `Move` | `Position` Point → `Time` varint → `HistoryCount` u8 → `History[count]` Points (`GmMove.cs:8-16, 67-118`) | the client's own committed position + clock every tick, and `History[]` is the only intra-tick local path on the wire |
| 6 | `Shoot` | `Position` Point → `Angle` f32 → `Time` varint → `BulletId` varint(ushort) → `BulletIndex` u8 (derived both directions, `report-handlers.md:62, 583-586`) | the local player's own shots, to exclude from threats and attribute to `StartId` |
| 64 | `ProjectilesAck` | `ProjectileId` varint → `Time` varint → `Position` Point (`GmProjectilesAck.cs:55-89`; `report-handlers.md:578-581`) | the client's own position/clock when it processed each batch — a free calibration sample (risk 7) |
| 83 | `UpdateAck` | `UpdateId` varint → `Time` varint (`GmUpdateAck.cs:15-25`) | the previous tick's client clock, i.e. a per-tick age anchor |
| 102 | `ProjHit` (`GmHit`) | `Time` varint → `ProjectileId` varint → `ObjectId` varint → `PlayerProj` bool — **derived 2026-12-09** from `GmHit.Read` and confirmed by joining 34 live hits to their spawns | **the hit ground truth.** `ProjectileId` is the spawn's `StartId + bulletIndex`, so a hit joins its spawn exactly (`hook/tools/native/hit_join.py`); `PlayerProj == false` is an enemy projectile hitting the local player. The client only sends it for hits on the local object, so it carries the flight time the wire otherwise lacks |

`ProjectilesAck` is the only positional ground truth the server gets about the client
(`World.cs:10989-10994`) — which is why it exists at all. `PlayerLaser` (272) / `PlayerSweep` (278)
are the client's own casts and carry no additional world state.

**The probe now publishes `ProjHit` live (2026-12-09).** `StateProbe.cpp` walks the 0x66 payload
on the send hook with the field order above and publishes each hit to `drelayHits` (256 × 24-byte
records: receive `qpc`, `ProjectileId`, `ObjectId`, `PlayerProj`), plus a durable `hit` log line
when `hitlog=1`. `DodgeHost` prunes the bullet the id names and logs its predicted position at
the hit against the player's position from the `Move` stream. The offline walk is pinned to a
real capture frame in `Test-StateProbe.ps1`, and `hit_join.py`/`hit_angle.py` accept the probe's
own `hit` lines, so the join no longer needs a relay log.

---

**The spawn→hit join, measured 2026-12-09.** `hook/tools/native/hit_join.py` reads a
probe log's `spawn` lines and a relay log's `ProjHit` lines, and matches by `ProjectileId`.
On the `hits-20261209-003744` capture (a dungeon, operator standing in fire): 383 spawns,
94 `ProjHit` packets, 36 of them enemy projectiles, **34 joined**. Flight time
0.13–3.61 s (p50 **0.54 s**), spawn→player distance 0.94–16.27 u (p50 5.5), average speed
**4.1–19.1 u/s (p50 10.4)**; owner type 1136 is the slow one (p50 4.8 u/s). This is the
first speed measurement the dodge has ever had from the wire, and it is why the hit packet
matters more than a trajectory model for the first version.

## 3. GmUpdate stat ids that matter (ordinal = numeric id)

`StatsType` is declaration-ordered with no explicit values (`StatsType.cs:3-188`), so ordinal =
wire byte. These are the ordinals that matter, cross-checked against the measured capture census
(`proxy/work/capture-analysis/REPORT.md:300-446`) and the validated constants in
`UpdateScan.java:54-70`, `UpdateScan.java:61`, `world_model.py:59-71`, `verify_effect_ids.py:33-35`.

| id | enum name | observed DataType | meaning / dodge use |
|---|---|---|---|
| 0 / 91 | `MaximumHp` / `MaxHealth` | Short / Int | max HP (old and current name) |
| 2 / 80 | `Hp` / `Health` | Short / Int (Long seen) | current HP; both are applied by the same entity code |
| 24 | `Name` | String8 | player name; **presence distinguishes players from mobs** |
| 28 | `Size` | Float | visual scale, not the hit radius |
| **75** | **`Position`** | **Point (2×f32)** | **the only position on the wire** |
| **78 / 79** | **`StatusEffects` / `StatusEffects2`** | **StatusEffect list** | status id/tier/duration; the relay's strip reads 78 |
| 102 | `ZHeight` | Float | knock-up height |
| 103 | `EffectRadius` | Float | effect radius |
| 104 / 134 / 135 | `ShieldTier` / `MaxBarrier` / `Barrier` | Byte / Int / Int | shield, barrier |
| 150 | `CharId` | Int | character id (players) |
| **183** | **`OwnCharacterId`** | **Long** | **marker on the local player's object, sent only on full stat dumps** |

Effect booleans also exist as their own stats (`Invulnerable` 33, `Paralyzed` 35, `Slowed` 36,
`Confused` 68) but the capture shows the effect **list** 78/79 carrying that state.

There is **no `Velocity` stat** in the 184-member enum (`StatsType.cs:3-188`), and no rotation /
aim stat. Enemy velocity can only be differentiated from successive `Position` samples.

Position is a *delta*: only stats that changed are serialised, so a stationary object sends no
`Position`, and a moving one typically sends one per server tick. Evidence: the wire carries no
"position updated" flag (`ExportedStats.Read` reads only id/new/type/count/stats,
`ExportedStats.cs:249-273`); the client's own `ObjectStats` keeps a dirty flag per stat and
`GetUpdated()` emits only the flagged ones and clears them (`ObjectStats.cs:518-589`); and
`world_model.py:5-8` states the conclusion from replaying captures: "an object is introduced by an
entry with NewObject=true … later entries carry only the stats that changed." The capture census
is consistent with that: 7 549 `Position` entries over 716 `Update` packets ≈ 10.5 position stats
per tick per session (`REPORT.md:369, 430`), i.e. the moving subset of a much larger object table,
not a full snapshot.

Object class is not on the wire as an enum: `NewObject` carries `i16 Type`, which indexes
`GameData.Objects[type]` (`GameData.cs:164`); an enemy is a `GameObjectData` that is an `EnemyData`
and a player is a `CharacterData` (`report-handlers.md:463-486`, citing `World.cs:10142-10254`).
A decision host therefore needs the client's object-data table (or a learned type→kind map) to
answer "is this an enemy?"; the HP/Name stats alone are only a heuristic.

---

## 4. Projectile trajectory: derivable, but not from the wire alone

### 4.1 What the wire fixes, and what it does not

The wire gives, per spawn: origin `Position`, `Angle`, spread `Amount`/`AngleGap`, per-bullet
identity `StartId + i` and `Index`, the firing entity `OwnerId` and `OwnerType`, affix/proc data,
and optional homing target / target position (§2.4). The client turns those into a live projectile
by looking up a `ProjDesc`:

- `Entity.ShootProjectile` resolves the descriptor with
  `TryGetProjectile(projectile.OwnerType, projectile.Index, projectile.SlotIndex, out desc)`
  (`Entity.cs:1853`, resolver at `:2184-2196`) — i.e. the three wire fields map exactly onto the
  data lookup, so the descriptor is recoverable **if the decision host has the same object data
  table**.
- the per-bullet local id is `projectile.StartId + i` (`Entity.cs:1918`), and the per-bullet angle
  is `Angle + AngleGap·(i − (Amount−1)/2)` (`Entity.cs:1879-1890`).
- `ProcessProjectileData` stores `Desc`, the angle/`sin`/`cos`, and the start position
  (`Projectile.cs:810-900`), and starts the age clock at object construction:
  `_startTime = (int)DarzaWindow.Time.LogicTotal` (`Projectile.cs:670`).
- every frame `Position = AnchorBase() + GetPosition(World.ClientTime − _startTime, …)`
  (`Projectile.cs:1109, 1149-1151, 1170-1174`).

So **position at time t is a pure function of `(spawn Position, Angle, StartId+i, Desc, age)`**,
with `age` measured from the client's receipt/creation frame, not from a server timestamp (there is
none on the wire). `ProjDesc` is where everything the wire omits lives: `Speed` (`ProjDesc.cs:208`),
`Lifetime` (`:138`), `Gain`/`GainDelay` (`:120-122`), `Boomerang` (`:106`),
`SpeedWaveAmp/Freq` (`:198-200`), `Size` (`:164`), `Proximity` (`:202`), `Anchored` (`:206`), and
the virtual `GetPosition` (`ProjDesc.cs:1149`). The client's own sampler calls that method rather
than reimplementing it, precisely so prediction and collision cannot disagree
(`TrajectorySampler.cs:1-44, 55-75`; `DODGE-ALGORITHM.md:142-170`).

Consequences a network-only model must accept:

- **Nine trajectory families** are virtual overrides of `GetPosition` (straight, wavy, parametric,
  boomerang, orbit, curve, accelerate, wall-bounce, homing) and include a **per-bullet LCG** seeded
  by `GameId` (`ProjDesc.cs:1223-1272`; `CLIENT-MAP.md:1351-1366`). The LCG is readable
  (`LinearCongruentialGenerator.cs:7-17, 57-105`), but its three xorshift shift counts are
  obfuscated (`hehe(22)`, `hehe(163)`, `hehe(231)`), so bit-exact jitter is one constant away.
- **Anchored projectiles move with their owner**, and **homing** steers toward the target's live
  position: `AnchorBase()` returns the owner's live position when `Desc.Anchored`
  (`Projectile.cs:325-345`), and homing drives only when `HomingTurnRate != 0` and steers toward
  `HomingWireTargetId`'s current position (`Projectile.cs:347-369, 1500-1600`). Both owners/targets
  are known only at 5 Hz.
- **Wall bounce** consults the static collision grid (`Projectile.cs:1151`), which comes from the
  `Tiles` packet (id 10) and is delta/RLE-encoded (`CLIENT-FINDINGS.md:748-775`).
- **Hit radius** is not on the wire: the test is
  `DistanceSquared(player) < (player.Radius + projectile.Radius)²`
  (`Projectile.cs:1573, 1597`; `DODGE-ALGORITHM.md:245-264`), where the player radius is
  `ObjSize · 0.5` (inferred constant, `GameObject.cs:1568-1571`) and the projectile radius is
  `Desc.Size` times affix/quality scale (`Projectile.cs:1854-1874`).
- **`HitsPlayer`/`PlayerOwned` are not on the wire.** The client derives
  `hitsPlayer = this is Enemy && !desc.Friendly` and `playerOwned = this is Player` from the owner
  (`Entity.cs:1885, 1935`); a decision host must reproduce that, or treat its own bullets as threats.

### 4.2 Wire rate

- `GmUpdate` is **exactly 5 Hz**: measured arrival cadence median 200 ms in three live sessions,
  p10 198 / p90 202 (`TIMING.md:418-432`). Positions, HP stats and kills ride this tick.
- `HealthUpdate` is **event-driven on that tick**, at ~50 ms or ~100 ms (median 53 ms), with bursts
  of one reading per hit delivered back-to-back inside 1 ms (`TIMING.md:99-147, 280-284`).
- `Projectiles` is **event-driven, not periodic**: one packet per spawn batch, 437 packets in one
  capture against 437 acks (`REPORT.md:58, 91`; `TIMING.md:710-724`). There is never a follow-up
  position for the same projectile.

### 4.3 Wire ordering hazard the client already handles

A `Projectiles` batch can name an owner whose `NewObject` has not been applied yet. The client does
not drop those: it parks them per owner id with a TTL (`World.cs:11028-11039`, TTL at `:11706`) and
spawns them when the owner appears. A decision host that applies packets strictly in arrival order
must implement the same buffering, or it will silently lose the first shots of every newly-spawned
enemy. Conversely `GmUpdate` itself buffers stats for unknown object ids (`World.cs:10276-10294`,
`report-handlers.md:439-446`).

---

## 5. Enemies and entity positions: delta-only, 5 Hz, no velocity

- **Object membership** is reliable: `NewObject` introduces an id + type, `RemovedObjects` removes,
  `Killed` marks death (`GmUpdate.cs:109-143`; consumption `World.cs:10109-10138`). A keyed table
  is required; the client keeps `World.Objects` (`Dictionary<int, GameObject>`),
  `World.Characters`, `World.Enemies` (`report-handlers.md:448-461`).
- **Position is change-triggered, at best once per tick** (§3), so a moving enemy is sampled at
  5 Hz with up to 200 ms between samples, and a stopped one may send nothing for a long time. There
  is no interpolation instruction and **no velocity**: derive `ΔPosition/Δt` from consecutive
  stat-75 samples (quantised to the tick), or treat the last sample as current (up to 200 ms stale).
- **The relay does not maintain this model at runtime.** `proxy/work/world_model.py` is an offline
  feasibility script that builds exactly this keyed table from a capture
  (`world_model.py:1-16, 131-176`); the only live world state the relay keeps is the local-player
  locator (`PlayerLocator.java`). A decision host cannot reuse it as a live component.
- **Radius** for entities is the constant `0.5` (`GameObject.Radius` default and
  `UpdateRadius => ObjSize·0.5`, `GameObject.cs:271, 1568-1571`); it is not carried per object and
  cannot be read off the wire.

---

## 6. VERDICT

| dodge input | wire status | notes |
|---|---|---|
| Local player **object id** | **Available, exact** | `MapInfo.PlayerId` (§2.2) or `OwnCharacterId` stat 183; the latter only on full dumps, so `MapInfo` is the primary. Relay fallback matches HP (`PlayerLocator.java`). |
| Local player **position** | **Available at 5 Hz** | stat 75 on the own object; plus the client's C→S `Move` (74) carries `Position`, `Time`, `History[]` at the same tick (`GmMove.cs:8-16, 67-118`; `CLIENT-MAP.md:2547-2582`). Sub-tick position (the client integrates every frame) is **not** on the wire. |
| Local player **HP / shield / barrier** | **Available, exact** | `HealthUpdate` (70); one-way, no object id. |
| Local player **radius / speed** | **Missing** | radius is a constant (`0.5`); speed/status come from stats/data, not a velocity. |
| **Enemies present, alive, type** | **Available** | ids + i16 type on `NewObject`, kills/removals; enemy-vs-player classification needs the object-data table. |
| **Enemy positions** | **Partial (5 Hz, change-only)** | stat 75; no velocity, no sub-tick interpolation. |
| **Enemy HP** | **Available** | stat 2 (`Hp`, i16) and/or 80 (`Health`, i32) / 91 (`MaxHealth`). |
| **Projectile spawn state** | **Available, complete** | all fields in §2.4, including spread, owner, start id, homing target; arrives at the same instant the client sees it. |
| **Projectile position at time t** | **Partial / model-dependent** | deterministic function of wire spawn + `ProjDesc` data + age; the `ProjDesc`, the 9 trajectory families, the LCG shifts, the tile grid and live owner/target positions are **not** on the wire. |
| **Projectile re-anchor** | **Missing** | the wire never re-sends a position, so the sampler's "anchor every frame on the live position" and "translate the polyline by live − predicted(now)" (`DODGE-ALGORITHM.md:219-239`, `TrajectorySampler.cs:33-44`) have no wire equivalent. |
| **AoE telegraph (target/radius/delay)** | **Available but irregular** | `Aoes2` (161) with per-shape decoding; `Aoes` (157) legacy. |
| **Lasers / sweeps** | **Available** | geometry + duration + target as in §2.5. |
| **Status effects** | **Available** | stat 78/79, 9-byte entries (§2.1); sufficient for slow/paralyze/confuse state. |
| **Collision grid** | **Available, decoded and published** | `Tiles` (10), delta/RLE (`CLIENT-FINDINGS.md:748-775`); the probe now publishes a windowed block (`COLLISION-GRID.md`). The `Tilemap.NoWalk` half is client static data, not on the wire. |

**Bottom line.** A plaintext tap gets *all the inputs the server sends*: local id and 5 Hz
position, every entity's id/type/HP and 5 Hz position, every projectile's complete spawn record,
AoE/laser/sweep telegraphs, and status effects. What it does **not** get is the client's local
simulation: per-frame positions between ticks, the projectile's position after spawn, the
`ProjDesc` parameters, exact LCG jitter, live anchor correction, and owner/target positions above
5 Hz. Reconstruction is therefore **complete for slow, straight/wavy projectiles and 5 Hz enemy
state**, and **partial for fast/curved/homing/anchored projectiles and sub-tick geometry** — strictly
less than the in-process `TrajectorySampler`, which calls the game's own virtual `GetPosition` and
re-anchors on the live `Projectile.Position` every frame.

**Latency.** A tap that hands the bytes to a host on the same machine adds no network leg to
*observation*: that host sees a spawn or tick when the client's receive loop does (a remote host
adds its own hop). Deadlines are dominated by (a) the 200 ms tick quantisation of position/HP,
(b) prediction error over flight, (c) the escape round trip. Measured:
`ProjHit`→next `HealthUpdate` median **55.5 ms** (p90 98.1), tick **200 ms**, one-way **31 ms**
fast / **113 ms** slow, `Escape`→`EscapeAck` **290 ms** median (`TIMING.md:19-35`). Slow
projectiles (≥300 ms flight) are comfortably dodgeable from the wire; fast ones need the trajectory
model above, not just the packet.

---

## 7. Concrete risks, and the cheapest experiment for each

| # | risk | why it bites | cheapest experiment |
|---|---|---|---|
| 1 | **Delta-stream application** | one mis-sized stat desynchronises the rest of the packet; unknown DataType/Item/Marks are the known traps (`UpdateScan.java:26-47`), and `ReadBool` is `== 1`, not `!= 0` (`ByteReader.cs:89-92`) | Run `proxy/work/decode_update.py` on `proxy/work/logs/events-*.jsonl`; accept only walks where `end == len(payload)`. Already 716/716 exact for one capture (`REPORT.md:430, 489-494`); repeat on every capture and require 100%. |
| 2 | **Spawn before owner** | first shots of a new enemy are silently dropped if not buffered | Add the per-owner deferred queue (`World.cs:11028-11039`) to the replay model; count batches that reference an unknown owner and how long the owner takes to appear. Zero-cost on existing captures. |
| 3 | **Trajectory-family coverage** | straight-only prediction is silently wrong for wavy/curved/boomerang; the client itself warns this failure is invisible (`DODGE-ALGORITHM.md:152-170`) | Compare a reimplementation against the existing recorder: `TrajectorySampler` already logs per-projectile samples and `SolverHarness` replays them. Measure per-family error and the straight fraction (`Phase2Report.cs:178-180`). |
| 4 | **LCG shift constants / boomerang divisor** | exact spawn jitter and turnaround range; `CLIENT-MAP.md:3142-3152` and `:3133-3141` flag both as unknown literals | Read the three shifts out of the IL of `LinearCongruentialGenerator.Initialize` (static, no game run) and the divisor out of `ProjDesc.cs:1208`; confirm with one live boomerang. Static first; one live run only if the IL keeps the constants obfuscated. |
| 5 | **5 Hz position quantisation / missing velocity** | enemies that change direction inside a tick are mis-predicted; a stationary enemy emits nothing | Replay a capture: for each object with stat 75, histogram the inter-sample gap and the fraction of ticks with no position. If the gap is exactly the tick, extrapolation is the only option and its error is measurable against the next sample. |
| 6 | **Local id race** | `OwnCharacterId` appears only on full dumps (9 packets in a 4-hour capture, `PlayerLocator.java:15-20`); waiting for it is too late | Decode `MapInfo.PlayerId` per world (`decode_mapinfo.py`) and cross-check it against the HP-matched object for every world; require 100% agreement before trusting it. |
| 7 | **Age/clock anchoring** | the wire has no fire timestamp; the client starts `_startTime` at receipt (`Projectile.cs:670`), so a host that uses its own receipt time is correct only if the tap is co-located | Use the C→S `ProjectilesAck` (`ProjectileId`, `Time`, `Position` at `World.cs:10989`) to compare the host's predicted local player position/age against the client's own clock at the same instant. Log residual; the ack is already in the capture stream (`TIMING.md:617-638`). |
| 8 | **`HitsPlayer` / own-shot exclusion** | without it, the player's own muzzle spawns are 50%+ of apparent threats (measured in `TrajectorySampler.cs:102-118`) | Derive `hitsPlayer` from `OwnerId`'s type (`is Enemy && !Friendly`) and `playerOwned` from `OwnerId == localPlayerId`; validate by checking that every C→S `ProjHit` with `PlayerProj=false` names the local id (`TIMING.md:664-694`). |

