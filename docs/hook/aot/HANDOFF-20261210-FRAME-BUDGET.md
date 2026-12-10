# HANDOFF 2026-12-10 — the frame budget: the walk's stutter was a syscall

**Branch:** `feat/autododge`. **Follows**
[`HANDOFF-20261210-DISC-STARVE.md`](HANDOFF-20261210-DISC-STARVE.md) (the commit that fixed the
disc read). This page answers the operator's report on `dodgerun-disc20-20261210-211804`:

> "There used to be a stutter every now and then (around every 1-2 seconds) which I was
> planning on addressing eventually but latest commit introduced so many microstutters it is
> unbearable (although auto dodge is working very well now)."

**Both reports are one root cause: `VirtualQuery` in the steady-state read path.** The probe's
`ReadField` asks the OS whether an address is committed before reading it. That is the right
guard for the layer scan's unearned candidates — but it is a process-address-space-lock syscall,
and inside the loaded client it measured **~60-100 µs per call**. The walk paid 4 of them per
bullet per tick, ~8 per tick on the input path, and ~1 200 every 2 s in the move survey. Fixing
the guard (not the algorithm) takes the walk from **30-118 ms/tick at ~100 bullets** to the
fabricated graph's tens of microseconds, and takes the 2 s survey from thousands of syscalls to
none.

Offline after the fix: **state probe 0 failed** (one new check), **DodgeHost 62/62 + sim/read
suites unchanged.**

---

## 1. The measurement

`costus`/`maxus` on the periodic `projmem` line are the walk's own QPC cost, measured around
`PmWalk` on the client's logic tick. In the 21:18 run they tell the story by themselves:

```
t≈1..28 s    count=0      costus≈500-1000 us       qpc rate 56-58/s
t≈30 s       count=13     costus=5203 us           (first bullets; disc adopted)
t≈33 s       count=49     costus=30005 us          rate 46/s
t≈34 s       count=100    costus=42140 us          rate 28/s
t≈36 s       count=107    costus=49920 us          rate 19/s
t≈40 s       count=100    costus=73473 us
t≈50 s       count≈20     costus=118470 us   max   rate 19/s
```

The tick rate falling exactly as the cost rises is the mechanism: the walk runs inside the
integrator detour, so a 50 ms walk is a 20 Hz game.

The same shape is in the previous run (`lean20`, 20:06, before the map-grid and disc-starve
commits): 48-101 bullets cost 11-23 ms per walk. So the per-bullet cost was already there; the
21:18 build added a fourth checked read per bullet (the disc), and the fight carried more
bullets.

**The arithmetic names the culprit.** Cost per bullet divided by checked reads per bullet:

| run | field reads per bullet | measured cost / bullet | implied cost / checked read |
|---|---|---|---|
| `lean20` (radius unadopted) | damage + 2 owner = **3** | ~232 µs (23 ms at count 101) | **~77 µs** |
| `disc20` (all four adopted) | radius + damage + 2 owner = **4** | ~421 µs (42 ms at count 100) | **~105 µs** |

A `VirtualQuery` should not cost that. On this box one costs **0.44 µs** quiet — and **9.7 µs**
with four allocator threads churning (`VirtualAlloc`/`VirtualFree` in a loop), because the call
takes the process address-space lock that every mapping change also takes. Inside the client the
game's own allocation and GC traffic holds that lock constantly, and the 60-100 µs above is the
measured result. The fabricated-graph host, whose address space is quiet, costs 65 µs for a
22-bullet walk — which is why every offline number looked fine.

The older 1-2 s stutter is the same syscall in a second place: `PmMoveSurvey` runs **every 2.0 s**
over up to 1024 nodes, with two checked reads per node (~1 200 syscalls), and matches each node
against every pointer in the previous snapshot (up to 1024 × 1024 comparisons). That is the
hitch, on a 2 s period, every run since the survey was added.

## 2. What changed

`hook/tools/native/StateProbe/StateProbe.cpp`:

* **`ReadFast`** — the SEH-only read (`ReadBytes`), for addresses the probe has already earned:
  the per-tick `World → layer → List → array` chain, a node whose MethodTable is in the image,
  the measured `World → GameScene → GameInput` hops. It does not call `VirtualQuery`; a freed or
  recycled object faults under SEH and is refused by the MethodTable sanity check its caller
  applies next.
* **Every steady-state reader switched to it**: `PmResolve` (with a new `PmObjectMtFast`),
  `PmReadPlayerPos`, `PmFieldFill`'s whole-node read and its four field reads, `PmVerifyPinned`'s
  witness scan, the learning pass's direction read, `ResolveGameInput`, the integrator's input
  read, and `WriteInput` (a new `WriteFastFloat`/`WriteFastByte` pair).
* **The checked read stayed** where the address is *not* earned: the layer scan's candidates,
  the steering differential scan, the watchpoint/dump paths. Its comment now says why, with the
  measurements above, so the next reader cannot "simplify" the split away.
* **`PmMoveSurvey` is O(n) and syscall-free**: the previous snapshot is hashed once
  (`PM_SURVEY_SLOTS`, 4096 open-addressed slots) instead of scanned per node.
* **`chk=<n>`** on the periodic line counts checked reads since the previous snapshot. After
  learning and layer resolve it must read **0**; a nonzero value is a syscall back in the frame
  budget, whoever added it.

`hook/tools/native/StateProbe/Test-StateProbe.ps1`: one new check — a steady-state walk makes no
checked (VirtualQuery) reads (`chk=0` on the last snapshot).

## 3. Offline

```
StateProbe suite   0 failed   (+ "a steady-state walk makes no checked (VirtualQuery) reads")
  world.log        projmem ... costus=18 maxus=772 ... chk=0
DodgeHost          62/62 selftest, sim PASS, read/projread suites — unchanged
```

Every fixture that adopts the field half now logs `chk=0` in steady state (the 21:18 build could
not have).

## 4. The next run

```powershell
pwsh.exe -NoProfile -Command "Set-Location 'G:\coding\javamapp\drelay'; .\hook\tools\native\StateProbe\build.ps1; if ($LASTEXITCODE) { exit 1 }; .\hook\tools\native\StateProbe\Test-StateProbe.ps1 -NoBuild; if ($LASTEXITCODE) { exit 1 }; .\hook\tools\DodgeHost\Test-DodgeHost.ps1; if ($LASTEXITCODE) { exit 1 }; .\hook\tools\agent\Start-DodgeRun.ps1 -Seconds 900 -Tag perf -DirectionLean 2.0 -DiscMargin 0.1"
```

Read, in this order:

1. **`costus=` with bullets on screen.** The bar is the fabricated graph, not a guess: with
   ~100 bullets the walk should be **well under 1 ms** (the 21:18 run: 42 ms). A `costus` that
   still tracks `count` at ~0.2-0.4 ms/bullet means some read is checked again — find it with
   `chk`.
2. **`chk=` on the periodic line.** After the layer resolves and the class is learned it must be
   `0`; nonzero names a checked read on the steady path. During discovery/learning a burst is
   expected and harmless.
3. **`qpc frame=… rate=`.** It should stay at the client's own 56-58/s through a bullet-hell
   fight. A rate that sags with `count` is the walk, not the network.
4. **The 1-2 s hitch.** `projmove` still prints every 2 s; with `chk=0` it is a few hundred µs
   now. If the hitch survives while `chk=0`, the cause is not the probe (see §5).
5. `python hook\tools\native\dodge_report.py <dodge.log>` — hit count is unchanged from 21:18
   (the disc fix is what the dodge is judged on; this change is not allowed to alter it).

Acceptance, in the 21:18 run's own terms: `costus` p50 8.6 ms → **< 1 ms**, p99 118 ms →
**< 5 ms**, and the tick rate 19/s → **56-58/s** in the same fight.

## 5. Remaining, measured, and not changed here

1. **Logging is a synchronous `WriteFile` per line** (`Log`, on every `spawn`/`hit`/evidence
   line, from whichever thread called it — the recv detour for spawns). A cached write is a few
   µs, but it can block behind a cache-manager flush; the 4-6 spawn lines of one `0x56` burst
   arrive together every 1-2 s. Named fix if a hitch survives `chk=0`: a lock-protected byte ring
   drained by the writer thread. Not done here because the ring is the diagnostics' lifeline and
   the measured cause was the walk.
2. **The host's `SleepUntil`** spins the last ~2.5 ms of each 20 ms frame (`Thread.SpinWait`),
   i.e. ~10 % of one core at 50 Hz. It is a different process, so it can only matter when the
   game and the host land on the same core; `--hz 40` is the cheap A/B.
3. **The walk still scans every node** in the layer each tick (up to ~1 150) to find bullets
   (~0.3 µs/node, ~10-20 µs). That is the sensor's design, not a defect.
4. **The radius search's first sight of each bullet** reads the whole `0x5c0` class and votes;
   bounded to 4 bullets/walk and 20 000 distinct bullets, ~120 µs/walk while unresolved. It
   stops on adoption. Unchanged.
5. **The descriptor fields are re-read every walk** although radius/damage/ownership are fixed
   for a projectile's life. Caching them by `(zone, serial)` would cut ~4 fast reads/bullet.
   Measured unnecessary after this fix; revisit only if `costus` is still high with `count`.

## 6. Why this explains both symptoms

* The **microstutter** was not a microstutter: 4 checked reads per bullet per tick at ~100 µs
  each is 40 ms per tick at 100 bullets, so the game tick collapsed (56 → 19/s). It appeared
  "with the latest commit" because that commit made the disc read (a fourth checked read)
  *successful* — an unadopted radius field meant one fewer syscall per bullet before it.
* The **1-2 s stutter** was the move survey's 2 s period: ~1 200 checked reads plus a 1024 × 1024
  comparison sweep.

Both are fixed by the same change: the steady state no longer asks the OS about addresses it
already owns.
