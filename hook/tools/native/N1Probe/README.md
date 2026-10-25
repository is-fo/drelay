# `N1Probe/` — which native API is called per frame, from where, at what rate

This is Spike **N1**'s first instrument
([PLAN-NATIVE-HOOK.md §4 N1](../../../../docs/hook/PLAN-NATIVE-HOOK.md)). It answers one
question with one measurement: *inside the running game, which imported native API is
called once per frame, and what code calls it?*

It is the cheapest experiment in the native-hook program — cheaper than a detour, cheaper
than a memory search — and it decides whether the anchor strategy is real.

## What it does

`DrelayNativeProbe.dll` rewrites the **main module's import address table** entries for a
watched set of functions. One 8-byte store per anchor intercepts every caller of that
import in that module, and nothing else in the process is affected. It does not patch
function bodies, it does not use MinHook, and it never calls into the game.

| watched | why |
|---|---|
| `QueryPerformanceCounter`, `QueryPerformanceFrequency` | the plan's §3.2 frame candidate |
| `Sleep`, `SleepEx`, `SwitchToThread`, `GetTickCount64`, `GetSystemTimeAsFileTime` | the other ways a MonoBehaviour tick can rate-limit itself — measured rather than assumed |
| `WSASend`, `WSARecv`, `send`, `recv`, `select` | §3.2's wire anchors, plus the payload bytes |

The hot path is a counter and a fixed-size site table: no allocation, no locks, no file
I/O, no calls into the game. A probe that perturbs the frame it measures would answer the
wrong question. A worker thread writes a snapshot every 5 s, so the log shows a **rate**
(nothing else distinguishes a per-frame call from a startup helper), and every logged
address is an **RVA** — return address minus the module base — so a line goes straight
into `nmap.py at`.

## Running it

Against the synthetic host (no game, ~12 s, 11 checks):

```powershell
.\hook\tools\native\N1Probe\Test-Probe.ps1
```

**Against the game, use the operator script** — it makes the run directory, writes the
probe's own ini, launches through Steam, waits past the launcher stage, injects from an
elevated process, waits for the window to end and reports:

```powershell
.\hook\tools\native\Run-N1Probe.ps1
```

One command, and the guide for it (including the run in a *world*, with the relay, for
the wire anchors) is [NATIVE-OPERATOR-RUNS.md](../../../../docs/hook/NATIVE-OPERATOR-RUNS.md).

Doing it by hand is possible and is what the script automates:

```powershell
Start-Process "steam://rungameid/1895130"          # stage 1 exits by itself in ~1 s
.\hook\obj\native\bin\NativeInject.exe --settle 2000 `
    --name DarzasDominionGame.exe `
    --dll hook\tools\native\N1Probe\bin\DrelayNativeProbe.dll
# then read <dll dir>\drelay-native-probe.log (or drelay-probe.ini's `log =`)
```

Environment: `DRELAY_PROBE_LOG` (path), `DRELAY_PROBE_SECONDS` (default 60, then it
writes a final snapshot, restores every slot and stops), `DRELAY_PROBE_PAYLOADS` (how many
send payloads to hex-dump, default 8).

**Set `DRELAY_PROBE_LOG` to a path you can write.** Under an agent harness the child is
confined to the workspace and `%TEMP%` writes can fail silently — a probe whose log could
not be opened looks exactly like a probe that found nothing. Use
`hook\obj\native\probe.log`.

## What the output means

```
qpc      KERNEL32.dll!QueryPerformanceCounter hooked hits=162 rate=32.3/s sites=1
    site 0x12bf  hits=162
wsasend  WS2_32.dll!WSASend                 hooked hits=162 rate=32.3/s sites=1
    payload wsasend len=25 hex=66 72 61 6d 65 ...
```

- a **60 Hz game** produces `rate≈60/s` on the tick anchor and a single dominant site; a
  startup helper produces one burst and then zeros;
- `sites=N` is the number of distinct return addresses: one site is a frame loop, many
  sites is a utility (the runtime's timing helper showed two on the synthetic host);
- the site RVAs are the root set for N0.2's call-graph questions — `nmap.py at 0x…`,
  `nmap.py callers`, `nmap.py disasm`.

## The first live run (2026-10-25, menu state)

Injected into the running game for 60 s: `QueryPerformanceCounter` at ~400 000/s with one
site carrying ~391 000/s (a spin helper) and **seven sites at 58.8/s** — the frame
cadence, measurable and independent of the noise; `Sleep` ~500/s on one site;
`SwitchToThread` ~300/s; `WSASend`/`WSARecv` zero (no login). ≈56 M intercepted calls, no
fault. The numbers and what they mean are in
[NATIVE-MAP.md §N1](../../../../docs/hook/NATIVE-MAP.md). Note that the game runs
**elevated**: the injector needs an elevated shell (`OpenProcess` error 5 otherwise).

## What this does not prove

The offline self-test proves the *mechanism*: the IAT walk finds the anchors, a
trampoline logs the right caller, the rate is right, the payload arrives, the slots are
restored. The live run proves the mechanism survives the real AOT process for 60 s, which
is **not** Gate 1: the collector was never forced to collect under the detour. **Gate 1 —
whether a foreign frame survives a forced full compacting collection — is still N1's
outstanding step**, and the wire anchors are still untested until a run with a character
in a world.
