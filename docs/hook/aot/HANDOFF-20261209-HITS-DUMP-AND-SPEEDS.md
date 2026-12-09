# HANDOFF 2026-12-09 — hits, threat dumps, and a speed table

> **Merge note (2026-12-10).** These diagnostics survived the merge onto the remote tip
> (`062a0f0`) and are what this build keeps. What changed around them: the **decision path is
> the remote one** — `ProjMemThreats` over `drelayProjMem` is the default source
> (`--source auto`), and the wire model this handout's chain describes is the fallback. So the
> hit ring, the `hit` line, `--dump-threats` and `--speed-table` are diagnostics of the
> fallback plus the wire's own evidence stream; they do not feed the memory sensor. The
> probe-side own-shot filter and the local `LiveThreats`/grid work were reverted (see
> [`HANDOFF-20261209-AUTODODGE-LIVE.md`](HANDOFF-20261209-AUTODODGE-LIVE.md)).

**Written:** 2026-12-09, the session after the first live dodge.
**Audience:** the next session, picking this up on another machine. Work on branch
`feat/autododge`.
**Read with:** [`HANDOFF-20261209-AUTODODGE-LIVE.md`](HANDOFF-20261209-AUTODODGE-LIVE.md)
(the verdict and the ranked hypotheses), [`WIRE-STATE-SPEC.md`](WIRE-STATE-SPEC.md) §2.7
(`ProjHit`'s field order), [`hook/tools/DodgeHost/README.md`](../../../hook/tools/DodgeHost/README.md).

---

## 0. One page

The previous handoff ended with a work order: publish `ProjHit` (A), add `--dump-threats` (B),
add a per-owner-type speed table (C). **All three are implemented and tested offline.** The
first dungeon run with the new build happened the same session (§7): it confirms the removal
works, and it turns the operator's verdict into a **speed** error, not a direction error.

The chain is now:

```
client send()  ── StateProbe.cpp ──► drelayHits (256 × 24 B)  ──► ThreatBook.IngestHits
   (ProjHit 0x66)     ParseProjHit        qpc, pid, oid, pp          prune StartId+bullet
                                                                     └► TryDescribeHit
                                                                        pred vs player, gap
client recv()  ── StateProbe.cpp ──► drelayProjectiles (0x56) ──► ThreatBook.Fill
```

The host now has three ways to stop modelling a bullet that is not there: the wire's `ProjHit`,
`--max-age`, and the assumed `--lifetime`. The first one is the accurate one.

**New in this build**

| piece | where |
|---|---|
| `ProjHit` (0x66) decode on the send hook, `drelayHits` ring, `hit` log line, `hits` summary | `hook/tools/native/StateProbe/StateProbe.cpp` |
| real `ProjHit` capture pinned through the synthetic host (pid 123671 / oid 454238) | `hook/tools/native/StateProbe/StateHost.c`, `Test-StateProbe.ps1` |
| hit ring reader | `hook/tools/DodgeHost/ProbeMemory.cs` (`HitRing`, `IHitChannel`) |
| hit pruning + `pred`/`player`/`gap` + per-threat metadata | `hook/tools/DodgeHost/ThreatBook.cs` |
| hit logging, `--dump-threats`, `--speed-table` | `hook/tools/DodgeHost/DodgeLoop.cs`, `HostOptions.cs` |
| probe-only hit source for the model tests | `hook/tools/native/hit_join.py`, `hit_angle.py` |
| log report (decisions, hits, threat bins) | `hook/tools/native/dodge_report.py` |
| operator switches | `hook/tools/agent/Dodge-Live.ps1` (`-DumpThreats`, `-SpeedTable`, `-MaxThreats`), `Start-DodgeRun.ps1` / `Start-LiveRun.ps1` now write `hitlog=1` |
| own-projectile hits reported separately (`own=1`), not as unmatched | `DodgeLoop.ResolveHits` |
| negative wire health clamped (was logged as `4294967285` = -11) | `ProbeMemory.cs`, `DodgeLoop.HealthOf` |

**Offline status:** `Test-StateProbe.ps1` 71 checks, `Test-DodgeHost.ps1` all checks pass
(40/40 selftest), and the real hit corpus still reproduces the previous numbers through both
the relay path and the new probe-only path (see §3).
---

## 1. Repo state and how to verify

```powershell
git fetch origin
git switch -c feat/autododge --track origin/feat/autododge
.\hook\tools\native\StateProbe\Test-StateProbe.ps1      # 71 checks (builds MSVC)
.\hook\tools\DodgeHost\Test-DodgeHost.ps1               # all checks (builds net8)
```

Both builds are wanted before a live run. A probe without `drelayHits` is not fatal — the
host warns once and the wire fallback removes bullets by age only — but it means the hit log
and `hit` report are empty, so the run cannot answer "was the model right where the bullet
hit?".

---

## 2. What was built

### 2.1 Native: `drelayHits`

`OnFrame` already sees the C→S frame; a `ProjHit` is walked with the derived field order from
§2.7 (`Time` varint → `ProjectileId` varint → `ObjectId` varint → `PlayerProj` bool) and
accepted only when the walk consumes the payload exactly, like the 0x56 walker.

```
HitShared   header 48 B (magic "DRHT", version, pid, pad, head, count, frames, rejected)
            then 256 × 24 B  { u64 qpc; i32 projectileId; i32 objectId; i32 playerProj; i32 pad }
```

`qpc` is the receive clock, not the packet's `Time`: the client's clock and the probe's clock do
not share an epoch, and the host anchors spawns on `qpc` (`ProjRec.qpc`), so the hit's age is
`hit.qpc - spawn.qpc` without a conversion.

`hitlog=1` writes one durable line per hit, and `Snapshot()` adds
`hits frames=… hits=… rejected=… last pid=… oid=… playerproj=…` to the periodic summary, exactly
as the projectile counters are. A rejected frame logs `hit REJECT why=… len=…` (no payload in
the line: a hit is four small fields and the reason is what matters).

The offline host now sends one **real** capture frame (`[Game_Slave#4 C->S] … id=0x66 ProjHit`
from `relay-20261208-022116-600.log`) every third wire tick, so the C++ walk is pinned to a live
payload: pid 123671, oid 454238, PlayerProj false.

### 2.2 Host: prune, and measure

`ThreatBook.IngestHits` reads the ring, marks `ProjectileId = StartId + bulletIndex` dead, and
keeps the hit records for the caller. `Fill` skips a bullet whose id is dead, so a fan loses
exactly the bullet that hit, not the whole spawn. `Expire` and the `MaxSpawns` trim forget the
dead flags of a spawn that leaves the book, which keeps the set bounded by live bullets.

`TryDescribeHit` finds the spawn, computes the per-bullet angle and the age, and returns:

```
pred   = spawn + speed * age * (cos angle, sin angle)
gap    = |pred - player at hit|
```

`DodgeLoop.ResolveHits` runs it before expiry (so a hit can still be placed) and writes:

```
hit t=1.234 pid=123671 oid=454238 playerproj=0 matched=1 owner=9683 type=787 start=123670 idx=0 bullet=1/5 age=0.532 speed=10.0 pred=(1.234,5.678) player=(1.200,5.600) gap=0.083
```

`matched=0` means the spawn had already aged out; it removes nothing and says so. `far=1` marks
gap > 1 u. The family (`type`) and age are always printed, not only for far hits: a shape that
changes at a threshold is worse to parse than one that does not.

### 2.3 `--dump-threats`

One `threat` line per threat per decision, after the decision line:

```
threat frame=57 t=1.140 key=0x184808CA000 owner=9683 type=787 start=123670 idx=0 bullet=1/5 age=0.532 live=(1.234,5.678) toPlayer=0.410 min=0.210 hitsPlayer=1 projable=1 heading=2.3562 src=wire
```

`toPlayer` is the live distance, `min` the closest sampled approach, `heading` the decision
actually taken. This needs per-threat metadata, which a `Trajectory` deliberately does not
carry, so `ThreatBook.Info` is a parallel list filled by `Fill` (same index order).

### 2.4 `--speed-table`

`--speed-table PATH` loads a flat JSON object of owner type → u/s (an object with a `speed`
field is accepted too, so a report can be fed directly). `ThreatBook.SpeedFor` order:
table → `--slow-owner`/`--slow-speed` (1136/4.8) → `--speed` (10). A bad key or implausible
speed is a command-line error, not a silent fallback.

### 2.5 Tools

- `hit_join.py` and `hit_angle.py` no longer require `--relay`: with `hitlog=1` the probe log's
  `hit` lines carry `pid`/`oid`/`playerproj`/`player=(x,y)`, so the join and the angle test run
  from the probe log alone. Verified against the real corpus by rebuilding the probe-style log
  from the relay's own hits: 32 joined, same speed distribution (p50 10.3 u/s), same
  perpendicular miss (0.214 u p50) — see §3.
- `dodge_report.py` bins a DodgeHost log: decisions/actions/reasons, hit gaps overall and by
  owner type, and (with `--dump-threats`) threat counts by age, live distance and closest
  approach, plus the most persistent spawns. `--json` writes the same numbers.

---

## 3. What was verified, and against what

| check | what it pins |
|---|---|
| `Test-StateProbe.ps1` `hit` checks | the C++ walk of a real 0x66 payload: frames > 0, pid 123671, oid 454238, PlayerProj false, 0 rejected, the durable line |
| `selftest` "a hit removes exactly the bullet it names" | a 5-bullet fan loses one bullet, not the spawn |
| `selftest` "a hit's predicted position is where the bullet reached the player" | spawn 8 u east, angle π, age 0.8, 10 u/s → pred (0,0), gap 0 |
| `selftest` "a fan hit is predicted on its own bullet's line" | bullet 1 of a 2-way 90° fan at 45° |
| `selftest` "the hit ring's records are converted and applied" | qpc→seconds at ingest; the ring cursor; the record applied |
| `read` in `Test-DodgeHost.ps1` | the real offsets: a hit record written at `drelayHits` +48 removes the fixture's threat; `--dump-threats` prints the line; `--speed-table` changes the predicted x |
| `hit_join.py` / `hit_angle.py` probe-only | rebuilt from the relay's hits: 32 joined, speed p50 10.3 (4.2–12.4), perp p50 0.214, angle p50 2.01° — identical to the relay path within timestamp rounding |

The model is still only validated for straight families. The hit corpus is the one from
`hits-20261209-003744` (34 joined enemy hits, all straight).

---

## 4. The next live run

Start in a dungeon, let it run through several volleys, and keep the probe log (`spawnlog=1`,
`hitlog=1`) plus `dodge.log`:

```powershell
.\hook\tools\agent\Start-DodgeRun.ps1 -Seconds 900
```

or, against an injected client:

```powershell
.\hook\tools\agent\Dodge-Live.ps1 -DumpThreats -SpeedTable .\speeds.json -Seconds 600
```

Afterwards:

```powershell
python .\hook\tools\native\hit_join.py    --probe <state.log>              # flight/speed per type
python .\hook\tools\native\hit_angle.py   --probe <state.log> --speeds-out speeds.json
python .\hook\tools\native\dodge_report.py <dodge.log> [--json r.json]     # the distribution
```

**What the run is for**

1. `dodge.log`'s hit lines: the `gap` distribution. If p50 is small (< 0.5 u) the model's
   position is right and the verdict was mostly ghosts; if it is large, the lines name the
   owner types and ages where it fails, which is the input to the per-family table.
2. The `matched=0` count: how many hits arrive after their spawn has aged out (this would
   argue for a longer `--max-age` in a dungeon).
3. `dodge_report.py --dump-threats`: how many logged threats were ever within the collision
   disc, and which spawns persisted for the whole 2 s window (a ghost has no hit, so it lives
   exactly `--max-age`).
4. The speed table: `hit_angle.py --speeds-out speeds.json` over several dungeon captures gives
   the per-owner-type medians in the exact shape `--speed-table` reads; then compare a rerun's
   gap distribution with the default 10 u/s.

**What would count as success:** a dungeon run whose hit lines are mostly matched, whose gap
p50 is inside the collision disc, and whose report shows the threat count dropping on hits
rather than only on `--max-age`.

---

## 5. What is not done

- **Reading the client's live projectile list from memory** (the previous handoff's D). Still
  the accurate fix for curved/anchored families and for removals the wire never reports; do not
  start it until the hit/gap data says how much is left after A–C.
- **AoE/laser/sweep decode** (E). Still blind; the `Aoes2` walk is the real work.
- **Homing/curved families** (previous §4.1 item 4). `flags=0` on every spawn in the live
  sample, so the host cannot even name the family; the hit stream will show it as a large gap
  on a specific owner type.
- **Own-shot exclusion.** The hit stream says `playerproj` but the spawn stream does not; an
  own projectile that hits something is now removed from the book (a bonus), but own spawns
  still enter it.

---

## 6. Traps this session added

1. **A missing `drelayHits` is a warning, not a failure, in `live`.** The probe and the host
   ship together, but a probe without `ProjHit` is an older build, not a broken one: the
   fallback then removes bullets by age only, and the summary's `hits=0/0/0` says so.
2. **`--dump-threats` is a diagnostic, not a default.** 96 threats × 50 Hz is 4 800 lines a
   second; it flushes every decision, on purpose, and is meant for short windows.
3. **`hitlog` is separate from `spawnlog`.** Hits are rare (~100 per capture) and worth keeping
   even in a low-volume run; spawns are not always wanted. Both operator scripts now set both.
4. **A `ProjHit` frame is accepted only when the walk consumes it exactly.** A trailing-byte
   frame is `hit REJECT why=trailing` and removes nothing; that is a signal that the field order
   changed, not a frame to guess at.
5. **`PowerShell -match` on a multi-line string anchors `^` at the whole string, not per line.**
   A test regex that starts with `^hit` silently matches nothing; match without the anchor or
   split the lines.
6. **The hit's age is `qpc - qpc`, not the packet's `Time`.** Mixing them re-creates the
   `RelSeconds`/absolute-clock trap from the previous handoff.

---

## 7. The first dungeon run with the new build (2026-12-09 02:12, `dodge-20261209-021218`)

One 69 s run: 3 431 decisions, **836 `Move`**, HP 367→311 in the opening seconds then healed
to 698, threat count capped at 96 through the first ~20 s. It started in a dungeon at
`(1673,590)` (server `87.58.153.231:6411`), left through the portal at ~45 s for
`(114.5,128.5)` on the Nexus server, and the client was closed at 02:13:23 (the probe log stops
there; `darza.log`'s last line is a `StallProbe` note, no crash markers). The final 138
`Degraded` frames are the host correctly reporting the probe going silent — not a host fault.

**The hit stream works.** 55 `ProjHit` frames, **0 rejected**, and every hit line is durable.
Separating them (the log predates the `own=1` change; the analysis uses `playerproj`):

| | n | what |
|---|---|---|
| own-projectile hits (`playerproj=1`) | 27 | the local player's own shots; ids start at 0/5/6…, no enemy spawn exists by design |
| enemy hits (`playerproj=0`) | 28 | 22 **matched** to a spawn and removed from the book |
| enemy hits unmatched | 6 | all at t≈2–3 s, pids 8067093–8067522, i.e. spawned **before the probe's first spawn record** (20.384 s) during the zone entry — not a host defect |

So the removal path is validated on 22 live hits, and `--max-age` was *not* the reason for any
unmatched hit: the longest flight joined was 1.52 s.

**The model error is speed, not direction.** For the 21 hits that join a spawn *and* have a
player position, decompose the gap into along-ray and perpendicular components (probe log,
`--max-flight 6`):

| owner type | n | bullets | measured speed p50 | along-ray error p50 | perpendicular p50 |
|---|---|---|---|---|---|
| 1661 | 11 | single | **11.8 u/s** | **+0.85 u** | 0.45 u |
| 1498 | 3 | single/2 | 7.5 | −1.02 | 0.64 |
| 1652 | 3 | 2, gap 30° | 6.7 | −2.73 | 0.22 |
| 1717 | 4 | **12, gap 30°** | **5.5** | −3.51 | 0.61 |

Perpendicular error is at or near the collision disc (0.4 u); the whole gap is the host flying
every family at 10 u/s. With the measured per-type medians the predicted-vs-actual gap drops
**p50 1.43 → 0.85 u** and hits over 1 u from **16/21 → 8/21**. That is hypothesis 3 from the
previous handoff, measured.

**Caveat, stated so the next session does not over-read it:** the "player at hit" is the
client's last 5 Hz `Move`, up to 200 ms stale. At a 10 u/s walk that is up to ~2 u of apparent
gap, so each row's gap is an upper bound and the *sign/consistency* of the along-ray error
across families is the robust signal. Exact numbers need the relay's `Move` stream interpolated
at the hit instant, or a probe log that records the last `Move` QPC.

**The 12-bullet fan is the cap filler.** `1717` is `amount=12, gap=30°` — an almost full ring
at 5.5 u/s. Eight such spawns fill the 96-trajectory cap, which was saturated for ~20 s. That
makes hypothesis 2/8 (fan expansion vs cap) concrete: the cap is a distance-ranked choice and a
12-way fan has no near "centre" bullet to rank by. `-MaxThreats` is now an operator switch for
the next run; 192 costs ~16 KB of floats per decision and was not measured live.

**Two defects this run exposed, fixed immediately**

- Own-projectile hits were counted as `matched=0`, so the report said 33 unmatched when the
  real number was 6. They are now `playerproj=1 own=1` and kept out of the match statistics.
- `hp=4294967285` for the loading phase: the wire's health is a *signed* varint (-11 = no
  update yet) and was published as unsigned. It is read as `int` now and clamped to 0, which
  also makes `p.Dead` honest for that state.

**The table from this capture** (regenerate with `hit_angle.py --speeds-out`; n is small, so
treat it as a starting point, and 1661 had fast outliers at 30–51 u/s):

```json
{ "1498": 7.5, "1652": 6.69, "1661": 11.78, "1717": 5.52 }
```

**Next run:** same command plus the table and a larger cap —

```powershell
.\hook\tools\agent\Start-DodgeRun.ps1 -Seconds 600 -MaxThreats 192 `
    -SpeedTable .\hook\obj\native\speeds-021218.json -DumpThreats
```

and then compare `dodge_report.py`'s gap p50 and `>1u` share with this run's 1.855 u / 86 %.
Two or three more captures before any table entry becomes a default.
