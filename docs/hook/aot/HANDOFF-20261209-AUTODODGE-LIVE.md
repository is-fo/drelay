# HANDOFF 2026-12-09 — the first live dodge, and the projectile-position question

> **Update (same day, later session):** the immediate work order in §0 (items 1–3; §4.5 A–C) is
> implemented and offline-tested — `ProjHit` is published from the DLL into `drelayHits`, the
> host prunes the bullets it names and logs predicted-vs-actual, `--dump-threats` and
> `--speed-table` exist, and `hit_join.py`/`hit_angle.py` run from the probe log alone. See
> [`HANDOFF-20261209-HITS-DUMP-AND-SPEEDS.md`](HANDOFF-20261209-HITS-DUMP-AND-SPEEDS.md). The
> hypotheses and the next-run plan here are otherwise current.
>
> **Update (projectile memory):** the reader landed on this branch
> ([`HANDOFF-20261209-PROJECTILE-MEMORY.md`](HANDOFF-20261209-PROJECTILE-MEMORY.md)) and the host
> now consumes it: `DodgeHost live --source auto` uses `drelayProjMem`'s observed position and
> measured velocity as soon as the walk is armed, and re-anchors every tick. The wire model
> stays as the fallback while learning. `Start-DodgeRun.ps1` writes `projmem=1`; the operator
> run is unchanged apart from that. See
> [`HANDOFF-20261209-PROJMEM-CONSUMER.md`](HANDOFF-20261209-PROJMEM-CONSUMER.md) and
> [`HANDOFF-20261209-DODGE-ALGORITHM-PORT.md`](HANDOFF-20261209-DODGE-ALGORITHM-PORT.md).
>
> **Update (path model — reverted at the 2026-12-10 merge).** The local session fed the solver a
> local all-walkable grid and a forward goal, which turns `PathPlanner` on so its spacetime
> danger field can route around a projectile. That work is **not** in the merged build: the
> merged tree is the remote branch's decision path, which leaves `Grid = default`, so the
> solver's wall rules and the planner are inert (the client's own collision is the only wall
> handling). The remote handoff names the real collision grid as open work item 2. If the
> memory-sensor dodge again looks "kind of working" without the old movement quality, the local
> grid feed is the first thing to re-examine — it is preserved on
> `backup/wip-projfilter-20261210`.
>
> **Update (own-shot filter — reverted at the 2026-12-10 merge).** The local session tried to
> make the memory walk stop publishing the player's own projectiles. The first cut assumed the
> `HitsPlayer`/`PlayerOwned` pair sat at `BaseSize - 96`; on the next live run that byte was a
> zero field, the "never both true" test passed on `(0,0)`, and the walk withheld **every**
> bullet for 71 s (`threats=0`, `count=0 vel=0 own=+2000/s` in
> `hook/obj/native/dodge-20261209-174756`). A discovery-based redesign was written but never
> proved live, so the merge reverted the filter: every record of the learned class is
> published and treated as hostile (`HitsPlayer = true`, the safe over-approximation), exactly
> as `ProjMemThreats.cs` documents. The redesign and its evidence stay on
> `backup/wip-projfilter-20261210`; `PROJECTILE-MEMORY`'s handoff §2.6 has the diagnosis. The
> test suite kept only the negative-control fake: an object with no boolean run must still
> publish its bullets (`SH_NOOWNER=1`).
>
> **Update (2026-12-10, later): the filter is back, anchored by the wire.** A first cut
> assumed the 5.8.2 declaration order (four CONSECUTIVE booleans, `Desc` 8 bytes before them,
> `Damage` 40 before them) and validated its damage against the young 0x56 spawn. Two live
> runs on 2026-12-10 (`projdesc1`, `projfilter`) never adopted it — the AOT layout packs the
> booleans elsewhere — and the host kept dodging the player's own shots. The build now reads
> the MEASURED node fields directly: `Radius` at `+0x328`, `Damage` at `+0x510`, and the
> `HitsPlayer`/`PlayerOwned` pair at `+0x55E`/`+0x561`, each discovered and re-validated on
> its own evidence; the host drops `!HitsPlayer`, and unknown ownership still publishes.
> Offline: probe 83 checks, host 45/45 + 39 script checks, 0 failed. See
> [`HANDOFF-20261210-PROJDESC.md`](HANDOFF-20261210-PROJDESC.md) for the measurements, the
> failure analysis and the next-run command.
>
> **Update (merge, 2026-12-10).** `feat/autododge` was merged onto the remote tip
> (`062a0f0`): the remote decision path won everywhere, and the local **diagnostics** were kept
> on top of it — the `ProjHit` (0x66) ring (`drelayHits`), the `hit` log line and
> `--dump-threats`, and `--speed-table` (wire model only). See
> [`HANDOFF-20261209-HITS-DUMP-AND-SPEEDS.md`](HANDOFF-20261209-HITS-DUMP-AND-SPEEDS.md).

**Written:** 2026-12-09, after the first two live runs of the autododge host.
**Audience:** the next session, picking this up on another machine. Work on branch
`feat/autododge`; `master` is left at the pre-session state (`aca756b`).
**Read with:** [`HANDOFF-20261209-AOT-MERGE-AND-DODGE.md`](HANDOFF-20261209-AOT-MERGE-AND-DODGE.md)
§5 (the design and §5.5), [`HANDOFF-AGENT-HOOK-DEV.md`](HANDOFF-AGENT-HOOK-DEV.md) §17–§18
(the running state), [`WIRE-STATE-SPEC.md`](WIRE-STATE-SPEC.md) §2.4 and §4.

---

## 0. One page

The host works end to end: it reads the probe's two shared blocks, runs the legacy
`DodgeSolver` on the wire's spawns, and steers through the direct actuator. Two live runs have
happened. The first one proved the seam and then found a liveness bug (fixed: `Shared.frames`
is not a liveness counter). The second ran 40 s, issued 457 `Move` decisions, and the operator's
verdict is the subject of this handoff:

> **"It does dodge but does not correctly determine where the projectiles actually are."**

**Where the projectiles come from, plainly: the WIRE, not memory.** `StateProbe.cpp` hooks the
client's `recv` and parses the server's `Projectiles` (0x56) packet into `ProjRec`s in
`drelayProjectiles`. Those records are **spawn events only** — position, angle, spread, owner,
id. Nothing reads the client's live projectile objects out of memory, and nothing updates a
projectile after spawn, because the packet stream has no update (the client re-simulates the
flight from `ProjDesc`, which is not on the wire and not read).

So "where a projectile actually is" is the host's **prediction**, and the prediction is only as
good as the model. The model is now measured against the client's own hit reports: on the
`hits-20261209-003744` corpus, the straight line with the per-bullet fan angle passes within
**0.21 u (p50)** of where the client resolved the hit, and the angle error is **2.0° p50**
(single bullets 0.01°). The geometry is right for the families in that corpus. What the host
cannot see is everything that happens **after** the spawn: removal on hit or expiry, curved /
wavy / anchored families, and the non-projectile damage families (AoE, lasers, sweeps). Those
are the ranked hypotheses in §4.

> **Update, later on 2026-12-09:** the "read the live projectile list from memory" option is no
> longer a project — it **works live**. `StateProbe`'s projectile-memory walk publishes
> `drelayProjMem` (positions + measured velocities), and run `projmem6` (04:34) published 49
> live bullets, every one with a velocity, learned on the client's own object graph. See
> [`PROJECTILE-MEMORY.md`](PROJECTILE-MEMORY.md) and
> [`HANDOFF-20261209-PROJECTILE-MEMORY.md`](HANDOFF-20261209-PROJECTILE-MEMORY.md). The remaining
> gap is on this side of the seam: the host has the **read layer** (`ProjMemBlock` in
> `ProbeMemory.cs`, printed by `DodgeHost projread`) but its **decision path still predicts from
> the wire ring** — that is the operator's complaint above. Items 1-3 below remain useful, but
> the accurate fix is now an integration, not a research task.
>
> **Further update:** the integration exists as of run 10 — `ProjMemThreats` (in
> `hook/tools/DodgeHost`) builds the solver's trajectories from the live position and measured
> velocity, and the host decides from memory by default (`--source auto`). See
> [`HANDOFF-20261209-PROJMEM-CONSUMER.md`](HANDOFF-20261209-PROJMEM-CONSUMER.md); it is proven
> offline, and the live steering run is that page's §3.

The immediate work order:

1. **Publish `ProjHit` (0x66) from the DLL** into a small event ring (it is C→S; `OnFrame`
   already sees it). The host then removes the projectile it hit, and logs predicted vs actual
   position/time. This is the cheapest ground truth that directly answers the operator.
2. **Add `--dump-threats`** (one line per threat per decision) and a replay/report script, so a
   live run can be compared frame by frame with what the operator saw.
3. **Use a per-owner-type speed table** from the hit corpus instead of the 10 u/s default
   (measured p50 10.3; type 1136 4.4; singles up to 12.4).
4. ~~Only then consider reading the client's live projectile list from memory~~ — **done** on
   2026-12-09: the walk exists, works live, and publishes `drelayProjMem` (49 bullets with
   velocity in run 6). The host integration is done too:
   [`HANDOFF-20261209-PROJMEM-CONSUMER.md`](HANDOFF-20261209-PROJMEM-CONSUMER.md).

---

## 1. Repo state and how to continue

- Branch: `feat/autododge`, cut from `aca756b` (the pre-session `master`). `master` is left at
  `aca756b`; the work is on the branch.
- New binaries: `hook/tools/DodgeHost/bin/DodgeHost.dll` (net8), built with
  `dotnet build -c Release hook\tools\DodgeHost`.
- The other machine:

  ```powershell
  git fetch origin
  git switch -c feat/autododge --track origin/feat/autododge
  .\hook\tools\DodgeHost\Test-DodgeHost.ps1          # 16/16 selftest + 10 harness checks
  .\hook\tools\native\StateProbe\Test-StateProbe.ps1  # 22/22, unchanged
  ```

- Evidence from the live runs (git-ignored, on the run machine only — copy the directories if
  the next machine needs them):

  | directory | what |
  |---|---|
  | `hook/obj/native/dodge-20261209-014222` | run 1 decisions: 300 frames, 25 `Move`, then 200 `Degraded` (the liveness bug) |
  | `hook/obj/native/dodgerun-dodge-20261209-014128` | run 1 probe log (`state.log`) |
  | `hook/obj/native/dodge-20261209-014924` | run 2 decisions: 40 s, 457 `Move`, HP 698→624→698, Nexus → dungeon at t≈35 s |
  | `hook/obj/native/dodgerun-dodge-20261209-014831` | run 2 probe log (910 spawns, 0 rejected) |
  | `hook/obj/native/dodge-20261209-174756` | **the 17:47 regression run: 3 593 decision frames, 0 `Move`, `threats=0` throughout — the own-shot filter discarded every threat (`count=0 vel=0`)** |
  | `hook/obj/native/dodgerun-dodge-20261209-174633` | the same run's probe log: `owner filter: hits=0x548 owned=0x54a`, then `own=` climbing ~2 000/s with `count=0` |

---

## 2. What was built in this session (delta over the merge handoff)

| piece | what it is |
|---|---|
| `hook/tools/DodgeHost` | net8 host, compiles `DodgeSnapshot.cs` + `DodgeSolver.cs` + `PathPlanner.cs` by source; reads `drelayState`/`drelayProjectiles`; decides at 50 Hz; writes `cmdAngle`/`cmdSteer`; releases on every exit path |
| `ThreatBook.cs` | `ProjRec` → age-anchored, fan-expanded, straight-line `Trajectory` at the measured speed; frozen past the assumed lifetime |
| `Liveness.cs` | "is the probe publishing?" from the **monotonic** counters (`moveSeq`, wire send/recv), with three selftest checks (see trap 1) |
| `SyntheticProbe.cs` | `DodgeHost sim`: the production loop against an in-process probe |
| `Selftest.cs` | 16 checks on the adapter, the solver, the fan model and liveness |
| `Test-DodgeHost.ps1` | build + selftest + `sim` + a real-offset `read` (26 checks total) |
| `hook/tools/agent/Dodge-Live.ps1` | `-Read` / `-DryRun` / `-Stop`, evidence dir + `dodge.log` |
| `hook/tools/agent/Start-DodgeRun.ps1` | one command: ini → launch → world → inject → wait for the integrator → pause for a dungeon → hand over |
| `hook/tools/native/hit_angle.py` | **the model's falsification test**: joins ProjHit to a spawn and the player's `Move`, and reports angle error, perpendicular miss and speed per owner type |
| fixes in the click path | `GamePilot`/`CRect2` classes renamed `DrelayGamePilot`/`DrelayClientRect`; `Add-Type` idempotent — see trap 3 |

`C:\...` machine-specific paths in the docs are from the run machine; nothing in the code
depends on them.

---

## 3. The two live runs

### 3.1 Run 1 — `20261209-014222` (the seam, and a false abort)

- Start in the Nexus at `(1575.3, 462.9)`; 25 `Move` frames over ~0.5 s; the probe recorded
  `drivewrites=25` and the position moved ~2.9 u. **This is the first proof that the host's
  command reaches the integrator on the real client.**
- At t=2.011 the host reported `Degraded` / `NotEvaluated` and at t=6.0 it exited **5**.
- The probe was healthy: its log kept reporting 59 QPC frames/s. The host had watched
  `Shared.frames`, which the DLL resets in `Snapshot()` before `Publish()` writes it — a live
  probe therefore publishes `frames = 0` **forever**. Fixed in `Liveness.cs`, regression tested.
- The client was closed after the host exited; there is no evidence the dodge crashed it.

### 3.2 Run 2 — `20261209-014924` (the dodge, and the operator's verdict)

- 40 s, 1 983 decisions, **457 `Move`**, HP 698 → 624 early, healed back to 698 by t≈15 s, no
  damage after that.
- t=0–20 s in the Nexus: HP 624→698, ~96 capped threats, 436 moves. It was visibly steering.
- t≈35 s the player position jumps from `(1575.1, 473.4)` to `(120.5, 125.5)` — a dungeon (or
  realm) transition through a portal.
- The dungeon window is only ~5 s (the run ended at t=39.6, threats=0, likely stopped by the
  operator). So this run does **not** judge the dodge in a fight; it judges the Nexus phase,
  which is exactly the geometry the dodge is *not* for.
- 910 spawns in the probe window, **0 rejected**; all `flags=0` (no homing/ricochet bit set on
  the wire in this sample); `amount` distribution 1:518, 5:178, 2:133, 6:48, 3:33.
- The operator's verdict: *"It does dodge but does not correctly determine where the
  projectiles actually are."*

---

## 4. The projectile-position question

### 4.1 Wire, or memory?

**Wire.** The chain is:

```
client recv() hook (StateProbe.cpp)
  → Telepathy frame reassembly
  → OnFrame("R", ...) with id 0x56
  → ParseProjectiles() / ReadProjectile()   // WIRE-STATE-SPEC.md §2.4 field order
  → PushProjectile() into drelayProjectiles // 48-byte header + 256 × 80-byte ProjRec
  → DodgeHost/ThreatBook.cs
```

`ProjRec` carries `qpc` (receive time), `x, y, angle, angleGap`, owner/start/index, damage,
flags, amount. **Nothing in the DLL reads the client's projectile objects from memory**, and
nothing in the host does either. The client's own `Projectile.LateUpdate` re-simulates the path
from `ProjDesc` (speed, lifetime, size, nine trajectory families; `WIRE-STATE-SPEC.md` §4.1),
and none of that is on the wire.

Consequences that matter to the verdict:

1. The host must **predict** the position from the spawn; it never reads it.
2. The wire never says a projectile died. The host expires by `--max-age` (2.0 s) and
   `--lifetime` (2.0 s), so a projectile that hit, expired, or hit a wall remains a modelled
   ghost for up to two seconds.
3. The wire never names the family. `flags` was 0 on every spawn in the live sample, so the host
   cannot even tell a homing shot.
4. The wire has no speed, size or lifetime; those are `ProjDesc` data.
5. The wire has no local-player id, so the host cannot separate enemy from ally/other-player
   shots; `--ignore-owner` is the only exclusion.

### 4.2 What the model is

```
position(t) = spawn + speed * t * (cos angle, sin angle)
angle_i     = Angle + radians(AngleGap) * (i - (Amount-1)/2)
speed       = 10 u/s, 4.8 for owner type 1136
samples     = 21 × 30 ms from the bullet's current age, frozen past --lifetime
```

`AngleGap` in degrees is now validated for the fan families (see below), which also closes
open question 2 of the merge handoff for the straight families.

### 4.3 What the client's own hits say

`hook/tools/native/hit_angle.py` joins `ProjHit` (0x66) to its spawn and to the player's `Move`
at the hit instant. On `hits-20261209-003744` (34 enemy hits joined; 32 with a nearby Move):

```
all      n=32  |angle err| p50=2.00° max=30.0  perp p50=0.214 u  speed p50=10.3 [4.2..12.4]
single   n= 9  |angle err| p50=0.01° max=15.0  perp p50=0.000 u  speed p50=10.4
fan      n=23  |angle err| p50=2.04° max=30.0  perp p50=0.237 u  speed p50=10.2
  type 787  n=14 amount 1-2 gap 0-34   speed p50 10.5  |angle| p50 2.00  perp p50 0.24
  type 1133 n= 8 amount 1-2 gap 0/60    speed p50 10.0  |angle| p50 0.01  perp p50 0.00
  type 784  n= 7 amount 1/5 gap 0/72    speed p50 11.1  |angle| p50 2.90  perp p50 0.20
  type 1136 n= 3 amount 1/5 gap 0/16    speed p50  4.4  |angle| p50 1.77  perp p50 0.27
```

**Reading it:** a correct angle convention and a straight line put the perpendicular miss at
about the collision disc (~0.4 u); 0.21 u p50 is inside it, and the single-bullet cases are
exact. The model is **not** the source of a wrong direction for these families. The hit corpus
is small and all straight; it says nothing about waves, curves, anchors or removals. The
player-at-hit is a 5 Hz `Move` sample within 250 ms, so a 10 u/s character contributes up to
~1 u of apparent miss; the exact single-bullet cases bound that error.

### 4.4 Ranked hypotheses for the live verdict

1. **Ghosts: no removal.** The host keeps every spawn for 2 s. Bullets that hit, expire, or hit
   a wall stay in the threat set, and a slow family can linger near the player. The operator
   sees "it is dodging nothing". This is the first thing to fix because `ProjHit` is already on
   the wire (C→S) and the DLL sees it.
2. **The dungeon is full of fans and unknown families.** `amount` 5–6 dominates the dungeon
   sample; the geometry is validated for the centre formula, but the host expands every fan
   into 5–6 full trajectories and the solver treats them all as independent threats. That is
   correct in principle and expensive in practice; the 96-threat cap can drop the one bullet
   that matters when 256 ring records × 5 are candidates.
3. **Speed is a single number per owner type, and only 1136 is calibrated.** The measured
   spread is 4.2–12.4 u/s; predicting a 12.4 u/s bullet at 10 makes the host react ~20 % late,
   and a 4.2 u/s bullet at 10 makes it react early. That is "wrong place at the wrong time"
   even with the right line.
4. **Curved/wavy/anchored families.** The old JIT build's `Projectile` sampler called the
   client's own `GetPosition`; the AOT host cannot. `flags=0` means the wire does not even say
   which family. Only a memory read or a per-family table can fix it.
5. **AoE, lasers, sweeps, shockwaves.** Not decoded (the `AoeProjectile` tail is `AOE-SKIP`;
   lasers/sweeps not parsed). In a dungeon these are a large share of what "hits" and the host
   is blind to them.
6. **Own/ally shots.** No local object id; in the Nexus the host treated every player's shots
   as threats. In a solo dungeon this does not apply, but it does until a local id exists.
7. **World transition.** The ring keeps Nexus spawns after a portal; they are >1 000 u away and
   the 40 u cull drops them, so this is minor — but the first two seconds after a portal are
   modelled against the old book.
8. **Threat cap.** 96 trajectories is a choice, not a measurement; the ring holds 256 spawns
   and fans multiply. The cap is by distance to the player, which is reasonable, but it is
   another way the one incoming bullet can be absent.

### 4.5 The experiments that settle it, in order

**A. Publish `ProjHit` from the DLL (do this first).** In `OnFrame`, the `0x66` C→S payload is
already in hand (send hook). Parse the derived field order (WIRE-STATE-SPEC §2.7):
`Time varint → ProjectileId varint → ObjectId varint → PlayerProj bool`. Add a small ring
(`drelayHits`: qpc, projectileId, objectId, playerProj) and a `hit` log line. Then:

- the host can **remove** the threat for `ProjectileId = StartId + bulletIndex` (prune by key),
- the host can log `predicted=(x,y,t) actual=(x,y,t)` at the hit, which is the operator's
  question answered with numbers, live;
- `hit_join.py`/`hit_angle.py` can run from the **probe log alone**, no relay.

Acceptance: a dungeon run prints one line per hit with the predicted position before the hit and
the position at the hit; if the predicted/actual gap is > 1 u, print the family (`ownerType`)
and the age.

**B. `--dump-threats` in `DodgeHost`.** One line per threat per decision: key, owner type,
spawn time/age, live position, sampled min distance to the player, chosen heading. Plus a
report script that bins by age and distance. This is the only way to compare "what the host
believes" with what the operator saw, after the fact.

**C. A per-owner-type speed table.** Fill it from `hit_angle.py --json` over several dungeon
captures, then make `ThreatBook.SpeedFor` use it (`--speed-table <json>`), falling back to 10.
Re-run the corpus to check the TTI error falls. This is cheap and removes hypothesis 3.

**D. Read the client's live projectile list from memory (the accurate fix).** The old JIT build
did exactly this (`DodgeAdapter`/`TrajectorySampler` walking `World.GameObjectLayer.Children`)
and called the client's own `GetPosition`; the AOT image has no symbols, so this needs a
signature/vtable scan and an object-layout map before it can be trusted. It is the only way to
know live positions, removals and families for all nine trajectory types. Do not start it until
A–C have shown how much of the verdict is ghosts and speed.

> **Done later the same day:** the native walk found the layer by witness, learned the
> projectile MethodTable from wire spawns, and publishes `drelayProjMem` from the client's own
> objects — 49 live bullets with measured velocities in run `projmem6`. Positions are read at
> `Node+0x148`, not through `ProjDesc`; live removal is "not in the live set". The open half is
> the host consuming that block. See [`PROJECTILE-MEMORY.md`](PROJECTILE-MEMORY.md).

**E. AoE/laser/sweep decode** (WIRE-STATE-SPEC §2.5–§2.6) if the dungeon run shows the character
being hit by things the host never saw.

### 4.6 What would make the next live run judgeable

- Start **in a dungeon**, not the Nexus (run 2 spent 35 of its 40 s in the Nexus).
- Let it run through several volleys; stop on death or after a fixed 5–10 minutes.
- Keep the probe log (`spawnlog=1`) and, if the relay is in the path, the relay log.
- Afterwards: `hit_angle.py` for the model, `hit_join.py` for flight/speed, and the new hit
  stream for predicted-vs-actual.

---

## 5. Code map (new files this session)

| file | role |
|---|---|
| `hook/tools/DodgeHost/DodgeHost.csproj` | net8 host; compiles the three solver sources by path |
| `ProbeMemory.cs` | the three shared blocks by offset; `IStateChannel`/`ISpawnChannel`, plus `ProjMemBlock` (the live projectile snapshot) |
| `ProjRead.cs` | `projread`: print `drelayProjMem` (state, count, layout, positions/velocities) — the read layer only, no decisions |
| `ThreatBook.cs` | spawn ring cursor, age, fan expansion, straight-line fill, speed law |
| `DodgeLoop.cs` | 50 Hz loop, snapshot, publish/release, logs, `read`/`live`/`sim` |
| `Liveness.cs` | monotonic-counter staleness; the fix for run 1 |
| `SyntheticProbe.cs` | in-process probe for `sim` |
| `Selftest.cs` | 16 checks |
| `HostOptions.cs` / `Program.cs` | CLI, exit codes (2 no block, 3 no hook, 4 bad block, 5 probe dead) |
| `hook/tools/DodgeHost/Test-DodgeHost.ps1` | 26 checks |
| `hook/tools/agent/Dodge-Live.ps1` | operator wrapper, evidence dir, `dodge.log`, `-Stop` |
| `hook/tools/agent/Start-DodgeRun.ps1` | one-command live session |
| `hook/tools/native/hit_angle.py` | the model falsification test (§4.3) |

Existing files that now carry this session's story: `HANDOFF-AGENT-HOOK-DEV.md` §18,
`HANDOFF-20261209-AOT-MERGE-AND-DODGE.md` §5.5, `hook/tools/agent/README.md`.

---

## 6. Commands

```powershell
# build / checks
dotnet build -c Release .\hook\tools\DodgeHost
.\hook\tools\DodgeHost\Test-DodgeHost.ps1

# live session (Nexus is not a test; be in a dungeon before pressing Enter)
.\hook\tools\agent\Start-DodgeRun.ps1 -Seconds 900
.\hook\tools\agent\Start-DodgeRun.ps1 -NoLaunch -Seconds 900   # attach

# seam inspection / emergency release
.\hook\tools\agent\Dodge-Live.ps1 -Read
.\hook\tools\agent\Dodge-Live.ps1 -Stop

# the live projectile snapshot (needs projmem=1 in the probe)
dotnet run --project .\hook\tools\DodgeHost -c Release -- projread
.\hook\tools\DodgeHost\bin\Release\DodgeHost.exe projread

# model check on a capture that has a probe log and a relay log
python .\hook\tools\native\hit_angle.py --probe <state.log> --relay <relay-*.log>
python .\hook\tools\native\hit_join.py  --probe <state.log> --relay <relay-*.log>
```

---

## 7. Traps

1. **`Shared.frames` is not liveness.** The DLL resets `g_frames` in `Snapshot()` and then
   `Publish()` copies it, so a live probe publishes 0 forever. Use `moveSeq` / `sendFrames` /
   `recvFrames` (`Liveness.cs`). This cost run 1.
2. **`ProjRec.qpc` is time since boot, not since host start.** `DodgeLoop.NowSeconds` is
   absolute; `RelSeconds` is the run clock. Mixing them expires the whole ring.
3. **A long-lived PowerShell session can hold an old C# type.** The click path's `Add-Type`
   is guarded and the classes are uniquely named (`DrelayGamePilot`, `DrelayClientRect`); do
   not rename them back to the generic names.
4. **The agent harness's apphost token cannot open the probe's section for write.** Use
   `dotnet DodgeHost.dll` (the wrapper does); the operator's own shell can use either.
5. **`-DryRun` is not a test of the actuator.** It never writes `cmdSteer`; the write path is
   proven by `sim` and by run 1's `drivewrites=25`.
6. **A killed host leaves `cmdSteer` held.** `Dodge-Live.ps1 -Stop` writes the zero.
7. **Execution policy.** The operator machine can block unsigned scripts; the command is
   `powershell -NoProfile -ExecutionPolicy Bypass -File ...` if so.

---

## 8. Open questions

1. **Where are the projectiles "really"?** The model is validated on hits, not on live nearby
   bullets. The first `ProjHit` stream (§4.5 A) and a `--dump-threats` run are what turn the
   operator's sentence into numbers.
2. **How many live threats are ghosts?** Count spawns with no hit/expiry and no geometric
   relevance; the hit stream plus `--lifetime` per family answers this.
3. **Fan geometry is validated only for straight fans** (types 784/787/1133/1136, gap 0–72°).
   The `amount` 3/5/6 families in the live dungeon need the same test.
4. **Speed table.** `hit_angle.py --json` over several captures; is `ownerType` enough, or is
   `spriteIndex`/`index` needed?
5. **The dungeon is not the Nexus.** Run 2's dungeon window was 5 s; a real dungeon run is the
   next evidence.
6. **The live memory read.** What is the AOT object layout and the projectile collection for
   5.9.0? That is the long path to true positions.
