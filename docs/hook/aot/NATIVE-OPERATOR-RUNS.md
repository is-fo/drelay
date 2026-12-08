# Operator runs — what to type, and what to do with what comes back

**Applies to:** the native spikes of [PLAN-NATIVE-HOOK.md](PLAN-NATIVE-HOOK.md). The
measurements were made on the **5.8.3** build; the installed client is now **5.9.0**
(2026-12-08), so runs A and C start with a frame re-measurement and a GC re-derivation
(§A, §C). **Status: all four runs below are scripted and tested — run D is `StateProbe` +
`Enter-World.ps1`, built and measured on 2026-12-08 (`HANDOFF-AGENT-HOOK-DEV.md` §15)** —
and where a run's harness is still offline-only, the section that describes it says so
rather than implying a live result exists.

**Injection no longer needs elevation, and no longer spawns a helper EXE.** The run scripts
default to `-Injector ps`, which does the `LoadLibraryW` injection from the calling shell's
own token — the only mode that works under DSH, where a spawned helper is denied
`OpenProcess` (`HANDOFF-AGENT-HOOK-DEV.md` §3.1). `-Injector exe` keeps the old
`NativeInject.exe` path for an elevated operator shell. On 5.9.0 the client is medium
integrity when launched directly, so `ps` is the default and no UAC prompt appears.

Every run writes a directory under `hook\obj\native\` with the raw log, a report and a
transcript. Nothing writes into the game directory, and no run modifies a game file.

| run | question it answers | state |
|---|---|---|
| **A — the frame** | is there a once-per-frame native anchor, and at what rate | **scripted**: `Run-N1Probe.ps1` |
| **B — the wire** | what bytes does the client send, from what code | **scripted** (same script, run in a world, with the relay) |
| **C — Gate 1** | does a foreign frame survive a collection (observed, not forced since §F13) | **scripted**: `Run-Gate1Probe.ps1` |
| **D — N2, the player** | where the player is, without offsets | **scripted**: `Enter-World.ps1` + `StateProbe` (wire `Move`/`GmHealthUpdate`, behavioural `MoveAngle` scan) |
| **E — projectiles** | can 0x56 spawns be captured and decoded from a real dungeon | **needs an operator**: `Start-LiveRun.ps1`, then take projectile hits |

---

## Before anything: two prerequisites

**1. Build the binaries.** One command each, once per checkout:

```powershell
.\hook\tools\native\N1Probe\build.ps1            # DrelayNativeProbe.dll + ProbeHost.exe
.\hook\tools\native\Gate1Probe\build.ps1         # DrelayGate1.dll + Gate1Host.exe (run C)
.\hook\tools\native\NativeInject\build.ps1       # NativeInject.exe
```

**2. The injected process must be at or below this shell's integrity.** With
`-Injector ps` (the default) a direct launch satisfies that: same user, medium integrity,
no UAC. The `-Injector exe` path still needs an elevated shell and still asks for one; the
old "the game runs elevated" note is stale (`HANDOFF-AGENT-HOOK-DEV.md` §3.2).

**The game must be started through Steam.** A direct launch of
`DarzasDominionGame.exe` only runs a launcher stage that exits after about a second
([NATIVE-MAP.md](NATIVE-MAP.md) §N0.4) — which is why the run script used to be told not
to trust a process younger than `-Settle`.

---

## A — the frame run (menus are enough)

**Purpose:** find the anchor. This is N1's step 2 and the cheapest measurement in the
program.

> **Run this first, and after every game update.** The installed client is **5.9.0**
> (2026-12-08) and the frame RVA is a live measurement, so no earlier value applies.
> 5.9.0 measured **58.9 Hz across 13 frame-rate sites**; the anchor in use is `0x2c60e5`
> (`hook/obj/native/n1-20261208-023733`). `Run-Gate1Probe.ps1` refuses to start without the
> RVA this run reports ([GATE1-GC-ROUTE.md](GATE1-GC-ROUTE.md) §F11).

```powershell
.\hook\tools\native\Run-N1Probe.ps1
```

That is the whole command: 60 seconds, launched through Steam, injected, reported, game
closed. Use `-Seconds 120` for the Gate 1 recipe, whose report is read for the `FRAME`
line. Options worth knowing:

```powershell
.\hook\tools\native\Run-N1Probe.ps1 -Seconds 120        # longer window
.\hook\tools\native\Run-N1Probe.ps1 -NoLaunch           # game already open; just attach
.\hook\tools\native\Run-N1Probe.ps1 -Pid 12345          # one specific process
.\hook\tools\native\Run-N1Probe.ps1 -KeepGame           # leave the game open
.\hook\tools\native\Run-N1Probe.ps1 -NoElevate          # this shell is already elevated
```

**What to do while it runs:** nothing, for the frame question. The client's tick runs in
the menus too. Do not sit in a loading screen.

**What you get**, in `hook\obj\native\n1-<timestamp>\`:

| file | what it is |
|---|---|
| `probe.log` | the raw snapshots: per anchor, the rate and every return address |
| `report.txt` | the same thing sorted into `FRAME` / `MULTIPLE` / `NOISE` / `PAYLOADS` |
| `report.json` | the same, machine-readable, for a later spike to consume |
| `transcript.txt` | the injector's evidence (`result: PASS`, the module base) |
| `drelay-probe.ini` | what this run was configured with, so the log is self-describing |

**How to read the report** — this is the part that matters, because the naive reading is
wrong:

```
FRAME       58.7 Hz (median of 6 frame-rate sites)
            qpc      0x90476e       58.7/s in func 0x904700 (1045 bytes)
            ...
NOISE       2 site(s) above 1 000/s -- a detour on one of these runs per call, not per frame
            qpc      0x8ac186   444782/s in func 0x8ac040
```

- **`FRAME` is the answer.** Those addresses are candidate anchors; each is a return
  address *in the game* that lands after a `QPC` call once per tick. Feed them to
  `nmap.py at` / `nmap.py disasm` to see what calls them.
- **Read the three counters before the verdict.** The anchor table prints
  `seen / listed / unrecorded`: `seen` is how many distinct return addresses had a slot,
  `listed` how many the log printed (every site in the 15–300/s band first, then the
  hottest of the rest, 16 lines), and `unrecorded` any call whose return address got no
  slot at all. `seen 64, listed 8` is a *selection*, not a measurement — and `unrecorded`
  above zero means the site table overflowed. A `FRAME none` verdict now prints those
  numbers itself, because three runs on 2026-10-25 reported exactly that while the game
  was ticking ([NATIVE-MAP.md](NATIVE-MAP.md) §N1, "Four later runs").
- **`NOISE` is the trap.** On this build `QueryPerformanceCounter` is called ~450 000
  times a second by a spin helper. A detour that treated every QPC call as a frame would
  run its body half a million times a second. The report names the site so a later
  detour can refuse it.
- **`PAYLOADS none`** means nothing went through `WSASend`/`send`: the run was a menu
  run or never authenticated. That is run **B**'s job. When payloads *are* dumped and
  start with `16 03 03`, the client speaks TLS to the game server: the anchor then gives
  a call site and a ciphertext length, not a packet.

**The run passes if** `FRAME` exists and its rate is within a few percent of the client's
real frame rate — compare against the relay's own frame window when the relay was up
(N1's exit criterion). It **fails** if `FRAME none`: then either the run was too short,
or the game was loading, or the logged site list hid the frame (read `seen` / `listed` /
`unrecorded` before concluding anything), or the anchor set is wrong for this build — and
that last one is Gate 1 material, not a script problem.

---

## B — the wire run (in a world, with the relay)

**Purpose:** the exact bytes the client sends this frame, and the code that sends them —
the other half of §3.2's anchor set, and the input N2/N3 validate against.

**Order matters.** The relay has to be up before the game connects, or the client talks
to the real server:

```powershell
# 1. the relay (it claims the addresses, so it needs the elevation it asks for)
.\proxy\drelay.ps1

# 2. log the game in, walk into a world, and stand still for a moment
#    (the run script launches the game for you if you have not)

# 3. the probe, attached to the already-running game
.\hook\tools\native\Run-N1Probe.ps1 -NoLaunch -Seconds 120
```

**What to do while it runs:** stand in a world with enemies nearby and let the client
send. Move a little; the point is traffic, not progress. Do **not** close the game
during the window — the script closes it at the end, or pass `-KeepGame`.

**What you get** is the same run directory, and the report should now say:

```
PAYLOADS    8 dumped (the first bytes of each send)
wsasend     WS2_32.dll!WSASend                             58.7    1
```

and `probe.log` has lines like

```
payload wsasend len=25 hex=66 72 61 6d 65 20 31 ...
```

with the RVA of the caller under `site 0x…`. Those RVAs go into `nmap.py at` to find the
net layer's send path, which is where N3's world reader and N2's validation will anchor.

**It passes if** `PAYLOADS` is non-zero and the send anchor's rate is above zero (a
client that sends less than once a frame is normal; zero is not).

> **Changed on 5.9.0:** the client imports `recv`/`send` **by ordinal** and uses those; the
> named `WSASend`/`WSARecv` slots are imported but never called, so before the probe learned
> ordinal resolution every live run said `PAYLOADS none` and the wire looked dead. The probe
> now hooks both, and a live Nexus gives `send` 10.3/s at `0xe38d6c` (func `0xe38ce0`) and
> `recv` 19.3/s at `0xe38c4c` (func `0xe38bc0`), with payloads like
> `00 00 00 0f 4a 00 ...` (a Telepathy `Move`).  Run
> `hook/obj/native/n1-20261208-030429` is the reference. Hand back the
run directory plus the relay's own log for the same window — the relay is the second
observer, and a payload without the wire's view of it is only half the evidence.

---

## C — the Gate 1 torture run (the harness has flown; the forcing call wedged the game)

> **Status 2026-12-08 (5.9.0): the counter is the SERVER GC one, and it moves.** The
> 2026-11-12 run's zero was the *workstation* collector's cell; the client is built with
> `System.GC.Server=true`, so that cell is never written. The harness now reads
> `g_heaps[0] + 0x628` through a static pointer (`-CountPtrRva 0x5ce7080 -CountDerefs 1
> -CountOffset 0x628`), and a 30 s in-world run read **29 -> 30** with the frame detour live
> (`hook/obj/native/gate1-20261208-025219`). Measured rate in an active Nexus is ~0.5
> collections/min, so 650 collections is a 16–30 hour run: the count target is now a plan
> decision, not an instrument question. Full evidence: GATE1 §F16. The 5.9.0 anchors are
> `frame 0x2c60e5`, `collectrva 0x18383a0`, `callbackrva 0x184a6e0`.
>
> **Status 2026-11-10:** four live forcing runs (`every=6`, frame site `0x947b0e`) each
> **wedged the game** — the collect call never returned (`Application Hang`, no fault).
> The first two did it on frame 6; the next two used `-StartAfter 1650` (30 s) and did it
> on frame 1656, one of them driven past the menu. The parked stacks are identical and
> carry `RhpCollect+0x69`, the address F8's foreign-thread deadlock parked on, so
> **forcing is dead on 5.8.4** and the plan's fallback — observation — is the path.
> GATE1 §F12–F13 has the evidence. The next run is the observation probe below.

**This is the gate that decides the program** — Gate 1 of the plan's numbering, and not the
retired JIT build's fingerprint gate, which the plan replaces with calibration (PLAN §3.3;
that calibration gate, N6, is **not implemented yet**). What exists today:

- the first half of the evidence — the probe ran 60 s inside the live game with ≈56 M
  intercepted calls and no fault (detour not immediately fatal, but no collection forced);
- **the harness**: `hook/tools/native/Gate1Probe/` (`DrelayGate1.dll` + `Gate1Host.exe` +
  `Test-Gate1.ps1`, 42 checks passing offline — and offline only: the self-test cannot reach
  the live thread state that F12/F13 wedged on). It holds a detour live on the frame site
  (`0x2c60e5` on 5.9.0; `0x947b0e` was 5.8.4, `0x90476e` 5.8.3), snapshots a collection predicate on entry and
  exit to count `callsWithCollectionInFlight` — entered before a collection started,
  returned after it finished, which is Gate 1's actual question — and reports `calls`,
  `collections`, suspensions/resumes/context reads, `unrecorded` and `gap max` per window;
- **the operator command**: `hook/tools/native/Run-Gate1Probe.ps1` (its own test,
  `Test-RunGate1Probe.ps1`, 43 checks, drives it end to end against the synthetic host);
- **the addresses (5.8.4)**: `RhpCollect` = game RVA `0x1627e00` (what `GC.Collect` lowers
  to, no `this`; re-derived in GATE1 §F11), the collector's gen0 count —
  `dynamic_data_table[0].collection_count` = `0x5821a58` (derived in §F14) **but that is the
  *workstation* cell, and the client runs server GC (§F16): the read is `g_heaps[0] + 0x628`
  behind the pointer slot `0x5ce7080`** —
  `GCHeap::GarbageCollect` = `0x1642b20`, `gc_heap::garbage_collect` = `0x1656810`, the
  QPC wrapper = `0x163a140`; and the measured fact that a gen0 budget is *not* a knob
  (≈7.8 MB of allocation per collection, so frequency follows allocation rate, not config);
- **the observation channel**: the collector's own gen0 count, read from memory with a
  32-bit load (no call — calling `CollectionCount`/`RhpCollect` is what wedged the game in
  §F12/F13); the suspension triple (`SuspendThread`/`ResumeThread`/`GetThreadContext`) is
  still hooked as a second channel, but the 2026-11-11 calibration run could not make it
  fire, so `collectioncount` is the primary counter.

**The command** (from the repository root; it asks for UAC itself and launches the game):

```powershell
# the frame RVA comes from run A's report.txt (FRAME section) -- required on every build
# observation only (no forcing): run in a world, where the client allocates. F14.
# The 0x947b0e below is the 5.8.4 anchor; on 5.9.0 it is 0x2c60e5. The counter is F16's
# server pointer path on 5.9.0 (-CountPtrRva 0x5ce7080 -CountOffset 0x628 -CountDerefs 1).
.\hook\tools\native\Run-Gate1Probe.ps1 -FrameRva 0x947b0e -Predicate collectioncount -Seconds 180
# once that run shows the count moving: the eight runs, ~24 min
.\hook\tools\native\Run-Gate1Probe.ps1 -FrameRva 0x947b0e -Predicate collectioncount -Runs 8 -Seconds 180
.\hook\tools\native\Run-Gate1Probe.ps1 -FrameRva 0x947b0e -Variant alloc      # the two variants
.\hook\tools\native\Run-Gate1Probe.ps1 -FrameRva 0x947b0e -Variant callback   # the plan mandates both
```

The script refuses to start without `-FrameRva`: the frame site is a live measurement on
every build, and no earlier value applies (the block above still carries 5.8.4's `0x947b0e`
because it is the recorded command — substitute run A's `FRAME` site). The GC side
*is* pinned, and on a server-GC client it is a **pointer path**, not a flat cell (§F16):
`countptrrva 0x5ce7080`, `countderefs 1`, `countoffset 0x628` for 5.9.0's gen0 count;
`collectrva 0x18383a0` (`RhpCollect`, only used by `callinframe`; re-matched from the
10.0.13 fingerprints — §F11) and `callbackrva 0x184a6e0` (the six-instruction QPC wrapper,
`python hook\tools\native\nmap.py qpc-wrapper`).  Passing an explicit `-CountRva` still
selects the old flat read, which is what the offline self-test uses.

**What to do while it runs:** for `collectioncount`, be **in a world** — the counter only
moves when the client allocates, and a menu may allocate nothing (that is exactly what the
2026-11-11 run could not distinguish). The tick runs in a world too. The proxy is optional
for Gate 1; a running relay is the frame-count witness and costs nothing. If the game is
already open, `-NoLaunch` attaches to it instead of launching one; `-KeepGame` leaves it
open at the end.

**What the run has to show** (the managed-era Phase 2 instrument, *adapted* — GATE1 §0 lists
what the native build replaces):

1. the detour live on the chosen frame anchor, steady state;
2. **eight runs**, each with the *agreed* collection target (650 as written; at the measured
   ~0.5 collections/minute that is a 16–30 h series — GATE1 §F16), counted through the
   server pointer path (`-CountPtrRva 0x5ce7080 -CountOffset 0x628`, §F16).
   Forcing in-frame (`callinframe`) is dead: every attempt hung the game (§F13 and §F12), so
   the count is observed, not induced;
3. then two variants: one that allocates inside the detour, one that calls back into the
   game (the expected failure mode — measure it, do not assume it);
4. pass = no fault in any of the eight, and the frame callback count still matching the
   relay's window; fail = a collector fault, a hang, or the game dying.

**What you get**, in `hook\obj\native\gate1-<timestamp>\`: `gate1.log`, `summary.txt` (the
parsed totals and a `RESULT:` line), `transcript.txt` (the injector's evidence) and
`drelay-gate1.ini`. A `-Runs N` series adds `run1..runN\` and a `torture.txt` with one row
per run and the totals.

**How to read it:** `RESULT: PASS`, `faults 0`, `restored: every slot`, `collections` above
zero and the series' target met (`target 650: met` only if the plan keeps 650, §F16), `gap max` tens of milliseconds (not
thousands). In `collectioncount` mode the log also prints the absolute count each window;
`in flight` will be near zero (the detour body is microseconds). A run that reports
`still alive but the harness stalled` with a log that stops mid-window is the F8/F13
deadlock signature (a frozen game, not a crash); `faults` above zero is a collector fault
and is a Gate 1 answer too.

The design, the route verdicts and the measured evidence behind all of the above are in
**[GATE1-GC-ROUTE.md](GATE1-GC-ROUTE.md)**; §F8 records that a foreign thread cannot enter
`RhpCollect`, §F9 the in-frame rehearsal that works, and §F10 the operator script and the
corrected 650 rule.

---

## D — N2, the player (built and measured, 2026-12-08)

> **Status: the instrument exists and works.** `hook/tools/native/StateProbe/` reads the
> player from the wire (no memory offsets), finds `MoveAngle` by behaviour, and steers a
> validated heading. The original §D design — scan memory for the relay's `GmMove` float
> pair — was built and used as the scanner's coverage check (it finds ~100 exact copies of
> the position pair), but the player's *live* position does not need a memory search: the
> client puts it in its own `Move` packet. Read
> [`hook/tools/native/StateProbe/README.md`](../../../hook/tools/native/StateProbe/README.md)
> first; the commands are:

```powershell
# one shot: launch, reach a world, inject, discover MoveAngle, validate the write
.\hook\tools\agent\Enter-World.ps1 -DllPath .\hook\tools\native\StateProbe\bin\DrelayState.dll
# (write bin\drelay-state.ini with log=..., frameriva=0x2c60e5, seconds=180,
#  discover=1, live=1 first; Enter-World prints the pid)

# drive it through the shared block (this is the decision-host seam)
.\hook\tools\agent\Steer-Live.ps1 -Angle 1.5707964 -Seconds 2
.\hook\tools\agent\Steer-Live.ps1 -Read
.\hook\tools\agent\Steer-Live.ps1 -Stop

# a wire capture of the same run, decoded without the relay
python hook\tools\native\wire_census.py hook\obj\native\state-<stamp>\state.log
```

The run directory holds `state.log`: the header, per-window snapshots, the discovery
candidate list, then one `frame S/R ... hex=` line per Telepathy frame. The 5.9.0
reference numbers: frame site `0x2c60e5` at 58.9 Hz; Move 5/s; `Update` 5/s;
`Projectiles` 2/s in an idle Nexus. The offline harness is `Test-StateProbe.ps1` (17
checks).

**What still needs an operator:** the probe itself needs none. The game must be focused
while a heading is commanded (the probe holds a movement key, and the client gates input on
focus). Since the fourth session the probe takes its own window back while `cmdSteer` is set
(`focusguard=1`) and publishes `focus`/`held`, so an agent session that loses the foreground
to the GUI no longer produces the old silent `moved=0.00`.

---

## E — the projectile capture (needs an operator, scripted 2026-12-08)

**Question:** can the client's own plaintext `Projectiles` (0x56) frames be decoded from
the same tap the probe already has, and do they describe the spawns the operator sees on
screen? The offline half is answered: `hook/tools/native/wire_projectiles.py` walks 6 654 of
6 697 frames from the 2026-12-08 relay log exactly (43 rejected: the unreversed
`AoeProjectile` bomb block), including the `Game_Slave#` sessions a dungeon is logged under.
It also corrected `AngleGap` to a float in
[`WIRE-STATE-SPEC.md`](WIRE-STATE-SPEC.md) §2.4. The in-process half is answered as well:
the DLL decodes 0x56 into the `drelayProjectiles` ring, publishes frames with an aoe tail
instead of dropping them, and `Test-StateProbe.ps1` pins both cases (22 checks green). The
**dungeon** half has now been flown twice below; what remains is joining a spawn to the
damage it causes, which is the solver's input.

**The run.** One command starts everything and leaves the playing to the operator:

```powershell
.\hook\tools\agent\Start-LiveRun.ps1 -Tag ambush -Seconds 1800
```

It writes a fresh `bin\drelay-state.ini` (log under `hook\obj\native\ambush-<stamp>\`),
launches the client, reaches a world, injects `DrelayState.dll`, and waits up to 90 s for
`discover FOUND`. When it prints `LIVE RUN`, do this:

1. walk through a portal into a dungeon with enemies;
2. let enemies shoot you — **take real hits**, do not only kite out of range; a death is
   fine;
3. if the map allows it, stand in the open for 20–30 s in front of a shooter, so the
   capture contains a clean spawn → flight → hit sequence;
4. leave the client at any point and press Enter in the script's window.

Do not run `Steer-Live.ps1` or `Walk-To.ps1` during the capture: they command movement and
would confound "what the operator did" with "what the host did". The probe does not steer
unless a host sets `cmdSteer`.

**If it does not come up:** the script waits 90 s for `discover FOUND` and then throws with
the probe log path. One of five smoke runs stopped writing the log inside the discovery
scan and never finished, while the client stayed responsive; closing the client and rerunning
worked, and the next run discovered **27** copies. If it repeats, keep the log — that hang is
the only unexplained failure seen from this script, and it has not been reproduced.

**First operator run (2026-12-09 00:05, `ambush-20261209-000541`).** Forty-six seconds in
a dungeon, then the relay's auto-nexus escaped at low HP. The probe decoded **154 `0x56`
frames / 214 spawns / 5 rejected** while HP fell **698 → 330**; the run is the first proof
that the in-process walk survives real dungeon traffic, not just the Nexus. Two lessons:

- The relay's own `relay-*.log` was **not** a complete record of that window (224 S→C lines
  in the last 45 s against **3 640** frames the in-process tap counted), and the event log
  had stopped at 23:24. So the probe now writes one durable `spawn` line per projectile
  (`spawnlog=1`, which this script sets): the ring is in-memory and dies with the client.
- Auto-nexus will end a capture the moment HP crosses the threshold. That is the relay doing
  its job, not a hook fault; a longer capture needs the threshold lowered or the operator to
  break line of sight before it fires.

**Second run (2026-12-09 00:14, `ambush-20261209-001432`).** 226 s: **391 frames / 451
spawns / 45 rejected**, every rejection an aoe tail (now skipped instead; see the probe README).
422 of the spawns are dungeon-scale (`x` 1432–1934) from 52 owners, `amount` 1–3, `gap`
5/10/20 degrees — a real threat-set corpus. HP stayed 669–698, so this one is ammunition for
the solver, not a hit-timing corpus.

**Hits run (2026-12-09 00:37, `hits-20261209-003744`).** The operator stood in fire, as
asked. The capture was still open when it was joined, and the first pass matched **34
enemy-projectile hits** to their spawns through `ProjHit`'s `ProjectileId`: flight
**0.13–3.61 s (p50 0.54)**, spawn→player distance 0.94–16.27 u, average speed
**4.1–19.1 u/s (p50 10.4)**. That is the first measured projectile-speed distribution, and
it says the dodge has about half a second from spawn to impact in this dungeon — the number
the solver work was missing.

**What comes back.** The script prints:

| path | what it is |
|---|---|
| `hook\obj\native\ambush-<stamp>\state.log` | the probe: snapshots, discovery, and the wire census/hex |
| `proxy\work\logs\events-*.jsonl` (newest) | the relay's structured wire log for the same window — ground truth with timestamps |
| `proxy\work\logs\relay-*.log` | the relay's raw console: every frame with hex, which is what the decoder eats |

**Acceptance.** `python hook\tools\native\wire_projectiles.py <newest relay-*.log>` decodes
the dungeon's frames with no rejects except the `AoeProjectile` bomb block, the spawn count
per second rises when the operator is under fire, and
`.\hook\tools\agent\Read-Projectiles.ps1 -Last 20` shows the same spawns (position, angle,
owner) the relay logged for that window. The next step after that is the decision host,
which consumes the ring; no new decoder is needed for the dungeon.

---

## Refusals, and what they mean

The run script refuses to start on a missing precondition, and each message names its own
cause — a precondition check, not the N6 fail-closed self-check gate, whose checks are still
unimplemented:

| message | cause |
|---|---|
| `the probe DLL is not built` | run `hook\tools\native\N1Probe\build.ps1` |
| `the Gate 1 harness is not built` | run `hook\tools\native\Gate1Probe\build.ps1` |
| `the injector is not built` | run `hook\tools\native\NativeInject\build.ps1` |
| `not elevated -- relaunching this script elevated` | only with `-Injector exe`; the default `ps` mode needs no elevation |
| `OpenProcess failed: error 5` | the target is higher integrity than this shell — run the game directly, or use an elevated broker |
| `no 'DarzasDominionGame.exe' process older than 2000 ms` | the game never started, or only the launcher stage did; check Steam |
| `-Runs above 1 launches the game itself each time` | a series cannot reuse an attached process: drop `-NoLaunch`/`-Pid` |
| `PAYLOADS none` (a report line, not a failure) | a menu run, or no login: the wire anchors are untested |

## Housekeeping

- The probe **restores every IAT slot** when its window ends and says so in the log
  (`every slot restored`). The DLL itself stays loaded until the process exits; that is
  harmless, and closing the game clears it.
- The run script closes the game it started unless `-KeepGame` is given.
- A run directory is evidence: do not delete one whose numbers have not been copied into
  a document yet.

## Checking the instruments (no game needed)

```powershell
.\hook\tools\Test-NativeTools.ps1                  # 39 checks: the image, the metadata, the call graph
.\hook\tools\native\N1Probe\Test-Probe.ps1         # 12 checks: the probe's mechanism
.\hook\tools\native\Test-RunN1Probe.ps1            # 20 checks: the N1 operator script, against the synthetic host
.\hook\tools\native\Gate1Probe\Test-Gate1.ps1      # 42 checks: the Gate 1 harness, against the synthetic host
.\hook\tools\native\Test-RunGate1Probe.ps1         # 43 checks: the Gate 1 operator script, end to end
```
