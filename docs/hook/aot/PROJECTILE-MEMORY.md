# PROJECTILE-MEMORY — reading live projectiles from the 5.9.0 client

**Date:** 2026-12-09. **Branch:** `feat/autododge`. **Status:** the reader is built and
proven offline against a fabricated object graph; **one live dungeon run is the missing
evidence**. This page is the design, the algorithm and the reading instructions for that run.

Read with: [`HANDOFF-20261209-AUTODODGE-LIVE.md`](HANDOFF-20261209-AUTODODGE-LIVE.md) §4 (why
the wire cannot answer "where is the bullet"), [`DIRECT-CALL.md`](DIRECT-CALL.md) (the
measured `World → Player → Position` chain this builds on),
[`WIRE-STATE-SPEC.md`](WIRE-STATE-SPEC.md) §2.4/§4 (what the spawn packet does and does not
carry).

---

## 0. One page

The dodge has been steering at **predicted** bullet positions: `Projectiles` (0x56) carries a
spawn and nothing after it, so `DodgeHost` extrapolates a straight line at one average speed.
The old JIT hook did not predict — it read the live `Projectile` objects
(`SensorRead.cs` walked `World.GameObjectLayer.Children`, `TrajectorySampler.cs` read
`Projectile.Position` and called the game's own `ProjDesc.GetPosition`).

This change rebuilds that read natively, in `hook/tools/native/StateProbe`:

- **the layer is discovered** from the `World*` the integrator detour already captures, by
  scanning `World`'s fields for a child collection that **contains the player object** and
  whose player node sits where the client's own `Move` packet says it does;
- **the Projectile MethodTable is learned** from the wire: a node that is new this tick and
  appears near a just-announced spawn is a bullet, and after six agreeing observations its
  MethodTable becomes the filter;
- **live positions and measured velocities** are published to a third shared block,
  `drelayProjMem`, every logic tick.

Nothing is guessed by name: the 5.9.0 image is obfuscated, so `metablob.py find Projectile`
is `ABSENT` and there is no type name to look up. Nothing is guessed by offset either: only
`World+0x3E8` and the position field are measured facts; everything else is found by a witness.

**What is proven, offline.** `Test-StateProbe.ps1` (31 checks) builds the same object shape in
`StateHost --world` and asserts: discovery returns the fabricated offsets exactly
(`layeroff=0x400`, `listoff=0x18`), the MethodTable is learned from the wire spawns, a moving
node is published with the correct velocity (8,3 u/s within tolerance), and the discovery
still succeeds when `World.Player` points at an object that is not in the layer — the case a
wrong player offset produces.

**What is not proven.** That the real layer contains the local player at a field inside
`World`'s first 0x1000 bytes, that the real `Node._children` is at a `List<T>`-shaped offset
inside the layer, and that the real nodes carry `Node.Position` at the same offset. Those are
assumptions with a witness for each; the live log states which one failed if any did.

---

## 1. Why not just call `ProjDesc.GetPosition`?

Because on NativeAOT there is no reflection and no type→vtable map: `ProjDesc` has no name in
the metadata, method records carry no RVA (`NATIVE-MAP.md` §5, `NATIVEAOT-METADATA.md` §4), and
`GetPosition` is virtual. Two facts make the *position* read unnecessary while the descriptor
work is deferred:

1. `Projectile.LateUpdate` commits `Position = AnchorBase() + GetPosition(...)` on every frame
   (`CLIENT-MAP.md` appendix A), so the live `Position` **is** the client's own simulation
   output, curves and homing included;
2. differentiating two consecutive positions gives the velocity, which is all a 600 ms
   horizon needs. The old hook had to model the future because it needed to test candidate
   paths; the host can re-anchor every tick instead, which is exactly the old adapter's
   anchor rule.

The descriptor remains the next step for *families* (a homing bullet's velocity is not
constant), but an observed position plus an observed velocity beats a modelled line at every
frame boundary.

---

## 2. The algorithm

### 2.1 Inputs that are measured, not assumed

| fact | value | source |
|---|---|---|
| `World → Player` | `+0x3E8` | integrator disassembly, `DIRECT-CALL.md` §3 |
| `Node.Position` (x, y, z) | `+0x148 / +0x14C / +0x150` | live object dump, first live run (below) |
| `World*` | the integrator detour's `rcx` | `IntegratorDetour`, `StateProbe.cpp` |
| player position, 5 Hz | client's own `Move` (0x4a) | wire hook |

`Node.Position` is declared on the base `Node`, so the player's offset is the projectile's
offset; that is what the player-node cross-check verifies rather than assumes.

### 2.2 Finding the layer (`projfind`)

For every qword `off` in `World[8 .. 0x1000]` whose value `P` is a sane object (MethodTable in
the image, `u32 flags != 0`, `0x10 < baseSize <= 0x1000`), and for every qword `q` in
`P[8 .. 0x200]`:

- **mode 0** — `*(P+q)` is a `List<T>`: `_items` at +8, `_size` at +0x10 (CoreCLR layout);
- **mode 2** — `P` itself is that `List<T>`;
- **mode 1** — `*(P+q)` is a `T[]`: length at +8, elements at +16.

The backing array is examined over the live prefix and accepted only when **every** element is
a sane object and at least one witness holds:

1. **identity** — one element pointer equals `World+0x3E8`. Then its `Node.Position` is
   compared with the `Move` sample (2 u tolerance, one 200 ms tick of staleness);
2. **position** — one element's `Node.Position` is within 1.5 u of the `Move` sample. This
   still works when `World.Player` is not where the build says it is.

Candidates are logged with `layeroff`, `listoff`, `mode`, `count`, `playeridx`,
`playerdist`, `posmatch`, the first element's MethodTable and its position, and the winner is
the one with the strongest witness (playerpos > identity > position > larger list). If nothing
is found, the World object is hex-dumped once, so a failed run still yields a layout.

### 2.3 Learning the Projectile MethodTable

The wire already tells us a spawn happened and where. On each tick the walk records
`(pointer, position)` for every node, so "new this tick" is exact. A new node within
`1.5 + 14·age` units of a spawn younger than 1.5 s votes for its MethodTable. The first
MethodTable with six votes and a 75 % majority wins; votes are logged
(`projvote mt=... node=... pos=... spawn=... age=... dist=...`), so a wrong filter is visible
rather than silent. The vote is skipped on the first walked tick (every node is "new" then).

### 2.4 Publishing

`drelayProjMem`, 128-byte header + 512 × 24-byte records `{x, y, vx, vy, mt, flags}`,
double-written under an odd/even `seq`. Velocity is `Δposition / Δtick`, and a delta larger
than 4 u in one tick (a teleport, an anchored re-parent, a recycled previous entry) is
reported as **unknown** rather than as 9000 u/s.

---

## 3. The live run

The run is a **capture**, not a dodge. One command:

```powershell
cd C:\Users\isvac\drelaysuite\src
.\hook\tools\agent\Start-LiveRun.ps1 -Tag projmem -Seconds 900
```

It writes `drelay-state.ini` (`projmem=1 projfind=1 projdump=1 spawnlog=1 hook=1
frameriva=0x6e91a1 discover=0`), launches the client, enters a world, injects the probe, and
waits for the integrator hook. Then, in game:

1. walk through a portal into a dungeon;
2. let enemies shoot at you — take real hits, do not kite out of range;
3. stand still in the open for 20-30 s while a shooter fires;
4. return to the Nexus or close the client, then press Enter in the console.

Nothing is typed into the game, no key is pressed (discovery is off), and `cmdSteer` is never
set — the probe only reads.

### 3.0 What the first live run found (2026-12-09 02:47, `projmem-20261209-024725`)

The run answered three things and falsified one:

1. **The layer is reachable exactly as designed.** `projfind FOUND layeroff=0x728 listoff=8
   mode=0 count=376` with the player at index 41 — the strict identity witness. The same
   container also held 75- and 252-node lists that contain the player: that is
   `GameObjectLayer` with its `_children`, `_staticList` and `_dynamicList`, which is the shape
   `PHASE2-SCOPE.md` describes. So `World+0x728` is the game-object layer and `+8` is its
   child list.
2. **`Player.Position` begins at `+0x148`, not `+0x14C`.** The player dump shows
   `+0x148 = 119.5`, `+0x14C = 132.5`, `+0x150 = 0.0` — a `Vector3` whose x/y are the wire's
   `player=(119.50,132.50)`. The probe read `+0x14C/+0x150` = `(132.5, 0.0)`, and its reported
   `playerdist=133.14` is exactly `√((132.5−119.5)² + (0−132.5)²)`. That four-byte error is why
   `votes=0`: every candidate position was `(y, 0)`, so no node was ever near a spawn.
   `posxoff` now defaults to `0x148`, and `PmCalibratePosOff` re-derives it from the `Move`
   sample on every discovery, so a build that moves the field is found instead of misread.
3. **A discovery pass can stall the client.** `maxus=6559286` — 6.5 s inside one logic tick —
   because the scan examined large arrays element by element. The pass now has a 50 ms budget that RESUMES at the offset it reached, a
   2048-element cap and an early reject for a list whose third element is not an object.
   (The first version aborted the pass instead of resuming, and the next live run gave up
   22 containers in -- see HANDOFF-20261209-PROJECTILE-MEMORY.md.)
4. **The layer is replaced on a zone change.** After the dungeon transition the walk stopped
   updating (`frames=1478`, then frozen, `costus` 7-39 µs: `PmLocate` rejecting every tick).
   The walk now counts consecutive locate failures and rediscovers after ~150 (~3 s).

The 1166 spawn lines and 700 wire frames in that run are a good corpus: the wire side of the
learning pass was healthy throughout, only the position offset was wrong.

### 3.1 Reading the log

The evidence directory is printed; the log is `<evidence>\state.log`. In order of what a run
proves:

| line | meaning |
|---|---|
| `projfind start world=... player=... playermt=... objpos=(..) wire=(..) wirefresh=... posxoff=0x...` | the World and Player were resolved; `objpos` is the object's own read, `wire` the client's `Move` sample, and `wirefresh=1` means it is recent enough to be the witness |
| `projfind posxoff CALIBRATED 0x...` | the position field did not agree with the configured offset and was re-derived; `... agrees` means the default was right |
| `projfind cand ...` | one candidate child collection each: `layeroff`, `listoff`, `mode`, `count`, `playeridx`, `posmatch` |
| `projfind FOUND layeroff=... listoff=... mode=... count=...` | the layer; `count` is the number of nodes (a real zone is 200-300) |
| `projfind none: ... budget=...` + `objdump world` | nothing matched — the dump says which hop failed |
| `projvote ...` / `projfind mt=... LEARNED` | the Projectile MethodTable, and the evidence for it |
| `projmem bullets n=... first=(..) vel=(..)` | the first published bullet; the velocity should be ~5-15 u/s and point away from the spawn |
| `projmem state=2 mt=... count=... nodes=... costus=...` | every snapshot: armed, bullet count, node count, walk cost |
| `projmem: the layer moved (zone change?); rediscovering` | the redetection fired |

**Success** = `state=2`, `count` rising with visible bullets, `nodes` in the hundreds, and
`costus` well inside a frame (tens of µs). **Failure modes and their signatures:**

- `projfind none` with `containers` small → the layer is not a direct field inside
  `World[0..0x1000]`; raise the bound or look at the `objdump world` for a nested scene.
- `projfind none` with `containers` in the tens → the layer was scanned but no candidate had a
  witness: either `World.Player` is wrong (then no `playeridx`, and the position witness also
  failed, so the position field may be wrong for nodes) or the list layout is not the CoreCLR one (the
  `projfind cand` lines will show `count`/`element` nonsense).
- `state=2` but `count=0` forever with `nodes>0` and no `projvote` → the layer is the wrong
  list, or spawns are not reaching the ring (`spawns=` in the snapshot).
- `projwalk fault` → a node pointer went bad between the array read and the field read; counted,
  not fatal.

### 3.2 Pinning what was found

Once a run prints `FOUND`, the next one can skip the scan:

```ini
projmem=1
layeroff=0x<...>     ; from projfind FOUND
listoff=<...>
listmode=<...>
projmt=0x<...>       ; optional; the MethodTable address is per-process due to ASLR
```

`projmt` is only useful within one process; the layer offsets are build-stable and are the
ones worth pinning.

---

## 4. Next, after the live run

1. **`DodgeHost` reads `drelayProjMem`** and builds each threat's samples from the observed
   position and velocity, re-anchored every tick — the old adapter's anchor rule, without the
   `ProjDesc` model. The wire ring stays for spawn events and for the learning pass.
2. **Removal stops being a timer**: a bullet that is no longer in the live set is gone,
   which retires the ghost class (`HANDOFF §4.4` hypothesis 1) outright.
3. **Families**: with live positions, a curved or homing bullet is *observed* to curve; the
   velocity estimate lags by one tick but the position never lags. `ProjDesc` (for a
   curvature prediction) becomes an accuracy improvement, not a correctness requirement.
4. **Ownership**: the live read can carry the node's `HitsPlayer`/`LocalSeedDerived` booleans
   once their offsets are derived the same way (a hex dump of a bullet, plus the wire's own
   owner/anchor behaviour, is the input to that derivation).
