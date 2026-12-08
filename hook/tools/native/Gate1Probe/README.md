# Gate1Probe — the Gate 1 torture harness

A second probe DLL (`DrelayGate1.dll`) that runs **our code once per frame inside a
native transition**, so an AOT collection can start while our frame is on the stack —
and reports, per window, the frame callback count and how many of those calls span a
collection.

It is not the N1 probe. N1 deliberately only counts calls and never touches game
state; this one is the instrument [GATE1-GC-ROUTE.md §6.1](../../../../docs/hook/aot/GATE1-GC-ROUTE.md)
specifies, and it copies N1's proven mechanism rather than inventing a new one:

* the main module's **import table is walked by hand** and one 8-byte IAT slot is
  rewritten per watched import — no MinHook, no code-body patches, no pinned RVAs;
* every hit is logged as an **RVA** (return address minus the module base);
* the hot path is counters and a fixed site table: **no allocation, no locks, no file
  I/O** (the only exceptions are `variant=alloc` and `variant=callback`, which are opt-in);
* a worker thread writes one snapshot per window, and **every slot is restored on
  unload** (the log ends `every slot restored`).

## What one window reports

```
== t=2.0s (interval 2.0s) ==
predicate=suspend variant=none frame=0x90476e framemode=exact
calls=126 callsWithCollectionInFlight=0 collections=31
suspensions=31 resumes=31 getcontext=31
qpc hits=2520126 rate=1257881.7/s sites=2 unrecorded=0
    site 0x100f  hits=126
    site 0x107b  hits=2520000
gap max=279798 ticks (27.980 ms)
```

* `calls` — hits whose return address is the configured frame site (not every QPC hit;
  the game calls QPC ~500 000×/s, mostly from a spin helper — see NATIVE-MAP §N1);
* `callsWithCollectionInFlight` — the actual Gate 1 question. The detour snapshots the
  predicate counter on entry and on exit; if it moved, a collection started or finished
  while our frame was on the stack;
* `collections` — the predicate's per-window count (`suspensions` in `suspend` mode);
* `resumes` / `getcontext` — the other two thirds of the suspension triple, counted
  alongside so the log can tell "a thread was suspended" from "a stack was walked";
* the eight most interesting QPC sites: **frame-band sites first (15–300/s), then the
  hottest of the rest** — the fix for the N1 defect where a 1.3M/s spin site hid the
  56 Hz frame site;
* `unrecorded` — calls whose return address got no site slot (the 512-slot table);
* `gap max` — the largest wall-clock gap between consecutive detour entries, in QPC
  ticks and ms. A suspension of the frame thread shows up here as a gap; a detour that
  never returns shows up as a missing snapshot.

## Predicate modes (`predicate`)

| mode | what it does |
|---|---|
| `callinframe` | **The safe forcing mode (F8/F9).** Every `callinframe_every`th matching frame call, the detour body — which runs on the frame thread, a thread the runtime already knows — calls `collectrva` as a collect function, bumping the predicate counter before and after. The frame that forces the collection is itself counted in `callsWithCollectionInFlight`. The call is wrapped in `__try/__except`: a fault is recorded (`FAULT in-frame collect call at 0x… code=0x…`) and further calls are skipped, never retried silently. `collectrva=0` leaves the mode on and the call off (observation only). |
| `suspend` (default) | Hooks `SuspendThread` in the same IAT and counts a successful suspension of a thread that is not the caller; `ResumeThread` and `GetThreadContext` are hooked and counted too. This is the DLL's default because the game image imports all three (KERNEL32 IAT `0x16e27b0` / `0x16e2660` / `0x16e27c0`) and imports no ETW write entry point, but the 2026-11-11 calibration run got 0 suspensions in 180 s while frames ran at 57.3/s (GATE1 §F14) — use `collectioncount` when the count itself must be ground truth. |
| `collectioncount` | Reads the collector's own gen0 count from memory: `dynamic_data_table[0].collection_count` at `countrva` (5.8.4: `0x5821a58`). A 32-bit load, **not a call** — calling `GCHeap::CollectionCount` is in the same deadlock class as F13. Each window's `collections` is the counter's delta; the absolute value is printed as `collectioncount value=…`; the same value is the in-flight epoch. `countrva=0` or an unreadable RVA falls back to `none` with a log line, never a quiet zero. This is the operator script's default predicate. |
| `call` | A worker thread calls the function at `collectrva` every `collectms` ms. **Measured-unsafe for the real collector**: an injected worker thread has no runtime `Thread`/GC state, so `RhpCollect` deadlocks in `Thread::WaitForGC` (no crash, no collection, frozen process — `hook/work/gc-route/rhpcall/memo.md`). It is kept because it is the harmless synthetic self-test's fast-call path and because the negative is worth preserving; the log prints a loud one-time warning when it is selected with a non-zero `collectrva`. Do not point it at a real GC entry. `collectms=0` means "as fast as possible". |
| `none` | The predicate is always 0: the N1Probe-equivalent count. Sanity mode. |

If `suspend` is requested and the module does not import `SuspendThread`, the log says
`predicate=suspend unavailable: not imported` and falls back to `none` — an off-image
case only, since the game does import it. `collectioncount` similarly logs
`predicate=collectioncount unavailable: countrva=0` (or `… is not readable`) and falls
back to `none`, so a wrong-build RVA cannot masquerade as "zero collections".

**Extension point:** an ETW-derived predicate replaces `PredicateBegin`/`PredicateEnd`
in `Gate1Probe.cpp` (they only bump `g_epoch`); the detour's entry/exit comparison and
the whole report stay unchanged. `collectioncount` is the first non-ETW predicate added
this way: `PredicateEpoch()` returns the loaded counter instead of `g_epoch`.

## Variants (`variant`, off by default)

| variant | what it does |
|---|---|
| `alloc` | `malloc(64)` + touch + `free` inside the detour. |
| `callback` | Calls a configured AOT function RVA from inside the detour. Default `callbackrva=0x15eaaa0`, the QPC P/Invoke wrapper the workbench documents as a six-instruction pure wrapper; a local scratch value makes it harmless. This is the expected-to-fail variant. |

## Configuration

`drelay-gate1.ini` beside the DLL, one `key = value` per line (`#`/`;` comments).
Environment `DRELAY_GATE1_<KEY>` overrides each key (uppercase). Numeric values accept
`0x` prefixes.

| key | env | default | meaning |
|---|---|---|---|
| `log` | `DRELAY_GATE1_LOG` | `<dll dir>\drelay-gate1.log` | where to write |
| `seconds` | `DRELAY_GATE1_SECONDS` | `0` | run limit; 0 = until unloaded |
| `window` | `DRELAY_GATE1_WINDOW` | `5` | snapshot interval, seconds |
| `frameriva` | `DRELAY_GATE1_FRAMERIVA` | `0x90476e` | frame QPC return address (RVA); `0x8ac07e` is the alternative |
| `frameriva2` | `DRELAY_GATE1_FRAMERIVA2` | `0x8ac07e` | second accepted exact frame site |
| `framemode` | `DRELAY_GATE1_FRAMEMODE` | `exact` | `exact` = return address equals `frameriva`; `function` = `frameriva <= rva < frameriva + framefnsize` (used by the offline host, whose site is function-relative) |
| `framefnsize` | `DRELAY_GATE1_FRAMEFNSIZE` | `0x40` | range size for `framemode=function` |
| `predicate` | `DRELAY_GATE1_PREDICATE` | `suspend` | `none` / `suspend` / `collectioncount` / `call` / `callinframe` |
| `countrva` | `DRELAY_GATE1_COUNTRVA` | `0` | `collectioncount`: RVA of the 32-bit gen0 collection counter. 0 disables the mode. 5.8.4 value: `0x5821a58` |
| `collectrva` | `DRELAY_GATE1_COLLECTRVA` | `0` | function RVA called by the `call` and `callinframe` predicates; `0` disables the call (ignored by `collectioncount`) |
| `collectms` | `DRELAY_GATE1_COLLECTMS` | `1000` | interval between `call`-predicate calls; 0 = as fast as possible |
| `callinframe_every` | `DRELAY_GATE1_CALLINFRAME_EVERY` | `650` | `callinframe`: matching frame calls per forced collection (650 is the Gate 1 number) |
| `callinframe_start` | `DRELAY_GATE1_CALLINFRAME_START` | `0` | `callinframe`: matching frames to skip before the first forced collection. Set it to let the client finish starting up — the 2026-11-10 live runs collected on frame 6 and wedged (§F12) |
| `variant` | `DRELAY_GATE1_VARIANT` | `none` | `none` / `alloc` / `callback` |
| `callbackrva` | `DRELAY_GATE1_CALLBACKRVA` | `0x15eaaa0` | AOT function called by `variant=callback` |

**The built-in defaults are the 5.8.3 values** (`frameriva 0x90476e`, `callbackrva
0x15eaaa0`, and `countrva 0`). The installed client is 5.8.4, where the QPC wrapper is
`0x163a140`, the gen0 counter is `0x5821a58`, and the frame site has to be re-measured;
`Run-Gate1Probe.ps1` writes every value (including `countrva`) into the ini for this
reason, and should be the way a live run is configured. Its default predicate is now
`collectioncount`, not `callinframe`.

## Build and offline self-test

```
cd hook\tools\native\Gate1Probe
.\build.ps1            # vswhere + vcvars64, /W4 /WX /MD /O2, into .\bin
.\Test-Gate1.ps1       # builds if needed, then runs every phase (~45 s)
```

For a **live** run do not assemble the ini by hand: `..\Run-Gate1Probe.ps1` writes it,
launches the client through Steam, injects elevated, records, parses `summary.txt` and
closes the game (`-Runs 8` for the torture series; `-Variant alloc`/`callback` for the two
plan-mandated variants). Its own test is `..\Test-RunGate1Probe.ps1`.

`Gate1Host.exe` is a synthetic console host: a `~60 Hz` frame loop calling QPC inside one
noinline function, a deliberate hot QPC site (~20 000 calls/frame, the N1 trap), an
exported trivial function for the `call`/`callinframe` predicates, an exported
`BOOL(LARGE_INTEGER*)` function for `variant=callback`, an exported 32-bit counter
(`count-rva`) plus a `--emit-collections` thread that bumps it, and (with `--suspend`) a
helper thread that is really suspended, context-read and resumed. `--inject-me [seconds]`
runs the same loop and loads nothing, so it is the live target the operator script's test
injects into (`--emit-collections` works there too); `--slow-collect` makes the fake
collect sleep 2.5 s, which is how the stall detector is tested. `Test-Gate1.ps1` asserts
(42 checks): the DLL loads and hooks; the frame filter sees ~60/s while the hot site is
ignored; `none` gives 0 collections; `call` gives collections > 0 **and**
`callsWithCollectionInFlight` > 0 in at least one window, and prints its measured-unsafe
warning; `collectioncount` recovers the host's exported counter delta **exactly** from the
memory read alone, with 0 collect attempts, and the counter RVA is named in the log;
`callinframe` invokes `collectrva` exactly `floor(matching-calls /
callinframe_every)` times (cross-checked against the host's own invocation counter) with
a frame counted in flight; `callinframe_start` skips the first N frames (cross-checked the
same way); `collectrva=0` disables that call while still naming the mode; a slow collect
produces the `stall:` block with a resolved stack; `suspend` counts real suspensions with matching resumes and context reads; `alloc`
and `callback` both run without crashing; the gap metric is reported; every slot is
restored. Logs land in `hook\obj\native\gate1-selftest\`.

`callinframe` calls `collectrva` through a `void (*)(int generation, int mode, int
blocking)` type with `(0, 2, 1)` — the triple the runtime's own `GC.Collect` wrapper
passes. `RhpCollect` reads `ecx`/`edx`/`r8d` before it reaches the heap, so a bare
`void(void)` call would make the generation whatever the previous import call left in a
caller-saved register. The off-image self-test uses the host's harmless function, which
ignores the arguments.

`collectms=0` is used for the `call` phase: a fast harmless call is the only way to make
a synthetic frame reliably land *inside* a collection, because the detour body is
microseconds and a real collection boundary is a point in time.

## What this does not prove

**It has run inside the game, and the frame half is now measured there** (F12/F13:
forcing hangs; F14: 10 320 calls at 57.3/s over 180 s, clean unload). What it has *not*
proven is the observation half live: the 2026-11-11 calibration run counted 0 suspensions,
so the first live `collectioncount` read of `0x5821a58` is the step that decides whether
the client was not collecting or the hook was blind. The offline test proves the
mechanism — IAT walk, trampoline, frame filter, predicate plumbing, restore — and nothing
about:

* whether an AOT collection can start while our frame is on the stack (that is Gate 1,
  and it needs eight live runs, GATE1-GC-ROUTE.md §6);
* whether the frame site moves in a new game build (it is a config value on purpose);
* whether the gen0 counter at `countrva` is the right address for a *different* build; on
  5.8.4 it is derived from that image's own `CollectionCount` body (F14);
* that the real `collectrva` exists or is safe to call — the operator supplies it, and it
  is ignored by `collectioncount`;
* that `variant=callback` at `0x15eaaa0` is still the six-instruction wrapper in 5.8.3.

Failure modes are logged, not survived: a missing next snapshot is a detour that never
returned; a frozen counter with a fresh snapshot is a stalled frame thread; the last
line before process death is the evidence in both cases.

The F9 rehearsal (`hook/work/gc-route/rehearsal/memo.md`) has since run `callinframe`
against a real NativeAOT 10.0.13 image: 63 forced collections at `callinframe_every=20`,
the app's own `CollectionCount(0)` 0 → 63, zero faults, ~30–44 ms pauses, process exit 0.
That validates the mechanism on a runtime-known thread; it does not validate the game's
RVAs, its frame thread state, or a 650-frame (≈11 s at 56 Hz) interval under game load.
