# Gate 1's prerequisite — how a collection gets forced (or at least counted)

**Status: open, and F16 changed what "open" means — the counter is implemented, but the read
F14/F15 validated was the *workstation* cell while the client runs server GC. The server read
(`g_heaps[0] + 0x628`, F16) puts an active Nexus at ~0.5 collections/minute, so 650
collections/run cannot be reached by observation in a session and the acceptance is now a
decision rather than a measurement (F15, F16).** This is the handoff for
that work: what Gate 1 needs, what has already been ruled out by measurement, the three
routes with their methods and kill criteria, and where each route's evidence lives.

Read with: [PLAN-NATIVE-HOOK.md](PLAN-NATIVE-HOOK.md) §4 N1 (Gate 1) and §3.2 (why a
native transition is the only safe place for our frame),
[NATIVE-MAP.md](NATIVE-MAP.md) §N1 (the probe, the frame at 56.1 Hz, the RTR census),
[NATIVE-OPERATOR-RUNS.md](NATIVE-OPERATOR-RUNS.md) §C (the torture run's shape),
[PHASE2-SCOPE.md](../jit/PHASE2-SCOPE.md) §4.3 (the managed-era instrument this replaces).

**On the word "gate".** Everywhere below it means **Gate 1 of the AOT plan** — whether a
foreign frame survives the collector — and has nothing to do with the retired JIT build's
fingerprint gate ([HOOK-BUILD-MATRIX.md](../jit/HOOK-BUILD-MATRIX.md): six methods pinned by
IL hash, `known-build.json`, fail-closed). That gate cannot exist here (no IL), the plan
replaces it with calibration ([PLAN-NATIVE-HOOK.md](PLAN-NATIVE-HOOK.md) §3.3), and the
calibration gate (N6) is **not implemented yet** — `known-build-aot.json` records its three
self-checks as not implemented, and `Test-NativeCalibration.ps1` does not exist.

---

## 1. What Gate 1 is, precisely

**Question:** does a foreign frame placed inside a native transition survive the AOT
collector, while the collector is collecting?

**Acceptance (from PLAN §4 N1, unchanged):**

1. detour live on the chosen frame anchor (the 56.1 Hz frame from
   [NATIVE-MAP.md](NATIVE-MAP.md) §N1), steady state;
2. **eight runs**, each with **650 collections** while the detour is live;
3. two variants after that: one allocating inside the detour, one calling back into the
   game (the expected failure mode — measured, not assumed);
4. pass = no fault in any of the eight, and the frame callback count still matching the
   relay's frame window; fail = a collector fault, a hang, or the game dying.

The word "forced" in the plan was shorthand for "650 collections happen while our frame is
on the stack". Nothing in the criterion requires them to be induced by *our* code — it
requires that they *happen*, and that we can count them. That is what makes route A
(observe) sufficient and route B (force) optional.

---

## 2. What is already ruled out (measured, not guessed)

| claim | status | evidence |
|---|---|---|
| `GC.Collect` is resolvable from the metadata | **no** | `nmap.py aot-type System.GC` → `System.Private.CoreLib`, methods `AllocateUninitializedArray` and its local function only. `Collect` was trimmed. |
| RTR section 301 is a method map | **no** | `rtrsections.py`: 301 = `TypeMap` (type → `MethodTable`), 306 = `InvokeMap`, 309 = `FieldAccessMap`, 313 = `EmbeddedMetadata`, 327 = `BlobIdStackTraceMethodRvaToTokenMapping`. |
| section 327 gives name → address | **no** | it maps code RVA → method token; its bytes are not a plain pair array; and a token for a trimmed method does not exist to search for. |
| the exe imports the GC | **no** | the GC is statically linked into the image; there is no `clrgc.dll`/`coreclr.dll`, and no GC-related export (`export count 39`: `Brotli*` + `DotNetRuntimeDebugHeader`). |
| a managed host exists to call | **no** | 5.8.3 is NativeAOT; no CoreCLR is loaded (§1 of the plan). |

Consequence: forcing a collection means finding the collector's own code inside a stripped,
statically-linked image, or arranging for the real collector to collect often and often
enough. Two assets make the second half tractable: the image's RTR sections give
`TypeMap`/`FieldAccessMap`/`InvokeMap`, and the GC is a *prebuilt static library* (see
route B), so its bytes are not affected by the game's obfuscation.

---

## 3. The three routes

### Verdict (2026-10-25, after the four investigations)

| route | state |
|---|---|
| **A — frequency by config** | **dead.** Ten gen0-budget spellings, 128 KB → 128 MB, all within noise of 5.05 gen0/s; only `DOTNET_gcConcurrent` was honoured (the positive control). The budget is fixed at ≈7.8 MB of allocation per gen0 collection, so the way to get collections is **allocation rate**, not config. See F6. |
| **A — counting** | **alive, two ways.** In-process: the suspension predicate (F1) — no elevation, no env, works inside the game we already inject into. External: EventPipe counters via `dotnet-counters` **do** work on a NativeAOT process (ETW does not; F6), but need `DOTNET_DiagnosticPorts` at process start, which for a Steam-launched game is a machine-level env change. |
| **B — force** | **alive, located, and proved in-frame *on a reference app*.** `RhpCollect` at game RVA `0x15d8760` (what `GC.Collect` lowers to, no `this`), verified by masked signature against a byte-identical runtime. A foreign thread **cannot** call it (F8: `Thread::WaitForGC` deadlock), but the harness's frame-thread detour **can** — F9 forced 63 real collections in a reference AOT app with zero faults. See F5/F8/F9. **The reference result did not transfer to the game (F12/F13).** |
| **C — config vocabulary** | **done, and it paid twice**: it named the knobs route A had to test (F2) and it pinned the runtime build that made route B exact (F3). |

So the torture run has a **forcing** mechanism (B) and an **observation** mechanism (A, in-process
suspension), both of which fit the harness that is already built (F7). F8 then killed the
foreign-thread form of the forcing call and F9 proved the in-frame form on a reference AOT
image; what remained was the same run inside the real game, which then wedged on thread
state rather than on an RVA (F12/F13). Forcing is dead; observation is the path.

### Route A — make the real collector collect often, and count it (preferred)

**Idea:** the AOT GC reads configuration from the environment and collects when its gen0
budget is exhausted. Give the process a small budget, and a menu-state client that
allocates per frame will collect continuously. Our frame is then on the stack when
collections begin, which is the state Gate 1 asks about — with the real collector, at its
real cadence, repeatedly, for as long as we want.

**Two halves, both must work:**

1. **Frequency.** Does NativeAOT honour a small gen0 budget
   (`DOTNET_GCgen0size`, `System.GC.gen0size`, `DOTNET_GCHeapHardLimit`, …)? The exact knob
   name matters: NativeAOT parses its own config table, and route C's string census is how
   we read the *names this build accepts* rather than guessing.
2. **Observation.** How do we know a collection happened? Candidates, cheapest first:
   - **ETW / EventPipe GC events** (`GCStart_V2`, `GCHeapStats_V1`) from the .NET runtime
     provider — if this build emits them, counting needs no code in the process at all;
   - **a hook on a native API the collector uses**: `SuspendThread`/`GetThreadContext`/
     `ResumeThread` for the suspension, or `EventWrite*`/`EtwEventWrite` for the events —
     both are ordinary imports and hooking them is exactly the mechanism the probe already
     proves;
   - **the collector's own entry point**, from route B, called with a counter around it.

**Kill:** the build emits no GC events *and* imports none of the suspension/event APIs
*and* no config knob changes collection frequency. Then route A is dead and route B is the
only way to force.

### Route B — find the collector's code in the image (force)

**Idea:** the runtime (GC included) is a **prebuilt static library** from the ILCompiler
package, identical for a given runtime version. So a local NativeAOT image built with the
same runtime can be *differenced* against the game image:

1. build a tiny `net10.0` NativeAOT exe (installed .NET 10 SDK; the machine has 8.0.202
   only) that calls `GC.Collect()`;
2. the AOT compiler writes its code into `.obj` files **with COFF symbols** — `dumpbin
   /symbols` gives the RVA of every runtime function (`RhCollect` / `GCHeapUtilities::Collect`
   / `gc_heap::garbage_collect`), which the shipped exe has stripped;
3. turn those bytes into **masked signatures** (wildcards over relocatable displacement
   bytes) and search the game image for a unique match, then verify by disassembling the
   match's call shape;
4. the probe then calls that address (with the calling convention the reference build shows)
   on a **worker thread**, and counts.

**Kill:** no unique masked signature after the cheap variants (two or three runtime patch
versions); or the match's call shape contradicts the reference; or calling it faults the
process in a way that is not a collector bug.

**Known risk:** the game's runtime build id is unknown, and a different patch version may
change the bytes. Mitigation: try the SDK versions plausibly shipped with 5.8.3, and prefer
signatures over long runs of code that touch addresses (prologues, constant loads,
suspension loops).

### Route C — read the image's own configuration vocabulary (support)

Not a route on its own; it feeds A and B. The GC's config reader is in the image (it is
how a NativeAOT app reads `DOTNET_*` knobs), and it is *anchored by its own strings* — the
knob names themselves. `census.py` for `gen0size`, `GCgen0`, `HeapHardLimit`,
`System.GC.`, `ServerGC`, `Concurrent` locates that table; cross-referencing the table gives
the config-reader function, and from it the GC's init path and its collect entry points.

**What it settles cheaply:** the exact knob names this build honours (route A), and a
static anchor into the GC (route B).

---

## 4. Workstreams and where their evidence lives

| # | workstream | output |
|---|---|---|
| A | config + observation, offline (tiny NativeAOT app, ETW session, count collections) | `hook/work/gc-route/config-observation/` |
| B | reference build + symbol diff + masked-signature search in the game image | `hook/work/gc-route/reference-build/` |
| C | the game image's GC vocabulary: config knobs, suspension/event imports, GC-ish constants | `hook/work/gc-route/image-recon/` |

Each writes a `memo.md` with what was measured, the commands, and the verdict, and keeps
raw evidence beside it. The results are folded into §5 below; the tooling that survives
goes into `hook/tools/native/` (with a self-test, like every other instrument here).

---

## 5. Findings (filled in as the routes report)

### F1 — the image has no ETW, but it does have the GC's thread-suspension imports (measured 2026-10-25)

`nmap.py imports` on the image, per DLL:

| symbol | DLL | IAT slot | what it means |
|---|---|---|---|
| `SuspendThread` | KERNEL32 | `0x16e27b0` | **the collector suspends the world through this** |
| `ResumeThread` | KERNEL32 | `0x16e2660` | and resumes it through this |
| `GetThreadContext` | KERNEL32 | `0x16e27c0` | the stack walker reads a suspended thread's context |
| `VirtualAlloc`/`VirtualFree` | KERNEL32 | `0x16e2700`/`0x16e2708` | heap segment growth, not per collection |
| `EventWrite`, `EventWriteTransfer`, `EventRegister` | — | **absent from ADVAPI32** | no classic ETW emission from the runtime |
| `EtwEventWrite` | — | **absent from ntdll** | same, the other way in |

Two conclusions, and they are the reason route A survives without elevation:

1. **Classic ETW is not compiled into this image.** A `logman`/`xperf`-based counter would
   see nothing from this process, so the "no code in the process" variant of route A is
   dead as far as ETW is concerned. (EventPipe remains possible — NativeAOT can be built
   with it and it needs `DOTNET_DiagnosticPorts` in the process environment at start — but
   it is now a maybe, not the cheap default.)
2. **The suspension path is imported and therefore hookable.** `SuspendThread` is imported
   by the *game image*, and the only code in that image that suspends threads is the GC
   runtime (a game does not call it; there is no profiler, no debugger injected). So an
   IAT hook on that slot intercepts **the collector's own suspensions**, and
   `GetThreadContext` is a second, even more GC-specific signal. This is the in-process
   predicate the harness's `suspend` mode is for.

The measurement that matters — "a collection started while our frame was on the stack" —
works with this predicate in a way that is worth stating precisely, because it is what
makes it valid: the GC suspends *all other* threads, **including the one inside our detour
body**. Our body cannot observe the collection while it is frozen; it observes it on return,
by comparing the suspension counter it read on entry with the one it reads on exit. A call
whose two reads differ is a call that spanned at least one collection — which is exactly
`callsWithCollectionInFlight` in §6.1.

Residual risk, to be measured rather than argued: (a) whether every collection goes through
`SuspendThread` (background/concurrent gen0 work may not suspend at all — which is fine,
those are not the collections Gate 1 is about), (b) whether the runtime uses
`SuspendThread`-equivalents elsewhere (none expected: no debugger, no profiler), and (c)
whether counting suspensions per collection is 1:1 or N:1 (measure with the reference app:
one known `GC.Collect` should produce a countable, repeatable number of suspensions).

*(route A's config half, route B's symbol work and route C's config vocabulary: pending —
subagent memos land in `hook/work/gc-route/`)*

### F2 — the GC's configuration vocabulary is one dense table, and it has two readers (measured 2026-10-25)

`hook/work/gc-route/image-recon/memo.md`. The image carries the AOT runtime's config keys as
8-byte-aligned NUL strings in `.rdata`, contiguous `0x51a9aee..0x51aa4a0`, right after the
`gc_heap`/DAC field-name table at `0x51a958c`, plus a legacy-knob block `0x51aa368..0x51aa490`.
Both naming schemes are present and paired:

| key | RVA | legacy alias | RVA |
|---|---|---|---|
| `System.GC.HeapHardLimit` | `0x51a9eb8` | `GCgen0size` | `0x51aa430` |
| `Gen0Size` | `0x51a9d88` | `GCSegmentSize` | `0x51aa440` |
| `System.GC.RegionSize` | `0x51a9f30` | `GCConserveMemory` | `0x51aa490` |
| `System.GC.HeapCount` | `0x51a9d38` | `gcConcurrent` | `0x51aa368` |
| `System.GC.ConserveMemory` | `0x51aa1e8` | `GCLatencyMode` | `0x51aa450` |
| `System.GC.HeapHardLimitPercent` | `0x51a9ed0` | `GCLOHThreshold` | `0x51aa400` |

Trap for the next reader: `gen0size` occurs **only** inside `GCgen0size` (`gen0Size` has zero
hits), and the `System.GC.Server` hit at `0x4858322` is a **feature switch**, not a knob.

Every key resolves through exactly **two** functions (both `nmap at <key> --kind mem`):

- **`0x15ec510..0x15ed177`** — the environment reader. Calls `ReadBool` `0x15e5090` and
  `ReadInt` `0x15e5160`, stores into the bool array at `.data` `0x578ad48`; it is the one that
  reads `GCgen0size`, `GCSegmentSize`, `GCConserveMemory`. Its caller `0x15e3220` then reads
  `PROCESSOR_COUNT` `0x51a9118` and calls `GetProcessAffinityMask` (IAT `0x16e2800`) to compute
  heap count; caller of that is `0x15de250`.
- **`0x15eb380..0x15ec08d`** — the getter block: per-knob `movzx` of the compiled default from
  `.data`, then a lookup through IAT `0x16e2da8`, with names `Gen0Size`, `SegmentSize`,
  `System.GC.RegionSize`, `System.GC.HeapCount`.

Neither calls into the collector — they are **stable, startup-only anchors**, which is exactly
what route A needs to *name* the knob honestly instead of guessing at `DOTNET_*` spellings.

### F3 — the game's runtime build is pinned, so route B can be matched exactly (measured 2026-10-25)

Version strings in the image (`0x16ea9f1`, `0x16eaa01`, `0x16eb134`):

```
10.0.1326.50504
10.0.13-servicing.26504.104+4099f83977f4d29604a9aeb971fb0a7bc1d5f699
```

So: **.NET 10.0.13 servicing, ILCompiler commit `4099f839`**, RTR v16.0. (`10.0.15.504` at
`0x191e5d0` is the CoreLib.Generators package, not the runtime; no `ILCompiler`/`NativeAOT`
strings survive.)

This matters because the runtime — GC included — is a **prebuilt static library**
(`Runtime.WorkstationGC.lib` in the `runtime.win-x64.microsoft.dotnet.ilcompiler` package). The
package for **10.0.13** can be fetched directly and its COFF symbols read, so route B does not
need to *build* anything with a matching SDK: the reference for this image is a NuGet download.

Verified locally on the 8.0.3 package, `dumpbin /symbols Runtime.WorkstationGC.lib`:

```
?GarbageCollect@GCHeap@WKS@@UEAAJH_NH@Z     WKS::GCHeap::GarbageCollect(int,bool,int)     SECT77
?garbage_collect@gc_heap@WKS@@CAXH@Z       WKS::gc_heap::garbage_collect(int)            SECT2DD
$pdata$?garbage_collect@gc_heap@WKS@@CAXH@Z
```

Names, per-function COMDAT sections, `$pdata$`/`$unwind$` symbols: everything a masked
signature search needs. (Also visible: `__imp_SuspendThread` is **undefined** in the GC library
and resolved by the runtime — the same import F1 found in the image, which is why the suspension
predicate works.)

### F4 — the TypeMap is not worth parsing (measured 2026-10-25)

Section 301 is 124 835 B (`%8 == 3`): a monotone `uint16` big-endian bucket-offset table
(`10498, 2086, 2134, …`) then a repeating ULEB-style `0x8e 0x04` delta stream — a hashtable
plus compressed ints, not a linear `{typeHandle, MethodTable}` array. `System.GC` did survive
(2 methods, 0 fields), so a parse would yield its `MethodTable`; nothing in Gate 1 needs that.
**Dropped** — recorded so nobody re-opens it.

### F5 — the collect entry point is located (measured 2026-10-25)

`hook/work/gc-route/reference-build/memo.md`. The reference build (local SDK 10.0.402, which
pulls ILCompiler **10.0.13** — the same version the image embeds) let the runtime's own COFF
symbols be masked-searched in the game image. Every match below is **unique in 94 MB**, in
`.text`, and inside a `.pdata` function:

| symbol | game RVA | note |
|---|---|---|
| **`RhpCollect`** | **`0x15d8760`** | what `GC.Collect` lowers to (intrinsic — there is no managed body); **no `this`**, 133-byte pattern, 24 wildcards |
| `WKS::GCHeap::GarbageCollect` | `0x15f3480` | vtable slot `+0xE0`; `this` in rcx, edx=gen, r8b=blocking, r9d=mode |
| `WKS::gc_heap::garbage_collect` | `0x1607170` | 2031 B, 676 wildcards; `__cdecl`, int in ecx |
| `RhpGcAlloc` | `0x15d8810` | the allocator (not needed) |
| `WKS::GCHeap::CollectionCount` | `0x15f2a30` | a *counter* — useful as an oracle |
| `g_pGCHeap` | `0x578a050` (`.data`) | zero-init in the file, so read at runtime after GC init |

Two independent consistency checks: the reference→game offsets form two exact constants (GC
group `+0x1593ac0`, Rhp helpers `+0x1591560`), and the callee sets shift by one constant each.
`GC.Collect`'s wrappers call `RhpCollect` by direct `E8 rel32`, so the call shape is known.

**The residual risk is thread state, not the address.** A foreign thread calling into the GC
may need the runtime's thread transition; the memo recommends either calling from a runtime
thread or replicating the wrapper's bracketing calls. That is the next experiment (F8), and it
is testable **offline** against a reference AOT app whose `GC.Collect` count is observable.

### F6 — the gen0 budget is not a knob; the count is a rate (measured 2026-10-25)

`hook/work/gc-route/config-observation/memo.md`. A steadily-allocating NativeAOT app
(40 MB/s, .NET 8 reference), ten configurations, three runs each: **5.04–5.11 gen0/s
regardless** of `DOTNET_GCgen0size` (128 KB → 128 MB), `DOTNET_Gen0Size`, `COMPlus_GCgen0size`,
`System.GC.gen0size`, `DOTNET_GCSegmentSize`, `DOTNET_GCConserveMemory`, `DOTNET_GCHeapHardLimit`
or `DOTNET_gcServer`. Only `DOTNET_gcConcurrent=0` took effect (latency mode flipped), which is
the positive control that proves env vars *do* reach the GC — so the gen0 knobs are ignored,
not misdelivered. EventPipe `Gen 0 Size` samples were byte-identical with and without a 128 KB
budget.

What that gives, and it is enough: **the budget is a fixed ≈7.8 MB of allocation**, so
`gen0/s ≈ alloc_MBps / 7.8` — 5.1/s at 40 MB/s, 25.7/s at 200 MB/s, ~340/s unallocated. Rate
stable to ±0.05/s. Drive collections with **allocation**, not config. (Numbers are .NET 8;
scale, not shape, may shift on 10.0.13 — the live run measures it.)

Counting: **ETW is dead** (unprivileged capture yields an 8 KB header-only ETL even for a
managed control, and the image imports no ETW write path at all). **EventPipe works**:
`dotnet-counters` against the NativeAOT exe reported `Gen 0 GC Count` 5/s, `% Time in GC`,
`Gen 0 Size` — a *rate* to integrate, needing the diagnostics port at process start.
Per-event `GCStart` from EventPipe is unproven (AOT nettrace 28 KB vs 402 KB managed).

### F7 — the torture harness exists and is self-tested (2026-10-25)

`hook/tools/native/Gate1Probe/` (new, nothing tracked touched): `DrelayGate1.dll` +
`Gate1Host.exe` + `build.ps1` + `Test-Gate1.ps1` + `README.md`. N1Probe's proven mechanism (IAT
walk, one 8-byte store, RVA logging, restore on unload, ini configuration), with:

- `frameriva` filter (default `0x90476e`, alternative `0x8ac07e`) so the body runs at ~56/s,
  not on the 400 k/s spin site; `framemode=function` for the synthetic host;
- predicate snapshot on entry and exit → **`callsWithCollectionInFlight`**, which is Gate 1's
  actual question;
- predicates `suspend` (default, with `ResumeThread`/`GetThreadContext` counted alongside),
  `call` (worker thread calls `collectrva`, the route-B forcing path), `none`;
- per window: `calls`, `in-flight`, `collections`, suspensions/resumes/context reads, top-8
  sites (frame band first), `unrecorded`, and **`gap max`** in ticks and ms;
- variants `alloc` and `callback` (default `0x15eaaa0`, the documented pure wrapper), off by
  default.

**Self-test: 42 checks, 0 failed** — frame filter 62–65/s with the 1.26M/s hot site ignored;
`none` gives 0 collections; `call` gives non-zero in-flight; `suspend` exercises real
`SuspendThread → GetThreadContext → ResumeThread` on a helper thread; both variants exit 0;
every run ends `every slot restored`. It has **never run inside the game** — that is the next
step, and the README says so.

### F8 — a foreign thread **cannot** enter `RhpCollect` (measured 2026-10-25) — the forcing call must run in-frame

`hook/work/gc-route/rhpcall/memo.md`. Tested offline against a reference AOT app
(`rhptarget.exe`, net10.0 + ILCompiler 10.0.13, no `GC.Collect` in it, so its
`CollectionCount(0)` is an oracle). `RhpCollect` in that image: RVA `0x47510`, unique
133-byte match. An injected DLL called it from a worker thread, bare and with the
`RhpPInvoke`/`RhpPInvokeReturn` bracketing that `GC.Collect`'s own wrapper uses:

| run | calls attempted | calls returned | collections | process |
|---|---|---|---|---|
| control, 10 s | — | — | 0 | fine |
| bare call | 1 | **0** | 0 | **wedged**, no AV |
| wrap=`RhpPInvoke`/`RhpPInvokeReturn` | 1 | **0** | 0 | **wedged**, no AV |

The cdb stack is the whole answer:

```
rhpcaller!callerThread
  RhpCollect+0x69
    WKS::GCHeap::GarbageCollect+0x24e
      GarbageCollectGeneration+0x2b5
        WKS::gc_heap::disable_preemptive        <- inline
          Thread::WaitForGC+0x49
            WaitForSingleObjectEx               <- never returns
```

with the managed main thread simultaneously blocked in `Thread::WaitForGC`. The runtime has
no `Thread`/GC state for a foreign thread, so the preemptive→cooperative handshake can never
complete. The two transition helpers do not help: they bracket a *P/Invoke*, they do not
register a thread.

**Consequence, and it is a design change:**

- the harness's `call` predicate on its **worker thread is dead** — a live run using it would
  look like a frozen game, not a crash, which is the worst possible failure signature;
- the forcing call must be made **on a runtime-known managed thread**, and the harness already
  runs its body on exactly that thread: the game's own frame thread, inside the QPC P/Invoke.
  So the forcing mode becomes **in-frame**: the detour body calls `collectrva` every N calls
  (`callinframe` mode). That is also a *stronger* Gate 1 test than the original design — the
  collection is triggered while our frame is on the stack, by our frame, on a thread the
  collector knows;
- if the in-frame call is also unsafe, the fallback is **observation only**: the `suspend`
  predicate counts the collections the game's own allocations provoke (F6: ≈7.8 MB per gen0,
  so a menu-state client at 5 gen0/s reaches 650 in ~2 minutes), with no forcing at all.

### F9 — the offline rehearsal (next)

Before any live run, the whole design is rehearsable without the game: build a reference AOT
app that calls `QueryPerformanceCounter` once per frame at ~60 Hz (so it has a real frame
site), inject `DrelayGate1.dll` pointed at that image's QPC return address, and run
`predicate=callinframe` with `collectrva` = that image's `RhpCollect`. Success = the app's own
`CollectionCount(0)` rises by one per configured frame batch, `callsWithCollectionInFlight`
is non-zero, the frame count still matches wall clock, and the process survives. Status:
**measured working (2026-10-25)** — `hook/work/gc-route/rehearsal/memo.md`: on
`aothost.exe` (NativeAOT 10.0.13) with `frameriva=0x3a062`, `collectrva=0x56460`,
`callinframe_every=20`, the app's own `CollectionCount(0)` rose **0 → 63** exactly once
per 20 frames, the harness logged **1261 calls, 63 attempted, 0 faults**, ~30–44 ms
pauses, and the process exited 0 after printing frames throughout; the 30 s control run
was 0 collections. It made the live run look like a formality about the game's RVAs and
thread state; F12/F13 then wedged on exactly the thread state this sentence discounts.

### F10 — the live run is one command, and the plan's 650 was a count, not an interval (measured 2026-11-10)

Picking the live run back up turned up two tooling facts and one arithmetic one.

**1. The N1 operator script could not inject from PowerShell 7.** Two run directories that
morning (`hook/obj/native/n1-20261110-200139`, `-200400`) hold the injector's one-line
refusal:

```
DLL not found: G:\coding\javamapp\drelay\"G:\coding\javamapp\drelay\hook\obj\native\n1-20261110-200400\DrelayNativeProbe.dll"
```

`Run-N1Probe.ps1` pre-quoted the DLL path inside its argument array. Windows PowerShell
5.1 strips those quotes when it builds a native command line; PowerShell 7.3+ passes the
quote characters through literally, so the path arrived with quotes still attached. The
script's own test invoked it with `powershell`, so it could never see the difference.
Fixed at the call site — a bare path, not a tolerant injector, so the failure stays visible
if it returns — and `Test-RunN1Probe.ps1` now launches the script with `pwsh` when it is
installed and asserts the transcript carries no quote character. **20 checks, 0 failed**
under pwsh 7.6.9.

**2. Gate 1 now has its operator script.** The §6.0 recipe used to be four hand-written
files and an injector call per run, eight times. `hook/tools/native/Run-Gate1Probe.ps1`
does the whole run (ini, Steam launch, launcher settle, elevated injection, recording,
parsing to `summary.txt`, close), and `-Runs 8` repeats it into `run1..run8/` plus one
`torture.txt`. Its test, `Test-RunGate1Probe.ps1` (**43 checks, 0 failed**), drives every
step against a new `Gate1Host.exe --inject-me` mode: the synthetic host runs the same
60 Hz frame loop and loads nothing, so the harness can only arrive through the injector.
Measured offline through the runner, 10 s at `-Every 5`: **645 frame calls, 129 forced
collections, 129 calls with a collection in flight, 0 faults, 0 skipped, ~25 ms max gap,
every slot restored**, and a two-run series that aggregated correctly.

**3. The recipe's interval was wrong.** `callinframe_every = 650` (the old §6.0) cannot
reach 650 collections in a two-minute run: at 56.1 frames/s it needs `650 × 650 / 56.1`
≈ **3.3 hours** per run. The 650 in PLAN §4 N1 is the number of collections the run must
contain, not the interval between them. The runner defaults to `-Every 6`, which accounts
for the pause each collection adds (see §6.0) and reaches ~838 in 120 s; it reports
`target 650: met` / `BELOW` for every run.

What is still missing is not design, code, or offline evidence. It is one elevated launch
of the game to press the button — and, as F11 then found, one frame-site re-measurement
first, because the client updated in between.

### F11 — the client updated to 5.8.4: the GC entry moved, the frame site must be re-measured (measured 2026-11-10)

The installed image is no longer the one every address on this page was measured on.
`Test-NativeTools.ps1` flagged it first (`NOT the pinned one`, four failures on the pinned
RVAs) — a calibration pin, not a gate: the tool *names* a new build, it does not fail
closed — and the image itself agrees:

| | 5.8.3 (measured 2026-10-25) | 5.8.4 (installed 2026-11-08) |
|---|---|---|
| file size | 94 584 320 | 95 216 640 |
| sha256 | `ddc65ad6…` | `999ef793…` |
| runtime | 10.0.13 servicing (ILCompiler `4099f839`) | **10.0.14 servicing** (`0427b9ab…`) |
| game version string | — | `5.8.4` |
| `.text` size | 23 986 808 | 24 312 968 |
| metadata | 7 388 types | 7 438 types |

It is a feature update, not a rebuild: it adds imports (`CRYPT32`, `IPHLPAPI`, `OLEAUT32`,
`Secur32`, the UCRT `api-ms-win-crt-*` set) that 5.8.3 did not have.

**What re-derives statically, and it re-derived cleanly.** The 10.0.13 COFF fingerprints
(F5) still match the 5.8.4 image, uniquely, inside `.text` — the servicing update did not
touch these functions, so only their addresses moved:

| symbol | 5.8.3 | 5.8.4 |
|---|---|---|
| `RhpCollect` | `0x15d8760` | **`0x1627e00`** |
| `RhpGcAlloc` | `0x15d8810` | `0x1627eb0` |
| `WKS::GCHeap::GarbageCollect` | `0x15f3480` | `0x1642b20` |
| `WKS::gc_heap::garbage_collect` | `0x1607170` | `0x1656810` |
| `WKS::GCHeap::CollectionCount` | `0x15f2a30` | `0x16420d0` |
| the QPC P/Invoke wrapper | `0x15eaaa0` | **`0x163a140`** |

`RhpCollect`'s matched 5.8.4 prologue is the same shape (`mov ebp,ecx` / `mov esi,edx` /
`mov ebx,r8d`), and its two callers are the `GC.Collect` wrappers at `0xd7cf20` and
`0xd7dbd0`, so the in-frame call convention `(0, 2, 1)` still holds. The wrapper at
`0x163a140` is the same six instructions (F-worked-example shape), so `variant=callback`
has a target again.

**What cannot be re-derived offline: the frame site.** `0x90476e` was a *return address
measured live* at 56.1 Hz, not a static property, and the update moved the game's code.
The two-minute fix is the N1 probe, which is build-independent (it walks the import table
and reports RVAs):

```
.\hook\tools\native\Run-N1Probe.ps1 -Seconds 120
```

Its `report.txt` names the `FRAME` sites; that RVA becomes `-FrameRva`. Until it is given,
`Run-Gate1Probe.ps1` refuses to run (its default is `0x0`), so a *defaulted* run cannot hook
a stale address — but an explicit `-FrameRva` is not checked against the build, so a
deliberate value still has to be right.

**The 5.8.4 frame run has since been flown** (`hook/obj/native/n1-20261110-220956`, 120 s,
menu, proxy up, injection PASS): **55.5 Hz** across 19 frame-rate sites. The direct
successor of the old anchor is **`0x947b0e`**:

- the same shape at the site — `call 0x1706d07` (the QPC thunk) then `mov rax,[rsp+38h]`,
  which is exactly what `0x90476e` sat on in 5.8.3;
- the same 1045-byte function (new `0x947aa0`, old `0x904700`);
- the same single-caller pattern (new `0x94d7c0` calling at `0x94d803`, old `0x90a420` at
  `0x90a463`).

So the Gate 1 anchor for this build is `0x947b0e`, and the wire still works: `WSASend`
carried 8 payload dumps through the relay during the same run.

Also stale, but not needed for Gate 1: every pinned RVA in NATIVE-MAP §N0–N1 describes
5.8.3. (`known-build-aot.json` has since been re-pinned to 5.9.0, and on a mismatch the
tools report `not the pinned one` instead of a false pass — a calibration pin, not the
retired Phase 0 gate.)

### F12 — the first live forcing runs wedged the game on frame 6 (measured 2026-11-10)

Two live runs with `-FrameRva 0x947b0e`, `predicate=callinframe`, `every=6`
(`hook/obj/native/gate1-20261110-223838` and `-223914`). Both are **hangs**, not crashes:
Windows logged `Application Hang`, Event ID 1002, for each process.

The logs carry the same fingerprint:

```
== t=5.0s ==
calls=5 callsWithCollectionInFlight=0 collections=1
inframe calls=6 every=6 attempted=1 faults=0 skipped=0
qpc hits=636917 rate=127378.9/s
    site 0x16a80c3  hits=538987
...
== t=10.0s ==
calls=0 callsWithCollectionInFlight=0 collections=0
inframe calls=6 every=6 attempted=1 faults=0 skipped=0
    site 0x163a14f  hits=0        <- no frame site hits at all
```

`inframe calls=6` against `calls=5` is the whole story: the sixth matching frame entered
`CallCollectInFrame`, the writer thread kept taking snapshots, and the frame thread never
left. `attempted=1`, `faults=0` (the SEH did not fire), `resumes=1` — one suspension was
made and resumed inside the stuck collection. The tick then produced **zero** frames for
the rest of the run while the QPC spin helper (`0x16a80c3`) kept running at ~147 k/s: the
process was alive and its frame thread was parked inside the collector.

`Thread::WaitForGC` is the obvious candidate — that is where F8 wedged — but the open
question is what the wait waits for.

**Timing is the first thing to rule out, and the frame count already points at it.** Five
calls in the first five seconds is not a 55 Hz tick (that would be ~275). So the harness was
injected about two seconds after the process started, the first five matching frames were
the first five ticks of the game's life, and the collection on frame 6 landed inside
startup, before the client's loop had settled. A collection there can be waiting on a
thread the runtime is still initialising.

That is testable without touching the collector. The harness now has
**`callinframe_start`**: skip N matching frames before the first forced collection
(self-test: 63 calls instead of 103 at `start=200`, `every=5`). It also turns a wedge into
evidence: when a forced collect has been on the stack for more than two seconds, the writer
thread suspends the frame thread, walks its stack through the image's `.pdata`, and logs
the return addresses as game RVAs — the self-test proves it with a 2.5 s fake collect
(11 stack frames). The next live steps are

1. **observation only** — `-Predicate suspend -Seconds 60`, no collection forced. If the
   frame count is ~55/s for the whole window and the game survives, the anchor and the
   detour are right and only the forcing call is in question;
2. **delayed forcing** — `-StartAfter 1650` (~30 s of frames) and `-Seconds 180`, which
   reaches ~1000 collections if the call returns.

If (2) also wedges, its `summary.txt` now carries the parked stack, and the RVAs name the
frame that never returned — `Thread::WaitForGC` would confirm F8's diagnosis, anything
else reopens the question.

### F13 — the `callinframe_start` delay did not save the forcing call: route B is dead on 5.8.4 (measured 2026-11-10)

Two more live runs, both with `-StartAfter 1650` (first forced collection after ~30 s of
frames, i.e. well past startup). One was driven past the menu, one stayed in it. Both
wedged at the same place:

| run | state | calls | attempted | result |
|---|---|---|---|---|
| `gate1-20261110-225308` | past the menu | 1655 | 1 | `Application Hang`, stack below |
| `gate1-20261110-225629` | menu | 1655 | 1 | `Application Hang`, identical stack |

The frames before the stall also answer the anchor question: 1655 matching calls in the
first ~30 s is ~55/s, so the detour was live and the frame site is right.

The parked stack (game RVAs, `gate1.log`), identical in both runs:

```
#0  0x1122ed574   outside the image (KERNELBASE)
#1  0x10fb2b6ae   outside the image
#2  0x16a55be     game .text
#3  0x166f048     game .text
#4  0x166ed82     game .text
#5  0x1627e69     RhpCollect + 0x69    <-- the same address F8's wedged stack carried
#6, #7            DrelayGate1.dll (our detour / CallCollectInFrame)
#8  0x947b0e      the frame site (return address after QPC)
#9  0x94d808      its caller, #10 0x9479be, #11 0x8ea011 (the tick)
```

`RhpCollect+0x69` is the free-standing fact, and it is exactly the frame F8 found in the
foreign-thread deadlock: the collect never returns, SEH never fires (`faults=0`), and the
frame thread is parked in a wait one call below `RhpCollect`. Frames #2–#4 could not be
named: they do not match any function in the 10.0.13 reference library's GC objects *or*
its `thread.cpp`/`threadstore.cpp` objects, so they are runtime code we do not have a
symbol for yet. Their position (between `RhpCollect` and the wait) is what matters.

**Conclusion.** Calling `RhpCollect` directly from the QPC detour is not viable in this
image at any time: 5 s, 30 s, menu, and in-world all produce the same hang. F9's success
in the reference app does not transfer — that app was single-threaded and had never
collected, while the game's runtime is in the middle of its own GC activity. This kills
route B in its current form; the plan's fallback, **route A (observation)**, is now the
path, and it answers Gate 1's acceptance clause as written (650 collections *while the
detour is live*, no fault, frame count matching) — with the caveat F16 adds: at the measured
~0.5 collections/minute, 650 is a 16–30 h run, so the clause is answerable in principle and
not reachable in practice as written.

**What is not yet validated for route A: the counter.** The `suspend` predicate has never
been measured against the game's own collections. The `suspensions=` line in a
`callinframe` run is not evidence — in that mode the column prints the *forcing* counter
(`collections`), not the suspend hook's count. So the next run must be
`-Predicate suspend` in a state that definitely allocates, and its `suspensions` /
`resumes` / `getcontext` columns will show whether the collector's own suspensions are
visible and how many there are per collection.

If they are not visible, the alternative counter is the collector's own
`WKS::GCHeap::CollectionCount` (`0x16420d0`, a read-only oracle) — but a call into the GC
from the detour is what just deadlocked, so reading the counter from heap memory rather
than calling it would be the honest next step.

### F14 — the calibration run sees the frame, not the collector; the counter becomes the collector's own count (measured 2026-11-11)

The observation-only run F13 asked for was flown: `hook/obj/native/gate1-20261111-232737`,
`predicate=suspend`, `frame=0x947b0e`, 180 s, window 5 s, 5.8.4, injection PASS. Its
`calibration.md` is the full note; the numbers that matter:

| measurement | value |
|---|---|
| matching frame calls | **10 320** / 180 s = **57.33 /s** (35 of 37 windows at 57.2–59.0/s) |
| `collections` (= suspensions) | **0** in every window |
| `resumes` / `getcontext` | **13** / **0** — resumes arrive in groups of 3 at t≈30/35/55/60 s |
| `callsWithCollectionInFlight` | 0 |
| `gap max` | 687.9 ms (startup window), else 17–41 ms; `restored: every slot` |

So the **frame witness is good** — the anchor and the detour are right for the whole
window — but the collection channel returned zero, and this run cannot tell "the client
made no gen0 collection" from "the suspension hook is blind". It does not record the game
state, and `suspend` has no independent ground truth in the same run. The 13 successful
resumes without a counted suspension show the hooks are installed and firing, but the
resumes look like game/platform thread lifecycle (groups of three), not the collector. The
suspension-per-collection ratio therefore remains uncalibrated; this was a calibration run,
not one of the eight.

The counter that removes the ambiguity is the collector's own `collection_count`, and it
does not need a call. `GCHeap::CollectionCount` is a load from `dynamic_data_table`:

```
0x16420d0  test r8d,r8d / je …            ; estimated vs actual
0x16420e4  lea rcx,[140000000h]           ; actual path
0x16420fb  movsxd rax,edx
0x1642105  imul rax,0A8h
0x164210c  mov eax,[rax+rcx+5821A58h]     ; dynamic_data_table[gen].collection_count
```

`0x5821A58` is `dynamic_data_table + 0x58`, established three ways:
the 10.0.13 reference object relocates that load to
`?dynamic_data_table@gc_heap@WKS@@…` with addend **0x58**
(`hook/work/gc-route/reference-build/counter-rva-evidence.txt`); `update_collection_counts`
in the same object increments `[dynamic_data_table + gen*0xA8 + 0x58]`; and `gcpriv.h`
places `collection_count` at +0x58. The field sits in zero-initialised `.data`, so it
starts at 0 and moves only when a collection happens. It is a 32-bit read of mapped
memory — no call, no runtime thread state, nothing F13's deadlock applies to.

The harness now implements it as `predicate=collectioncount` + `countrva`:

- the per-window `collections` is the **delta** of that counter at the window boundary
  (monotonic, independent of frame count), and the absolute reading is printed too
  (`collectioncount value=<n> rva=0x…`), so an unreadable/wrong address is visible;
- `callsWithCollectionInFlight` uses the same value as its epoch, so the rest of the
  report is unchanged;
- `countrva=0` or an unreadable RVA logs `predicate=collectioncount unavailable: …` and
  falls back to `none` — never a quiet zero;
- `collectrva` is ignored in this mode, so the F13 forcing path is unreachable.

Offline, `Test-Gate1.ps1` (0 failed) has a host thread bump an exported 32-bit counter
20×/s while the 60 Hz frame loop runs: the harness recovers the exact delta (130 = 130)
with `attempted=0`, and catches one frame in flight. `Test-RunGate1Probe.ps1` (0 failed)
drives the same path through the operator script; `Run-Gate1Probe.ps1` now defaults to
`collectioncount` with `countrva=0x5821A58` (5.8.4). What is not yet done is the live read
of that RVA.

**Next run, in a world** (the client must allocate), then the discriminators:

```
.\hook\tools\native\Run-Gate1Probe.ps1 -FrameRva 0x947b0e -Predicate collectioncount -Seconds 180
```

| `collections` outcome | meaning | next |
|---|---|---|
| 0 | the client really did not collect | the suspend hook was right; more active state / longer run, not a new counter |
| > 0 while `suspend` still reads 0 | the counter works, the suspension hook is blind | use `collectioncount` for the series |
| > 0 and suspensions > 0 together | both channels work | the suspensions-per-collection ratio is measurable; record it |

Only after one of those is the eight-run series meaningful:

```
.\hook\tools\native\Run-Gate1Probe.ps1 -FrameRva 0x947b0e -Predicate collectioncount -Runs 8 -Seconds 180
```

### F15 — the counter is exact; the 5.8.4 client read as zero for 180 s (measured 2026-11-12; the zero is explained by F16)

The `collectioncount` run landed at `hook/obj/native/gate1-20261112-000810` (5.8.4,
`countrva=0x5821a58`, 180 s, 37 snapshots, injection PASS). It reproduced the frame
witness — **10 326 calls / 180 s = 57.4 /s**, steady at 58–59/s after t=15 s, clean
unload — and the collector's own count read **0 in every window**, from injection to the
end. `suspensions`/`resumes`/`getcontext` were 0/**7**/0: the same resume-only pattern as
the 23:27 run. Gaps of 1537 ms (t=10) and 512 ms (t=40) are load/hitch-shaped, not
collection-shaped (a gen0 pause is ~30 ms, and a collection would have moved the counter).

**The read was validated for *a* collector — and it was the wrong one for this client.** A
separate `net10.0` NativeAOT app
allocates ≈15 MB/s on purpose and prints `GC.CollectionCount(0)`; the probe, injected with
`predicate=collectioncount` and `countrva` re-derived from that image's getter, read
**33 when the app's own API said 33**, with the window deltas summing to the same total
(`hook/work/gc-route/countcheck/memo.md`). So this is not a wrong-but-readable address,
and the previous run's zero is not a blind suspension hook: both channels agree that the
client made **no gen0 collection**.

**Consequence for the acceptance arithmetic.** At F6's ≈7.8 MB per gen0 collection, zero
collections in 180 s means the client allocated **less than one gen0 budget in three
minutes** (< ~43 KB/s). The 650 collections/run need ≈3.6/s ≈ 28 MB/s of allocation. A
menu/idle client is plausibly that quiet; a busy world may not be. The run does not
record the play state, so the next step is one run **in a world**, and the counter itself
now measures the rate:

- `collectioncount value` moves at k/s → a 650-collection run needs `⌈650/k⌉` s
  (e.g. 1/s → 11 min; 3.6/s → 3 min); run the eight at that length;
- still 0 in a world → the client really is below one budget per run, and 650/run is
  **unreachable by observation** — a plan decision (longer runs, a different count
  target, or a new safe forcing route; route B as written stays dead, F13), not another
  instrument.

The full note, including what the 1.5 s freeze does and does not mean, is
`hook/obj/native/gate1-20261112-000810/analysis.md`.

> **Corrected 2026-12-08 by F16 below:** the zero was the *workstation* collector's cell.
> The client runs server GC, and the server counter moves.

### F16 — the client runs SERVER GC, so F14/F15 were reading the inactive flavour's counter (measured 2026-12-08, 5.9.0)

**This corrects F15's second half.** The derivation in F14 was right about *a* counter and
wrong about *which collector* keeps it.  The 5.9.0 client is built with **server GC**, so
every cell F14/F15 read belongs to the workstation heap, which this process never uses.

**The evidence, three independent ways.**

1. **The image says so.** The embedded runtime config in `.rdata` carries the property table
   verbatim: `System.GC.Server` with value `true`, and `gcServer` = `1` (strings at
   `0x4ca1848`/`0x4ca18be`; the values `true`/`1` sit a few bytes later).  So the flavour is
   a build fact, not a runtime guess.
2. **The server GC code is in the image.**  A fingerprints-from-COFF match of
   `Runtime.ServerGC.lib` (10.0.13) — extracted with `lib /extract` and turned into patterns
   by `coffsyms.py` — finds each server function **uniquely** in 5.9.0 `.text`:

   | symbol | 5.9.0 RVA |
   |---|---|
   | `SVR::GCHeap::CollectionCount` | `0x187e9a0` |
   | `SVR::gc_heap::update_collection_counts` | `0x18b41d0` |
   | `SVR::GCHeap::GarbageCollect` | `0x187f060` |

   The workstation functions (`WKS::GCHeap::CollectionCount` = `0x1852670` and
   `WKS::gc_heap::update_collection_counts` = `0x187b410`) are also present — the native
   AOT image links both flavours and picks at startup — which is exactly why the F14 match
   looked convincing and was still the wrong heap.
3. **The live process agrees.**  Read at the F14 address (`0x5ce2fc8`) and at every WKS
   static around it, a running 5.9.0 client returns **0**: `dynamic_data_table` is zero
   because it was never initialised.  Read through the server path, the same process returns
   **29** for gen0.  A zero that is "correctly" read is not the same as a counter that is
   not moving.

**The correct read (server GC).**  `SVR::GCHeap::CollectionCount` is
`*(u32*)(g_heaps[0] + gen*0xA8 + 0x628)`; the getter loads the `g_heaps` pointer from a
static slot, dereferences it once, then adds the per-heap offset:

```
0187e9c7  mov rcx,[145CE7080h]     ; g_heaps array, a static pointer slot
0187e9d1  imul rdx,rax,0A8h        ; gen * sizeof(dynamic_data)
0187e9d8  mov rax,[rcx]            ; g_heaps[0]
0187e9db  mov eax,[rdx+rax+628h]   ; dynamic_data_table[gen].collection_count
```

and `SVR::gc_heap::update_collection_counts` increments the same field
(`inc qword ptr [rcx+rbx+628h]`, `rbx` = the heap), which is the two-function agreement the
workstation cell never had on this process.

**The harness change.**  `DrelayGate1.dll` now accepts three ini keys in addition to
`countrva`:

| key | meaning |
|---|---|
| `countptrrva` | a static slot holding a pointer (5.9.0: `0x5ce7080`) |
| `countderefs` | how many pointer loads to chain (1 for `g_heaps[0]`) |
| `countoffset` | the offset added after the dereferences (gen0: `0x628`) |

`Run-Gate1Probe.ps1` defaults to the server path (`-CountPtrRva 0x5ce7080 -CountOffset 0x628
-CountDerefs 1`) and switches to the flat read when a caller passes an explicit
`-CountRva`.  Both offline tests still pass; the log prints which path it used.

**Live evidence, 5.9.0, in the Nexus (pid 10644).**

| run | window | frame calls | counter | collections |
|---|---|---|---|---|
| `gate1-20261208-025219` | 30 s | 1766 (58.9 /s) | 29 → **30** | **1** |
| `gate1-20261208-025301` | 180 s | 10 520 (58.4 /s) | 30 → 30 | 0 |

So the counter is real, monotonic, and the delta reaches the report; a 30 s run caught one
collection with the frame detour live and `restored: every slot`.

**Consequence for the acceptance arithmetic — a plan decision, not an instrument question.**
In an active Nexus the client collected roughly **once per 1.5–3 minutes** (29 collections in
the ~45 min the process had been up, then one more inside a 30 s window, then none for
180 s).  At ~0.5 collections/min, **650 collections is 16–30 hours** of continuous play.
Route B (calling the collector in-frame) stays dead (F13), so Gate 1's exit criterion as
written ("650 collections while the detour is live") is not reachable in a normal session by
observation.  The three honest options are: (a) run the series on a count target scaled to
the measured rate (e.g. 20 collections × 8 runs, recording the rate as the measurement),
(b) find a state that allocates far more (a busy dungeon with many entities/effects was
never measured), or (c) reopen a *safe* forcing route.  Do not re-run the same three minutes
and expect 650.

**What this does not change.**  The frame witness (58.9 /s on 5.9.0, anchor `0x2c60e5`), the
slot restore, and the "no fault while the detour is live" half of Gate 1 all stand.




---

## 6. What happens when this is answered

1. the torture harness: a probe variant that (a) counts collections, (b) holds the detour
   live on a 56.1 Hz frame site, (c) reports `calls` and `collections` per window, and
   (d) has the two follow-up variants (allocate inside the detour; call back into the game);
2. eight runs against the live client **in a world** (an allocating state — the 5.8.4 menu
   read 0 collections in 180 s, F15), with the relay up so the frame count has its second
   witness;
3. Gate 1 is *closed* only if no run faults and the callback count matches the relay's
   frame window; a fault is a Gate 1 answer too, and it is the answer the plan expects —
   in which case the fallback in PLAN §4 N1 (anchor on a thread the collector treats as
   foreign) is the next experiment.

### 6.0 The live run — one command, and the only step left is the game

Everything offline is measured, and the operator step is one script — plus, since the
client updated to 5.8.4, a two-minute frame re-measurement first (F11). The script writes
this run's ini (the game is started by Steam and cannot inherit our environment), launches
the client through Steam, waits past the launcher, injects `DrelayGate1.dll` from an
elevated injector, records, parses the log into `summary.txt`, closes the game, and — with
`-Runs 8` — repeats all of it into `run1..run8/` and writes one `torture.txt`. The script
self-elevates (UAC), so a normal shell is enough:

```
cd G:\coding\javamapp\drelay
# 1. re-measure the frame site on the current build (2 min; the numbers below need it)
.\hook\tools\native\Run-N1Probe.ps1 -Seconds 120
# 2. observation only: no forcing. The detour is live and the collector's own gen0
#    count is read from memory (0x5821A58, F14 — the WKS cell; on a server-GC client use
#    F16's pointer path). Run it in a world, where the client allocates. One run decides
#    whether the count moves and whether the 650 is reachable.
.\hook\tools\native\Run-Gate1Probe.ps1 -FrameRva 0x947b0e -Predicate collectioncount -Seconds 180
# 3. the eight observation runs, once (2) shows the count is real
#    (5.8.4 anchors; on 5.9.0 substitute run A's FRAME site and -CountPtrRva 0x5ce7080)
.\hook\tools\native\Run-Gate1Probe.ps1 -FrameRva 0x947b0e -Predicate collectioncount -Runs 8 -Seconds 180
```

Steps 2–3 are the consequence of F12/F13. Forcing a collection by calling `RhpCollect` from
the detour hung the game on every attempt (frame 6, frame 1656, menu and in-world), so
route B is dead and the plan's fallback — observation — is the path. Step 2 is a single
probe of the observation channel: it must show the collector's own count moving and the
detour ticking at ~55/s in a state that allocates; only then is the eight-run series
meaningful. (If the count is zero in a world, the client genuinely did not collect — that
is F14's first row, not a broken harness.) `callsWithCollectionInFlight` will be near zero
in observation mode, because the detour body is microseconds — the evidence for Gate 1's
clause is 650 collections during a run with the detour live, plus the frame count and the
absence of faults.

Its own test — `hook/tools/native/Test-RunGate1Probe.ps1`, 43 checks — drives every step
against `Gate1Host.exe --inject-me`, a target that runs the same frame loop and loads
nothing, so only the injector can put the harness inside it (F10).

The build-specific values are the 5.8.4 re-derivation of F11/F14: `countrva 0x5821a58`
(the *workstation* gen0 count — F16 supersedes it with the server pointer path; the runner's
default predicate is `collectioncount`), `collectrva 0x1627e00` (`RhpCollect`, only used by
`callinframe`), `callbackrva 0x163a140`
(the QPC wrapper), and — if forcing is ever revisited — `callinframe_every = 6`. The frame
site is the one value that must still be measured live; the script refuses to run without
`-FrameRva`.

That interval is a correction, and it has two parts. The earlier draft carried `650` and
the gloss "the Phase 2 number", but 650 is how many *collections* the plan requires, not
the gap between them: one collection every 650 frames is 650 collections after hours, so
that recipe could not meet its own criterion. The second part is feedback the first
correction missed: **a forced collection pauses the frame thread** (~35 ms, F9), so the
frame count in a run is smaller than the idle tick, and the collection count is

```
N = T · f / (E + f · C)      f = 55.5 frames/s (measured on 5.8.4),
                             C = 0.035 s per collection, T = 120 s
```

which gives ~838 collections at `-Every 6` but only ~557 at `-Every 10` — so a 120 s run
at the old default would have reported `BELOW 650`. Hence the default of 6; the runner
prints the same estimate at start and grades every run against the target.

Three details that are easy to get wrong, all measured:

- `RhpCollect` reads generation/mode/blocking from `ecx`/`edx`/`r8d`; the harness passes
  `(0, 2, 1)`, the values the runtime's own `GC.Collect` wrapper passes (F9). A bare
  `void(void)` call leaves register garbage there.
- **never** call it from the harness's worker thread (F8: `Thread::WaitForGC` deadlock, no
  crash — a frozen game). `predicate=callinframe` is the mode that works, and it is the
  runner's default.
- the two variants are the plan's requirement, not a debugging aid: `-Variant alloc` puts a
  `malloc` inside the detour, `-Variant callback` calls `0x163a140` (the QPC wrapper in
  5.8.4) from inside it. The callback variant is the expected failure mode; read *how* it
  fails, not just that it did.

What the operator does: leave the client in the menu — the tick runs there, and a loading
screen is not a frame. The proxy is optional for Gate 1; a running relay is the frame-count
witness of §6.1 and costs nothing. Attach to a game that is already open with `-NoLaunch`,
keep it open with `-KeepGame`.

What a run directory holds: `gate1.log` (the raw snapshots), `summary.txt` (parsed totals
and the verdict), `transcript.txt` (the injector's evidence), `drelay-gate1.ini` (what the
run was configured with). A `-Runs N` series adds `run1..runN/` and `torture.txt`, one row
per run plus totals.

Pass look-fors, in the summary, for an **observation** run (`collectioncount`):
`collections` above zero and `target 650: met` for a series run; `collections` does **not**
track `calls / every` any more (nothing is forced); `in flight` will be near zero (the
detour body is microseconds); `gap max` in the 20–50 ms range (a collection's pause, not a
hang); `faults 0`; `restored: every slot`; `RESULT: PASS`; and the game still drawing. The
absolute counter line (`collectioncount value=<n> rva=0x5821a58`) should climb between
windows — if it does not, the client is not collecting (F14's first row).

Fail look-fors: `calls` falling to zero while `inframe calls` stops one ahead of it — the
frame thread parked inside a forced collect call, the F12 signature (only possible if
someone re-enables `callinframe`); `process: still alive but the harness stalled` with a
log that stops mid-window; a crash with `faults` above zero naming an address inside the
GC; `process: died during the window`; or
`predicate=collectioncount unavailable: countrva=…` (a wrong-build address — the run must
not be read as zero collections).

### 6.1 The harness, specified (route-agnostic)

The instrument is **not** the N1 probe: that one deliberately only counts calls and never
touches game memory. Gate 1 needs a detour whose body is *ours* while a collection starts,
so it is a second DLL (`hook/tools/native/Gate1Probe/`), reusing the proven IAT-rewrite
mechanism from `N1Probe/` (one 8-byte store per anchor, restore on unload, `RVA` logging,
`drelay-probe.ini` for configuration — all of it works and is tested).

| part | requirement |
|---|---|
| **anchor** | one chosen frame site from [NATIVE-MAP.md](NATIVE-MAP.md) §N1 — `0x947b0e` on 5.8.4 (`0x90476e` was 5.8.3, F11). The body runs once per frame, ~55/s |
| **body** | no allocation, no locks, no file I/O; a counter, plus (route A) a read of the collection counter, and (F8/F9) the collection call itself **on the frame thread** — a foreign worker thread deadlocks |
| **collection predicate** | route-specific, and the only part that changes between routes: an ETW-derived event count, a hook on a collector-visible import, or a counter around a direct call |
| **per-window report** | `calls`, `collections`, `callsWithCollectionInFlight` (entered before a collection started and returned after it finished — the actual question), max suspension gap, faults |
| **variant 1** | allocates inside the detour (`malloc` + touch, freed on return) — expected to survive, and if it does not, that is a finding about foreign allocations, not about frames |
| **variant 2** | calls back into the game from inside the detour — the expected failure mode; measure *how* it fails (access violation in the collector, hang, silent corruption in the next collection) |
| **witness** | the relay's frame window: the callback count per window must match it; the log also carries the game's own liveness (`Sleep`/`SwitchToThread` anchors keep ticking) |

Failure modes to log rather than crash on: a detour body that never returns (which the next
window's log shows as a missing snapshot), a snapshot that arrives with the counters frozen,
and a process death — the log's last line is the evidence in all three cases, so the writer
thread flushes after every snapshot.

## 7. Handoff notes

- Nothing here starts the game except the eventual torture runs; the machine's game is
  **5.8.4** in `E:\SteamLibrary\steamapps\common\Darza's Dominion`. The copy at
  `hook/obj/native/launch-test/` is the **old 5.8.3** image (it was byte-identical to the
  then-installed game, not to this one) — use it only for offline work that still means
  5.8.3, and pass `--image` explicitly when a command could otherwise pick the installed one.
- The workbench reads the image from `$env:DRELAY_GAME`; `Test-NativeTools.ps1` (39 checks)
  is the workbench self-test — a regression check, not the retired Phase 0 gate, which the
  plan replaces with calibration (N6, not implemented). Nothing here fails closed on a build
  change; it names the build and skips the pinned numbers.
- The probe's frame anchor is chosen, not assumed: `0x90476e` (56.1 Hz, in `0x904700`) is
  the cheapest, and `0x8ac07e`/`0x8ac186` (the pacer, `0x8ac040`) is the alternative.
- If a route needs a live run, it needs an **elevated** shell (the game runs elevated) —
  `Run-Gate1Probe.ps1` and `Run-N1Probe.ps1` both relaunch themselves with a UAC prompt, so
  a normal shell is enough. See [NATIVE-OPERATOR-RUNS.md](NATIVE-OPERATOR-RUNS.md) for the
  commands; both scripts are verified end to end offline (`hook/obj/native/n1-selftest`,
  `gate1-selftest`, and the earlier live `n1-20261025-030702`).
- **Verified 2026-10-25: the agent shell is _not_ elevated** (`IsInRole(Administrator)` is
  false, integrity level not high). Creating an ETW session and opening the game both need
  elevation on this machine, so the *live* half of route A — start an ETW session, launch
  the client to the menu, count `GCStart` events — is an **operator step**, not something
  an automated session can finish. Everything else on this page is offline.
- The synthetic route that mirrors it offline: build a tiny NativeAOT app, run it under
  `dotnet-counters`/`logman` (no elevation needed for a process you own), and see whether
  the *provider* answers at all. That tells us whether the live test is worth the operator's
  time before asking for it.
