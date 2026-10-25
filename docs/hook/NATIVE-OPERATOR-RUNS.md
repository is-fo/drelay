# Operator runs — what to type, and what to do with what comes back

**Applies to:** the native spikes of [PLAN-NATIVE-HOOK.md](PLAN-NATIVE-HOOK.md), on the
5.8.3 build. **Status: two of the four runs below are scripted and tested; two are not
built, and this document says so in the section that describes them** rather than
implying a harness exists.

Every run writes a directory under `hook\obj\native\` with the raw log, a report and a
transcript. Nothing writes into the game directory, and no run modifies a game file.

| run | question it answers | state |
|---|---|---|
| **A — the frame** | is there a once-per-frame native anchor, and at what rate | **scripted**: `Run-N1Probe.ps1` |
| **B — the wire** | what bytes does the client send, from what code | **scripted** (same script, run in a world, with the relay) |
| **C — Gate 1** | does a foreign frame survive a forced collection | **not built** — needs one static prerequisite (§C) |
| **D — N2, the player** | where the player object and its offsets are | **not built** — needs a memory-reading probe variant (§D) |

---

## Before anything: two prerequisites

**1. Build the two binaries.** One command each, once per checkout:

```powershell
.\hook\tools\native\N1Probe\build.ps1            # DrelayNativeProbe.dll + ProbeHost.exe
.\hook\tools\native\NativeInject\build.ps1       # NativeInject.exe
```

**2. The game runs elevated on this machine** (Steam is started as administrator), so
injection needs an elevated shell. `Run-N1Probe.ps1` handles that itself: it detects a
medium-integrity shell and relaunches itself with a UAC prompt. If you would rather do
that yourself, open an elevated PowerShell and pass `-NoElevate`.

**The game must be started through Steam.** A direct launch of
`DarzasDominionGame.exe` only runs a launcher stage that exits after about a second
([NATIVE-MAP.md](NATIVE-MAP.md) §N0.4) — which is why the run script used to be told not
to trust a process younger than `-Settle`.

---

## A — the frame run (menus are enough)

**Purpose:** find the anchor. This is N1's step 2 and the cheapest measurement in the
program.

```powershell
.\hook\tools\native\Run-N1Probe.ps1
```

That is the whole command: 60 seconds, launched through Steam, injected, reported, game
closed. Options worth knowing:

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
- **`NOISE` is the trap.** On this build `QueryPerformanceCounter` is called ~450 000
  times a second by a spin helper. A detour that treated every QPC call as a frame would
  run its body half a million times a second. The report names the site so a later
  detour can refuse it.
- **`PAYLOADS none`** means nothing went through `WSASend`/`send`: the run was a menu
  run or never authenticated. That is run **B**'s job.

**The run passes if** `FRAME` exists and its rate is within a few percent of the client's
real frame rate — compare against the relay's own frame window when the relay was up
(N1's exit criterion). It **fails** if `FRAME none`: then either the run was too short,
or the game was loading, or the anchor set is wrong for this build — and that last one is
Gate 1 material, not a script problem.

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

**It passes if** `PAYLOADS` is non-zero and `wsasend`'s rate is at or above the frame
rate (a client that sends less than once a frame is normal; zero is not). Hand back the
run directory plus the relay's own log for the same window — the relay is the second
observer, and a payload without the wire's view of it is only half the evidence.

---

## C — the Gate 1 torture run (not built)

**This is the gate that decides the program**, and there is **no script for it yet**.
What exists is the first half of the evidence: the probe ran 60 s inside the live game
with ~56 million intercepted calls and no fault. That says the detour is not immediately
fatal; it does **not** say a foreign frame survives a collection, because no collection
was forced.

**What the run has to do** (the Phase 2 instrument, reused):

1. the detour live on the chosen frame anchor, steady state;
2. **eight runs**, each with **650 forced full blocking compacting collections** between
   frames;
3. then two variants: one that allocates inside the detour, and one that calls back into
   the game (the expected failure mode — measure it, do not assume it);
4. pass = no fault in any of the eight, and the frame callback count still matching the
   relay's window; fail = a collector fault, a hang, or the game dying.

**The prerequisite, and it is concrete.** Forcing a collection means calling the AOT
runtime's own collector, and there is no managed host to call it from. The address of
`GC.Collect` (or the allocator, for the allocation variant) lives in the ReadyToRun
**method map** — sections `id 301`–`336` of the header already located in §N0.3 — which
maps every method to its code. So the next task is:

> extend `hook/tools/native/metablob.py` to parse RTR section `id 301` and resolve the
> `System.GC.Collect` method record to an address; then a probe variant calls it from a
> worker thread and counts collections.

Until that exists, a "torture" run would be a guess dressed as a test. The honest interim
position is what NATIVE-MAP.md §N1 records.

---

## D — N2, the player (not built)

The decisive gate. Its instrument is a **different** probe: one that

1. reads the player's position from the wire (`GmMove`, via the relay) each frame;
2. scans the process for float triples matching it (the plan's self-validating search);
3. watches the winner for a write, to find the movement integrator and the input struct.

None of that exists yet, and it is not a flag on the N1 probe: the N1 probe deliberately
never reads game memory. What can be done today is the static half — the metadata
type graph ([NATIVE-MAP.md](NATIVE-MAP.md) §N0.3) gives every surviving type's field
count and order, which is the shape a candidate struct has to match — and that is
prerequisite work, not an operator run.

---

## Refusals, and what they mean

The run script fails closed, and each message names its own cause:

| message | cause |
|---|---|
| `the probe DLL is not built` | run `hook\tools\native\N1Probe\build.ps1` |
| `the injector is not built` | run `hook\tools\native\NativeInject\build.ps1` |
| `not elevated -- relaunching this script elevated` | normal on a medium shell; a UAC prompt follows |
| `OpenProcess failed: error 5` | the target is higher integrity than the injector — the game runs elevated, so use an elevated shell |
| `no 'DarzasDominionGame.exe' process older than 2000 ms` | the game never started, or only the launcher stage did; check Steam |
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
.\hook\tools\Test-NativeTools.ps1              # 34 checks: the image, the metadata, the call graph
.\hook\tools\native\N1Probe\Test-Probe.ps1     # 11 checks: the probe's mechanism
.\hook\tools\native\Test-RunN1Probe.ps1        # 19 checks: the operator script itself, against the synthetic host
```
