# StateProbe — the working hook: wire capture, input discovery, and live steering

**Status: measured working on the installed 5.9.0 client, 2026-12-08.** This is the
instrument the autododge work was waiting for. It is not a finished hook: it is the
three primitives the rest of the hook is built from, each with a self-check.

| primitive | how it is proved |
|---|---|
| **frame tick** | an IAT detour on `QueryPerformanceCounter`, filtered to a measured once-per-frame return address; the log reports the rate (58.9 Hz on 5.9.0) |
| **wire** | `send`/`recv` are hooked **by ordinal** (5.9.0 imports them as WS2_32 ordinals 19/16); complete Telepathy frames are copied to a ring and logged, and `wire_census.py` counts them |
| **player state** | the client's own `Move` (0x4a) frame carries its position; `GmHealthUpdate` (0x46) carries health. No memory offsets are involved |
| **steering** | `MoveAngle` is located by a behavioural differential scan, then written every frame; the client's own `Move` packets are the witness (commanded π/2 moved +Y with residual **−0.0000 rad**) |

## What was measured

Run `hook\obj\native\state-20261208-040901` (wire, 46 s in the Nexus):

```
client->server 621 frames: 0x4a Move 5.0/s, 0x53 UpdateAck 5.0/s, 0x40 ProjectilesAck 2.0/s
server->client 502 frames: 0x01 Update 5.0/s, 0x56 Projectiles 2.0/s, 0x82 RemoveLight 1.2/s,
                           0x117 AllySweeps 0.15/s
```

Run `state-20261208-040705` (discovery + live steering):

```
delta: 1152 phase-1 candidates, 7 pass the W-A-S pi/2 test
discover FOUND (delta) moveangle=0x2277cca0238 copies=7
cmdAngle=1.5708 -> moved +10.6 units, actual 1.5708, residual -0.0000
cmdAngle=4.7124 -> moved  13.3 units, actual -1.5608, residual  0.0100
```

## The two discoveries that make it work

**1. Steering can be found by behaviour, not by layout.** The 5.8.2 decomp says
`GameInput` is `[Moving(bool)][...][MoveAngle(Angle: one float)][MoveSpeed(float)]`, and
that `MoveAngle` sits 10 bytes after `Moving`. **On 5.9.0 those relative offsets did not
verify** — a one-pass scan for `[MoveAngle-10]==1 && [MoveAngle+4]==1.0f` produced
hundreds of animation values and not the input object. What does hold is the *behaviour*:
holding W, then A, then S changes the field by exactly ±π/2 each time, because the four
keys are orthogonal. The scan keeps addresses whose float satisfies
`||wrap(v2-v1)| - π/2| < 0.05` for two consecutive key changes, which leaves a handful of
copies (3–7) and no animation floats. Treat the behavioural test as authoritative and the
decomp layout as a prior.

**2. The frame anchor is the right write phase.** `DesktopInput.Update` runs after the
integrator, so a write must land after the poll and before the next integrator. Writing at
the `QueryPerformanceCounter` frame site does exactly that, and the character follows the
commanded angle with a residual of 0.01 rad or less. Writing `MoveAngle` alone is enough
**while a movement key is held** (the poll then keeps `Moving`/`MoveSpeed` alive); the
probe holds one key for you. Steering therefore needed the game focused.
**Superseded, fifth session (2026-12-09):** the live actuator is now the client's own
movement integrator (`hook=1`), which is detoured at its entry and given
`MoveAngle`/`Moving`/`MoveSpeed` directly. No key is synthesised, so neither the focus gate
nor a held key is part of live steering any more. The frame-anchor write survives only as a
fallback for a run whose hook failed; the `focusguard` key now applies to discovery and
watch mode, which still press keys to find and calibrate the field. See
[DIRECT-CALL.md](../../../../docs/hook/aot/DIRECT-CALL.md).

## Usage

Both binaries live in `bin/`; build with `.\build.ps1` (MSVC, `/W4 /WX`).

The probe reads `drelay-state.ini` from the directory the DLL is loaded from
(env `DRELAY_STATE_*` overrides it). A live run is:

```powershell
# write a run ini next to the DLL: log=..., frameriva=0x2c60e5, discover=1, live=1,
#                                  hook=1, hookrva=0x45b350
$g = ..\..\agent\Enter-World.ps1 -DllPath .\bin\DrelayState.dll   # attach/launch, wait for a world, inject
# wait for the log's "discover FOUND (delta)" -- discovery is still needed for the
# MoveAngle copies and for watch mode, not for live steering
..\..\agent\Steer-Live.ps1 -Angle 1.5707964 -Seconds 2             # drive it through shared memory
..\..\agent\Steer-Live.ps1 -Read                                   # player x/y, addresses, counters
..\..\agent\Steer-Live.ps1 -Stop
..\..\agent\Walk-To.ps1 -X 105 -Y 141.9 -Tolerance 1.0   # closed loop: read, steer, arrive
```

The decision-host seam is the shared block `drelayState` (layout documented in
`Steer-Live.ps1` and in `StateProbe.cpp`'s `Shared`). The probe publishes `playerX`,
`playerY`, `health`, `moveSeq`, `steerWrites` and — since the dodge port — the player's own
input (`inputAngle`/`inputMoving`/`inputSpeed`/`inputValid`, read at the integrator's entry
before it writes anything). The host writes **`cmdAngle`** (float), **`cmdSteer`** (int) and
**`cmdScale`** (float, the `MoveSpeed` multiplier; `<= 0.05` means the managed `Stop`, which
clears `Moving`). That is the whole interface: a solver only has to say where to walk and how
fast the step is. `cmdSteer` is applied by the movement-integrator detour, so it works with the
client unfocused.

`steerkey` selects which key discovery/watch hold when no `Moving` byte was found (default
`w`; the agent scripts use `d`, so a commanded north/south/west cannot be confused with the
key's own direction). The scan keeps up to **64** addresses (`STEER_COPIES`) and the frame
fallback writes every one it found; the count is published as `steerCopies`.

## Modes / ini keys

| key | meaning |
|---|---|
| `log` | output log path (default beside the DLL) |
| `frameriva`, `frameriva2`, `framefnsize` | QPC frame site; `framefnsize` matches any return address inside a function (used by the offline host) |
| `window` | snapshot interval, seconds (default 2) |
| `seconds` | run limit (0 = until unloaded) |
| `capture` / `dumpwire` / `dumpwirelimit` / `hexbytes` | wire parsing / per-frame hex dump / cap / bytes per line |
| `discover` | run the differential scan after `discoverdelayms` |
| `live` | accept `cmdAngle`/`cmdSteer` from the shared block (skips the one-shot steer test) |
| `steer`, `steerangle`, `steerseconds` | one-shot steering validation |
| `steerkey`, `steerspeed`, `movespeedoffset` | held key (discovery/watch), speed to write, MoveSpeed offset (only used when the layout was confirmed) |
| `spawnlog` | write one line per accepted spawn and the reason for each rejected 0x56 frame (default 0; the operator script sets 1) |
| `hitlog` | write one `hit` line per accepted `ProjHit` (0x66) and the reason for each rejected one (default 0; the operator script sets 1) |
| `focusguard` | discovery/watch only: take the game's own window back when it is not foreground (default 1). Live `cmdSteer` no longer needs it |
| `hook`, `hookrva` | detour the movement integrator (default `hook=0`, `hookrva=0x45b350` on 5.9.0) so live steering can write `GameInput` with no key |
| `sceneoff`, `inputoff`, `angleoff`, `movingoff`, `speedoff`, `playeroff`, `posxoff` | the measured `World → GameScene → GameInput`/`Player` layout the hook reads (5.9.0 defaults) |
| `calldt` | `dt` used by an explicit `cmdCall` (default 1/60) |
| `aim`, `aimassistoff`, `aimassistval` | **auto-aim**: write `Player.AimAssist` (default offset `0x790`, value `100`) at the integrator entry so the client's own cone `min(AimAssist*pi/20, pi)` is a full circle. The shipped `AimbotSystem.FindTarget` then selects, and `Player.Shoot` aims, unchanged. `aimassistoff=0` disables. A readback outside `[-0.001, 20]` is refused, not written through |
| `fire`, `shootingoff` | **attack actuator**: hold `GameInput.Shooting` (default `+0x178`) true every logic tick at the integrator entry, before the client's own read of it, so the attack path runs on an unfocused window too. `attackingoff` (default `0x84B`) is the `Player.Attacking` readback the probe reports as the witness |
| `aimtargetrva`, `aimtargetoff` | the `AimbotSystem` static target for the aim witness: `*(*(base+rva)+off)` (default `0x5BE1140`/`0x10`); `0` disables the read |
| `watch`, `watchms`, `watchaddr`, `watchpos`, `watchposonly`, `objdump`, `objoff` | the hardware-watchpoint discoverer and its object dump |
| `syntheticphaserva`, `scanlo`, `scanhi` | offline host mode: phase cell and scan range |

## Safety rules this encodes

- Every read of game memory is under SEH; every steer write is under SEH, and a fault
  turns steering off instead of killing the client.
- **Nothing is written to the game unless the behavioural test found the field.** The first
  live session skipped that gate and wrote through a false positive; the client died. That
  is the lesson the code now enforces.
- Keys are released on every exit path (`ReleaseAllKeys`), and the steer test reports the
  displacement it actually observed rather than assuming the write worked.
- Live steering writes only the three input fields obtained from the integrator's own
  disassembly, on the client's own thread, under SEH; a failed write is recorded, not fatal.
- The wire accumulator is serialised: the synthetic host (and a real client) can call send from more than one thread, and an unsynchronised accumulator underflowed a frame length into a memmove of 0xFFFFFFFFFFFFFFFF. It was intermittent and looked like a probe fault; it is fixed, and the offline host now runs the discovery path 8/8 clean.
- All IAT slots are restored on unload and the log says so.

## Projectiles: the first world-state channel

`Projectiles` (0x56) is decoded **in the DLL** and published to a second shared block,
`drelayProjectiles`, as a ring of 256 spawn records (position, angle, spread `amount`/`angleGap`,
owner, startId, index, damage, flags). A frame is accepted only when the walk consumes it
exactly for its normal projectile array. The aoe tail that follows that array is not walked
(the `AoeProjectile` bomb block is unreversed), but it no longer discards the frame: the
normal projectiles are published and the tail is logged as `AOE-SKIP`. That matters in a
dungeon — 45 of one capture's 379 frames carried an aoe tail. The record layout is pinned by
`static_assert` in `StateProbe.cpp` and read by
[`../../agent/Read-Projectiles.ps1`](../../agent/Read-Projectiles.ps1).

The offline reference is [`../wire_projectiles.py`](../wire_projectiles.py): it decoded
**6 654 of 6 697** relay frames, and the one field the prose table got wrong (`AngleGap` is a
float, not a u8) was corrected in `WIRE-STATE-SPEC.md`. `Test-StateProbe.ps1` pins one real
5.9.0 frame (x=117.851, y=116.113, angle=0.98419) through the synthetic host, so the C++
walk and the Python walk are the same walk. Live: 12 spawns in 25 s standing in the Nexus,
0 rejected, and a 46 s dungeon capture decoded 214 spawns with 5 rejected (that build did not log why; spawnlog does now).

With `spawnlog=1` (what the operator script sets) every accepted spawn is also written
as one durable line — `spawn t=HH:MM:SS.mmm owner=... pos=(x,y) angle=... amount=... player=(px,py)`,
and a rejected frame logs its reason. The ring is in-memory and dies with the client; a
capture whose records matter must have the lines.

The other half of a capture is the hit: `ProjHit` (0x66, client→server) names the
`ProjectileId`, which is the spawn's `StartId + bulletIndex`. The committed joiner
[`../hit_join.py`](../hit_join.py) matches the two and reports flight time, distance and
average speed — the first calibrated projectile-speed input the wire can give.

`ProjHit` is decoded **in the DLL** and published to a fourth shared block, `drelayHits`, as
a ring of 256 hit records `{qpc, projectileId, objectId, playerProj}` (header 48 bytes). The
field order is `WIRE-STATE-SPEC.md` §2.7 (`Time` varint → `ProjectileId` → `ObjectId` →
`PlayerProj` bool), and a frame is accepted only when the walk consumes the payload exactly —
a trailing byte is `hit REJECT why=trailing` and publishes nothing. The record is the wire's
only *removal* evidence: `DodgeHost` prunes the wire model's bullet it names and measures its
own prediction at that instant. `hitlog=1` writes one durable
`hit t=HH:MM:SS.mmm pid=... oid=... playerproj=... player=(x,y)` line per hit and adds
`hits frames=... hits=... rejected=...` to the periodic summary; `PlayerProj=0` is an enemy
shot that hit the local player, `PlayerProj=1` is the player's own shot hitting something.
`Test-StateProbe.ps1` pins one real 5.9.0 capture frame (pid 123671, oid 454238, `PlayerProj`
false) through the synthetic host.

## Projectile memory walk (`projmem=1`) — live positions, not predictions

`Projectiles` (0x56) is a spawn, never a position, so the wire can only predict where a
bullet is. The old JIT hook read the live `Projectile` objects instead
(`SensorRead.cs` walked `World.GameObjectLayer.Children`; `TrajectorySampler.cs` read
`Projectile.Position`). This is that read, natively and without reflection, on the AOT
build where no type name survives.

**How it finds the layer on an obfuscated image.** `World -> Player` (+0x3E8) and
`Node.Position` (x at +0x148, y at +0x14C) are measured facts (`DIRECT-CALL.md` §3, corrected
by the first live run — reading +0x14C as x returns the bullet's y). The player is itself a
child of the game-object layer, so the probe scans `World`'s own field space for a container
whose `List<Node>`/`Node[]` **contains the player pointer**, and cross-checks the player
node's position against the client's own `Move` packet. A wrong offset fails both witnesses.
A second, weaker witness (an element positioned where `Move` says the player is) still finds
the layer when `World.Player` itself is at an unexpected offset. The winning
`layeroff`/`listoff`/`listmode` are logged and can be pinned in the ini. The position field is
also calibrated against the `Move` sample on every discovery (`posxoff CALIBRATED`), so a
build that moves it is found rather than misread.

**How it identifies a projectile without a type name.** The Projectile MethodTable is
**learned**: a wire spawn carries a position, and a node that was not in the layer on the
previous tick and appears within a few units of a *young* spawn announcement (age < 0.35 s,
`1.5 + 8·age` units) votes for its MethodTable. Votes alone are not enough — a static class
sitting at the spawn point collects them too, which is how runs 3 and B learned a class whose
positions never changed. So the walk also counts, per table, the frames in which one of its
nodes was seen to move, and a table needs **three** corroborating votes (run 7 learned a class
of ~50 moving characters from a single coincidental vote) plus `moved >= 3` to win; the vote
majority only applies as a fallback after ~600 walks without movement, and it may not fire
inside its own observation window (`PM_VOTE_WATCH_SEC`, 0.75 s after the table's first vote):
`moved=0` in the walk the votes are cast in only means "not read twice yet". The `LEARNED` line
carries `watched=`, so a fallback decision says how long the winner was watched. The
MethodTable's own `u32 flags, u32 baseSize` are range-checked, which is what rejects a World
field that merely looks like a pointer.

**The node and its announcement are matched in either order.** A predicting client can create
the projectile node before the spawn packet is decoded; the 04:13 run voted six times in one
burst and then never again, which is exactly that. New nodes are now held for 0.6 s and voted
when a matching young announcement appears (`projvote … delay=` says how late), and once every
2 s the walk reports `projmove moved/seen <mt>:<moved>/<seen> …` — which classes in this layer
actually move — so "the vote missed the moving class" and "this list has no moving class" are
distinguishable from the log. The line always includes the learned table, even when it is not
one of the three busiest movers: a learned entry with `0/N` over many seconds is what "the
bullets left this list" looks like (run 6 lost it from the top three this way).

**The vote gate reports its coverage.** While learning, the survey also prints
`projgate new=N near=M spawns=S votes=V min=D`: new nodes seen, how many fell inside a young
announcement's tolerance on first sight, announcements seen, votes cast, and the smallest
new-node-to-spawn distance. It separates "no spawns" (`spawns=0`) from "nodes are never near an
announcement" (`near=0`, large `min`) from "votes cast but too few" (`votes=near`), which is
what run 7 (880 spawns, 3 votes) could not answer. Run 9 is the positive case end to end: two
stray votes at 3.75 and 4.24 u were refused (below the three-vote bar), the zone change then
put six votes at `dist=0.00` and the walk learned the projectile class, publishing
`count == vel` for the rest of the run.

**The first announcement windows are spelled out.** The first twelve walks that see new nodes
within 15 u of a young announcement print
`projnear spawn=(x,y) ang=A n=K | 0xMT@D dir=(x,y) | …`: class, distance and unit direction of
each candidate. Runs 7 and 8 each learned a class the gate could reach while the class that
moved most never voted; this line is the data that decides the next matching rule (wider gate,
direction match, or `listoff=392`).

**The layer offsets are the default.** `layeroff=0x728 listoff=8 listmode=0` has been the
result of every run on this build, so a run verifies those offsets on its first walk (the
local player must be an element of the list) and starts armed in one frame; a pin that keeps
failing the witness falls back to the scan, and `layeroff=0` forces scan-first. Run B spent
45 s slicing a scan for an offset it already knew.

**What is published.** A third mapping, `drelayProjMem` (magic `DRPM`), a snapshot with a
sequence counter — not a ring: the host wants "where are they now". Header 128 bytes:
`magic`, `version`, `pid`, `seq` (odd = writing), `frames`, `count`, `state`, `mt`, `nodes`,
`layeroff`, `listoff`, `listmode`, `costUs`, `maxCostUs`, `spawnsSeen`, `votes`,
`playerX`, `playerY`, `zone`, then 512 records of 24 bytes: `x, y, vx, vy, mt, serial`.
`vx/vy` are the measured velocity between two walks (fractional-unit movement only; a larger
delta is treated as unknown rather than claimed as speed). The same summary is mirrored in
`drelayState` at `projState` 284, `projCount` 288, `projMt` 292, `projNodes` 296,
`projLayerOff` 300, `projListOff` 304, `projZone` 308, `projCostUs` 312.

**Version 2 adds the field half.** The header's last four ints (112/116/120/124) are the
node offsets the walk found — `hitsOff` (`Projectile.HitsPlayer`), `ownOff`
(`Projectile.PlayerOwned`), `damageOff` (`Projectile.Damage`), `radiusOff`
(`Projectile.Radius`) — and records grow to **48 bytes**: `x, y, vx, vy` (16), `radius` 16,
`speed` 20 (reserved 0), `lifetime` 24 (reserved 0), `damage` 28, `mt` 32, `serial` 36,
`owner` 40, `size` 44.  `radius` is the client's own `Projectile.Radius` (which
`UpdateRadius` computes as `Desc.Size * 0.2 * affix * quality`), `damage` is the node's rolled
damage, and `owner` carries HitsPlayer(bit0)/PlayerOwned(bit1)/IsAbility(bit2)/
LocalSeedDerived(bit3, not read), a "radius/damage valid" bit4, and an independent
"ownership pair valid" bit5.  Bit5 is what the host's own-shot filter reads, so a disc that
could not be read cannot disable the filter.
A version-1 reader still works against a version-2 producer only if it uses the version to
pick the stride — `ProbeMemory.cs` does (and refuses a version it does not know).

**How the offsets are found, not guessed.** The live NativeAOT layout is NOT the C# declaration
order, so nothing follows from anything else (2026-12-10 measured, see
`docs/hook/aot/HANDOFF-20261210-PROJDESC.md` §2):
* **radius** `+0x328`: a float equal to `0.2 * size` where `size` is a float the SAME object
  repeats (`SetSize` writes Size.X/Size.Y/ObjSize), adopted only when **two bullets with
  different sizes** agree on the offset — the node also carries a repeated `0.5` next to a
  `0.1`, which a one-size rule would wrongly accept. The search is billed per *distinct*
  bullet, not per read (see below), because one bullet is evidence for one size;
* **damage** `+0x510`: an `int` equal to a young 0x56 spawn's `dmg`, for two bullets with
  **different damages**;
* **owner** `+0x55E`/`+0x561`: a byte pair with `HitsPlayer XOR PlayerOwned`, where the first
  is 1 for every wire-announced shot and the pair reads `(0,1)` on a NEW bullet no
  announcement explains — the client's own predicted shot (never on the wire). The negative
  vote is only cast while the spawn ring is not saturated.

Every read is re-validated (radius in range, damage `1..65535`, XOR invariant), so a stale
pin publishes no owner bit.  All four offsets can be pinned with
`projradius`/`projdmg`/`projhits`/`projown`, and `projradiusk` overrides the 0.2 Size→radius
factor.  A run that adopts nothing leaves `rad=0 dmg=0 ownknown=0`, which is the honest "the
read did not fire"; the `objdump` blocks (now the whole class, `bytes=1472`) are the fallback
evidence. `projdump` emits `bullet-wire` for the first new node a young 0x56 announcement
explains and `bullet-nowire` for the first new node none explained — the own-vs-enemy diff,
labelled. `owner=`/`ownknown=` in the periodic line are the live coverage counts: own records
(`PlayerOwned`) published, and records whose ownership pair was read validly.

**The radius search is billed per DISTINCT bullet, and says what it is missing.** ONE BULLET
IS EVIDENCE FOR ONE SIZE ONLY, so re-reading a node cannot advance the two-size rule — and the
walk's first four bullets are the same four nodes on every walk until they die. The search used
to spend its budget on reads (600 reads at 4 per walk ≈ 150 walks ≈ 2.6 s live), which starved
it in three of nine runs on 2026-12-10 (`radiusoff=0x0` for a whole session, the host on
`--bullet-radius`). It now keeps a node hash (`PM_RADIUS_SEEN`) and a `PM_RADIUS_SCANS_MAX`
*of distinct bullets* (20 000, ~1.5 min at 4 per walk), so a same-size opening volley no longer
closes the window, and a zone change reopens it. `disc=<best>/<scanned>` on the periodic line
is the search's progress: `disc=1/n` means one size only, `disc=0/n` means no float repeated.
When the budget is finally spent without an adoption, `projdisc …` lines name the top candidate
offsets and the sizes behind them, so a run is never silent about it. The relation itself is
compared with a 1e-4 relative tolerance rather than float equality: the measured build computes
`Size * 0.2f` exactly, but one affix or quality factor that is not `1.0f` would change the low
bit and nothing else.

**The move survey is O(n), not O(n²).** The once-per-2-s `projmove` diagnostic used to match
every node against every pointer in the previous 2 s snapshot — up to 1024×1024 comparisons,
plus 2 checked reads per node. That was a periodic hitch in its own right. It now hashes the
previous snapshot once (4096 open-addressed slots) and reads with `ReadFast`, so its cost is
linear and syscall-free.

**The zone generation (`+104`).** Starts at 0, becomes 1 on the first layer the walk adopts,
and rises when the `World` is replaced **or** when the layer object / child `List` the walk is
reading is replaced. It is the layer's *objects*, not the child array: a `List` reallocates
its array as the zone fills (run 10 grew 371→786 nodes) and that is not a zone change. The
periodic `projmem state=... zone=N` line and the `projmem world changed ... zone=N` line carry
it, and `projmem layer changed (zone=N container=... list=...)` names the same-World form.

**Where it runs.** On the client's own logic tick, from the movement-integrator detour
(`hook=1`), which always has `World*` in hand; the QPC frame anchor is the fallback for a
run whose integrator hook failed. That is the only thread a managed-heap read is allowed
from, and every read is inside SEH (a fault aborts that tick's walk and is counted).
Measured cost on the fabricated graph: tens of microseconds per walk.

**The frame budget: checked reads for unearned addresses, `ReadFast` for the steady state.**
`ReadField` asks `VirtualQuery` whether an address is committed and readable before it reads.
That is the right guard for the layer scan's *candidates*, which the probe has not earned — a
bad candidate in a committed private region once stalled the discovery thread. It is the wrong
guard for the steady state: `VirtualQuery` takes the process address-space lock, measured here
at **0.44 µs quiet and 9.7 µs with four allocator threads churning**, and inside the client
the walk's own cost log put it at **~60-100 µs** (`costus` was ~200 µs per bullet with 3
checked reads and ~420 µs with 4). The 2026-12-10 21:18 run paid 4 of them per bullet per tick
(plus ~8 per tick on the input path and ~1 200 every 2 s in the move survey) and the walk grew
to **30-118 ms per tick** at ~100 bullets — the game tick fell from 56/s to 19/s. So every
steady-state reader now uses `ReadFast` (SEH only, no syscall): `PmResolve`'s per-tick chain
walk (`PmObjectMtFast`), the player read, `PmFieldFill`'s whole-node and four field reads, the
move survey, and the integrator's input read/write. The checked read remains for discovery, the
pin verification, and the dumps — addresses the probe has not earned. `chk=<n>` on the periodic
line counts checked reads since the previous snapshot: **after learning and layer resolve it
must be 0**, and `Test-StateProbe.ps1` asserts that. A nonzero `chk` on a steady-state walk is a
syscall back in the frame budget, whatever added it.

**A zone change replaces the `World` object.** The integrator is then called with a *new*
pointer and the old object is freed, so the pointer is refreshed on every tick (debounced
over two ticks) instead of latched once. On a change the walk drops the previous-frame node
set (those pointers belong to the old zone), re-reads the layer at the same offset and
keeps the learned MethodTable, which is per-process. It logs `projmem world changed ...`.
A zone change does **not** always replace `World` (run 6 returned to the Nexus with the same
pointer); the layer at the same offset then simply holds the new zone's nodes and the walk
follows it without a hint — `nodes=` and the bullets change, `frames=` keeps rising.

**Identity across ticks is published.** `serial` is the node's `+0xD0` value: measured unique
across the nodes of one class at one tick (run 6: 1866-1869; run 7: 515/520/524; run 8:
347/349), stable over a node's life (run 8: the whole node unchanged over 20 walks; run 9: a
moving bullet kept 1457), and **repeated across a zone transition** (run 9: 1457/1458 in two
consecutive zones) — so it is a zone-scoped key, and the generation above is what says the
zone changed: a consumer keys on `(zone, serial)`. `+0x15C` is refuted (`1.0f` in the 03:4x
runs, `0x3f3f7a32` in run 6, `0x3f67d101` → `0x3f800000` in run 9) and is read only as a
tripwire. The dump trio (`bullet-first`/`bullet-peer`/`bullet-later`) is what produced these
facts and stays in the probe for a new build.

| key | default | meaning |
|---|---|---|
| `projmem` | 0 | enable the walk |
| `projfind` | 1 | scan for the layer if the pin does not verify |
| `layeroff` / `listoff` / `listmode` | `0x728` / 8 / 0 | the layer layout, verified by the player witness on the first walk; `layeroff=0` = scan-first |
| `listmode` | 0 | 0 `List` field, 1 `Node[]` field, 2 `List` at `World+layeroff` |
| `projmt` | 0 | pin the Projectile MethodTable instead of learning it |
| `nodexoff` | 0 | the node position offset (0 = `posxoff`, `0x148`; auto-calibrated against the client's `Move` sample) |
| `projidoff` | `0x15C` | the first-bullet line's tripwire offset — refuted (per-zone float, not an id) |
| `projserialoff` | `0xD0` | the node's zone-scoped serial, published in the record (`ser=` in the evidence line) |
| `projmax` / `projstride` | 512 / 1 | record cap, walk every Nth tick |
| `projhits` | 0 | pin the node offset of `Projectile.HitsPlayer` (0 = discover it from the announced/unannounced contrast) |
| `projown` | 0 | pin the node offset of `Projectile.PlayerOwned` (0 = `projhits + 3` when `projhits` is pinned, else discover it) |
| `projdmg` | 0 | pin the node offset of `Projectile.Damage` (0 = discover it; adopted only when the int equals the wire spawn's damage) |
| `projradius` | 0 | pin the node offset of `Projectile.Radius` (0 = discover it from the `0.2 * size` relation) |
| `projradiusk` | 0.2 | `size` → collision radius factor (`Projectile.UpdateRadius`) |
| `projdump` | 0 | dump the whole learned class (`0x5c0` bytes) for `bullet-first/peer/later` and the labelled `bullet-wire`/`bullet-nowire` pair per zone |
| `worldaddr` | 0 | absolute `World*` (the offline host's seam) |

Offline, `Test-StateProbe.ps1` builds the same shape in `StateHost --world` (World at
`+0x3E8`/`+0x400`, a `List` at `+0x18`, nodes with their position at `+0x148`) and checks
that discovery finds those exact offsets, that the MethodTable is learned from the wire, and
that a moving node is published with its measured velocity — including a run where
`World.Player` is deliberately wrong, which only the position witness can survive. Each spawn
also creates a **decoy** node of a different MethodTable at the same position that never
moves: the shape that fooled runs 3 and B. The learned filter must be the class whose nodes
move (`moved>=3`), not the more-voted decoy.

Four more scenarios pin the parts a live run is slow to reproduce: `SH_WORLDHOOK=1` drives
the walk from a real detour on a host function with a `World*` argument (the game path, not
the frame-anchor fallback), and `SH_WORLDSWAP=1` then hands the detour a **second** World
object partway through — the zone change that blinded run 3. `SH_LATESPAWN=1` creates the node
~150 ms *before* announcing it, the ordering the 04:13 run showed: the vote must come from the
held node (`projvote … delay=`) and the moving class must still win. `SH_FROZEN=1` (with
`SH_NODECOY=1`) freezes the bullets, so the log must say `vel=0` and
`projmem vel NONE: ... (… same=…)` rather than staying silent, and the vote fallback there is
the negative control for the observation window: it must log `moved=0 watched=≥0.7s`, i.e. it
may not decide in the walk the votes arrive in; its `projgate` line must also report coverage
(`spawns>0`, `near>0`). A pinned layer is checked
both ways: a good pin arms with `pinned layer verified … (no scan)` and no `projfind FOUND`,
a wrong pin falls back to the scan.

The FIELD-READ scenarios are separate and each is a negative control as well as a positive
one: the plain world run must adopt the disc and the damage (`projfield radius=+0x328`,
`projfield damage=+0x510`) and never the ownership pair (no own shot there); `SH_OWNPROJ=1`
makes every third shot the player's own and never announces it, so the pair must adopt
(`projfield owner hits=+0x55e owned=+0x561`) and the records must carry `PlayerOwned`;
`SH_NOOWNER=1` (zero-filled owner bytes) must publish everything with `ownknown=0`;
`SH_NOFIELDS=1` (no disc, no damage) must publish everything with `rad=0 dmg=0`; and a
`DRELAY_STATE_PROJHITS=0x160` pin against the zero-filled object must read `(0,0)` and stay
`ownknown=0`. The fake also carries the live node's trap — a repeated `0.5` next to a `0.1`,
which is also `0.2 * 0.5` — so a one-size radius rule would be caught here.
`SH_SAMESIZEHEAD=1` is the starvation control: the first ten bullets share one size and only
the later ones differ, so a search that billed reads (rather than distinct bullets) would
spend its budget before the second size exists. It must still adopt
(`projfield radius=+0x328 … 2 sizes`, `disc=2/n` with `n` just past the head) and must not log
`projdisc budget spent`. Every run's periodic line carries `disc=<best>/<scanned>`, so even
`SH_NOFIELDS` says `disc=1/n` (the trap) instead of going quiet.

**Velocity evidence in the log.** `projmem state=... count=N vel=M` says how many published
bullets carry a measured velocity *on that frame*; `projmem vel ok n=... at=(..) vel=(..)
max=..` is the first real measurement (not record 0 — the first bullet of the first frame has
no previous position yet, which is why the older `projmem bullets` line could look empty);
`projmem vel NONE` appears after ~2 s of bullets with no measurable velocity and names the
gate that rejected them (`prevmiss`, `jumps`, `dtzero`, `same`).

## Auto-aim and the attack actuator (`aim=1`, `fire=1`) — 2026-12-11

**Accepted live the same day**: `aim state=1` with the field holding `100.0000` on every
world snapshot, the client's own `AimbotSystem` selecting 10 distinct targets, the
client's `Player.Attacking` 1 on all 53 world snapshots while the pre-write `Shooting`
read 0 on all of them (the unfocused case), and 56 own-projectile hits. Evidence:
`hook/obj/native/aim-20261211-173006/verdict.txt`.

The client ships the aimbot; the only thing that keeps it from selecting anything is
`Player.AimAssist`, the gear affix the cone `min(AimAssist * pi / 20, pi)` is built
from. The probe writes that one float wide (`aim=1`, `AimAssist +0x790`, value 100)
on the client's own logic tick, and the shipped `FindTarget` / `CalculateAimAngle` /
`Player.Shoot` do the rest. `fire=1` holds `GameInput.Shooting` (`+0x178`) at the
integrator's entry — in front of the client's own read of it in the same call — so
the attack path fires on an unfocused window, where `DesktopInput.Update` has just
cleared the byte. Both are two fields, no code patch, and both are asserted every
tick (a gear change rewrites `AimAssist` through `RecalculateAimAssist`).

The measured derivation, the log lines and the failure branches are in
[`docs/hook/aot/AIM-AND-FIRE.md`](../../../../docs/hook/aot/AIM-AND-FIRE.md). The
short version: the fields were found from the integrator and the frame path, not
assumed from 5.8.2 — `World.Update` calls `AimbotSystem.UpdateTarget` at
`0x450e20` (→ `0x42f140`), which calls `FindTarget` (`0x42de80`), where
`movss xmm0,[rsi+790h]` is multiplied by `pi` (`0x54fae78`) and divided by `20`
(`0x54fae7c`) before the `pi` clamp.

Evidence the run writes:

```
aim: Player.AimAssist (+0x790) was 0.0000, wrote 100.0 -- ...
aim: the client's own AimbotSystem selected a target at 0x...   <- the live witness
aim state=1 off=0x790 value=100.00 readback=0.0000 writes=1 target=0x... player=0x...
fire: GameInput.Shooting (+0x178) held true at the integrator entry (it was 0); ...
fire: the client's own Player.Attacking (+0x84b) became 1 ...    <- the client consumed it
fire state=1 off=0x178 writes=390 shootingIn=1 attacking=1
```

`aimtargetrva=0` turns the target witness off; `aimassistoff=0` or `fire=0` turn the
writes off. `hook/tools/agent/Read-Aim.ps1` reads both states from `drelayState` and
`Set-AimbotSetting.ps1` flips the persisted `Prefs.enable_aimbot` gate.

## What this does not do yet

- **Call the client's own `ProjDesc.GetPosition`.** The live positions are read now (above),
  and the collision disc/damage/ownership are read from the node; what is still unwired is the
  descriptor itself, which is what would make curved/homing families predictable rather than
  merely observed. The live layout does not keep the `ProjDesc` next to the booleans, so it
  needs its own discovery (`HANDOFF-20261210-PROJDESC.md` §2 lists what is measured).
- **Steer while another window is foreground.** Done by the direct actuator: live
  `cmdSteer` writes `GameInput` at the integrator's entry, so no key is held and the focus
  gate is never consulted. The keyboard path survives only in discovery/watch.
- **Run the dodge solver.** That is the decision host, which this probe's shared block is
  the seam for.

## Offline test

```powershell
.\Test-StateProbe.ps1     # the checks: framing, parsers (Move/HealthUpdate/Projectiles),
                          # frame band, four-phase scan, Moving-byte offset, slot restore,
                          # the projectile memory walk against a fabricated world
                          # (ownership run + wire damage, full-class dumps, own-shot record,
                          #  the zero-filled negative control, no-descriptor control), and the
                          # auto-aim/attack-actuator fixture (write order, counters, the
                          #  refusal control, and the client's own Attacking readback).
```

## Direct call (2026-12-09)

The probe can **call the client's own movement function** instead of synthesising keyboard
input -- and, after the `feat/aot-direct-call` merge, that is how live steering works. The
method and the measured addresses are in
[docs/hook/aot/DIRECT-CALL.md](../../../../docs/hook/aot/DIRECT-CALL.md); what is here is
the instrument.

| piece | what it does |
|---|---|
| **watchpoint** (`watch=1`) | arms Dr0-Dr3 on the discovered angle copies (and, with `watchpos`, on player-position hits), catches `EXCEPTION_SINGLE_STEP` in a VEH, and logs every distinct `Rip` with its register file -- the read is the movement integrator, the write is the input poll |
| **object dump** (`objdump=1`) | dumps the object around the discovered field, held vs idle, so the layout can be read offline |
| **integrator detour** (`hook=1`, `hookrva=0x45b350`) | MinHook detour; `this = World*` is captured at entry and `GameInput` is resolved through `World+0x278` -> `GameScene+0x2D0` |
| **drive** (`cmdSteer=1`, `cmdAngle=A`, `cmdScale=S`) | every logic tick writes `MoveAngle +0x184`, `Moving +0x17B`, `MoveSpeed +0x170`, then lets the client's own call run. This is the live actuator: no key, no focus. `cmdScale` is the solver's `SpeedScale` (the `MoveSpeed` multiplier); at or below `0.05` it is the managed `DodgeCommand.Stop` and the probe writes `Moving = 0` |
| **input read** (`hook=1`) | at the same entry and *before* any write, reads the player's own `MoveAngle`/`Moving`/`MoveSpeed` and publishes them with a `valid` flag. This is the AOT replacement for the managed adapter's reflection read (the dodge's intent source), and the read-before-write order is what stops the probe from reading its own command back as the player's intent |
| **call** (`cmdCall=N`) | at the frame anchor: set the input, invoke the trampoline with `calldt` (default 1/60), clear `Moving`. N explicit calls; the displacement is measured from the client's own Move packets |
| **wall picker** | before a watch, tries W/A/S/D and keeps the direction that actually moves (a wall looks exactly like a broken write) |

The shared block gained the direct-call fields after the older ones: `worldPtr` (200),
`gameInputPtr` (208), `hookState` (216), `hookHits` (224), `cmdCall` (232), `callCount` (240),
`driveWrites` (248), `lastAngle`/`lastMoveSpeed`/`lastMoving` (256/260/264), `playerPosOk` (268);
the steering diagnostics `steerCopies`/`focus`/`held` moved to 272/276/280, and the projectile
summary to `projState` 284 … `projZone` 308/`projCostUs` 312. The dodge's input channel is
appended at 320-336: `inputAngle` 320, `inputMoving` 324, `inputSpeed` 328, `cmdScale` 332,
`inputValid` 336. Hosts:
`hook/tools/agent/Drive-Live.ps1` (`-Read|-Drive|-Call|-Cardinals|-Stop`) and the unchanged
`Steer-Live.ps1`, whose `cmdSteer` now reaches the same keyboard-free actuator.

Three operational facts learned the hard way: keep a watch window short (2 s) and never write
while watching; do not trust a stale address (a collection moves the objects, and an
out-of-process read of the old address fails with `error 299`); and a movement test must try all
four cardinal directions before believing anything.
