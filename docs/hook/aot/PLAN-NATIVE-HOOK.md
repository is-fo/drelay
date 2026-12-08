# Plan — the native hook: an AOT image, and what can still be recovered from it

**Date opened:** 2026-10-25. **Applies to:** the installed 5.8.3 build measured in §1
(`DarzasDominionGame.exe`, NativeAOT). **Status: plan, and N0 is measured.** The workbench
(`hook/tools/native/`), the launch question and the metadata census are answered and reproducible
one command at a time ([NATIVE-MAP.md](NATIVE-MAP.md)); the N1 probe is built, self-tested and has
flown live menu runs — the frame was 56.1 Hz on 5.8.3. **The installed client is 5.8.4 now**
(2026-11-08): the GC entry has been re-derived, and the frame site needs one live re-measurement
([GATE1-GC-ROUTE.md](GATE1-GC-ROUTE.md) §F11). Gate 1's harness and operator command are built and
measured offline; the eight-run torture is the one step left. Nothing in this document has been
built into the hook.

**Read with:** [HOOK-ARCHITECTURE.md](../jit/HOOK-ARCHITECTURE.md) §6 (the gate this plan has to replace),
[CLIENT-FINDINGS.md](../general/CLIENT-FINDINGS.md) (the 5.8.2 client semantics every spike below re-verifies),
[PHASE3-HANDOFF.md](../jit/PHASE3-HANDOFF.md) (the actuator protocol and the movement numbers to reproduce),
[SPIKE3.2-OFFLINE-SOLVER.md](../general/SPIKE3.2-OFFLINE-SOLVER.md) (the solver that survives this update),
[NATIVE-OPERATOR-RUNS.md](NATIVE-OPERATOR-RUNS.md) (the command for each live run, and
what to do while it runs), [GATE1-GC-ROUTE.md](GATE1-GC-ROUTE.md) (Gate 1's prerequisite:
how a collection gets forced, or counted), [VERIFICATION.md](../jit/VERIFICATION.md) (how a run is
proved), and [PLAN-AUTOFARM.md](../general/PLAN-AUTOFARM.md) (the feature set that waits behind this
work).

---

## 0. The shape of the answer, up front

The hook does not launch because **the game is no longer a managed .NET assembly**. The 5.8.3 update
replaced the `DarzasDominion.exe` + `DarzasDominion.dll` apphost with a single **NativeAOT** image,
`DarzasDominionGame.exe`. Evidence in §1. That is not a version bump to re-pin; it removes the three
mechanisms every phase of the old hook stands on: `DOTNET_STARTUP_HOOKS`, the `clrjit` `compileMethod`
detour, and IL-hash identity.

This plan asks a different question from every earlier document: **can the same outcomes — a frame,
the world, the player, and the movement input — be recovered from a stripped, obfuscated, 94 MB
native image, using dynamic anchors and the relay as ground truth?** The honest answer today is
"unknown, and the unknowns are enumerable and individually testable". The plan is therefore a
**feasibility program in eight spikes with three go/no-go gates**, not a port schedule.

| question | answer in this plan |
|---|---|
| Is there any IL left to hook? | No. Measured: no CLR header, no managed assembly on disk, no CLR module loaded in the live process. |
| Can we still get a per-frame callback? | Almost certainly, and **not** from the game's code: from a native API the AOT code calls every frame. Spike **N1**. |
| Can we still read the player? | Probably. The relay gives us the true position each frame, so a memory search is *self-validating*. Spike **N2** — the program's decisive gate. |
| Can we still read enemies, projectiles, the grid? | Unknown. Projectiles are the hardest and are the dodge's prerequisite. Spike **N3**. |
| Can we still steer? | Probably, by writing the same input fields. The old actuator's evidence protocol carries over unchanged. Spike **N4**. |
| Does the decision code survive? | Yes, as source — ≈420 KB of pure-data C# that never touches game types. Where it *runs* is Spike **N5**. |

Two things this plan will not do: pretend the old IL-hash gate still exists (§3.3), and promise a
detour mechanism before it has been measured against the AOT collector (N1, the second-largest risk).

---

## 1. What the image actually is — measured, not inferred

Everything in this table was read off the installed 5.8.3 build on 2026-10-25. Repro: Appendix A.

| fact | value | how |
|---|---|---|
| the executable | `DarzasDominionGame.exe`, 94,584,320 bytes, PE32+ x64 | file |
| Steam build | appid `1895130`, buildid `26186040`, LastUpdated 2026-10-25 | `appmanifest_1895130.acf` |
| game version | `5.8.3` — the string appears in the image exactly once and `5.8.2` zero times (the pinned record is 5.8.2) | string census |
| toolchain | **NativeAOT**, `net10.0-windows7.0`, `win-x64` | CodeView PDB path: `…\native\DarzasDominionGame.pdb` |
| CLR header | absent — data directory 14 is `RVA 0 / size 0` | PE parse |
| single-file bundle | absent — no bundle signature, no `hostfxr`/`coreclr` strings | byte scan |
| live process | 117 modules, **no `coreclr`/`clrjit`/`hostfxr`/`mscoree`** | module enumeration of a running game |
| exports | 39: Brotli\* and `DotNetRuntimeDebugHeader` | export table |
| code inventory | **131,765** `RUNTIME_FUNCTION` entries in `.pdata`, median function **73 bytes** | `.pdata` parse |
| sections | `.text` 22.9 MB, `.rdata` 62.4 MB, `.data` 2.3 MB, `.pdata` 1.58 MB, `.reloc` 1.3 MB | PE |
| CFG | `CF_INSTRUMENTED` set, **no** guard function table, no `GUARD_CF` → not enforced | load config |
| `.rdata` identifiers | 265 389 identifier-like runs (193 989 distinct); 9 973 dotted names are framework/assembly names | string census |
| game type names | **absent** — no `AimbotSystem`, `DarzaWindow`, `HitCharacter`, `ProcessProjectileData`; assembly names *are* present (`DarzaCore`, `DarzaGameNet`, `DarzasDominion`, `MonoGame.Framework`) | string census |
| reflectable member names | **present** — `Prefs`, `EnableAimbot`, `AimbotPriorityMode`, `EnemyData`, `DungeonType`, `Nexus*`, `ProjectileCount` | string census |
| imports | 206 `KERNEL32` (incl. `QueryPerformanceCounter`, `Sleep`, `VirtualProtect`, `LoadLibraryExW`), 29 `WS2_32` (incl. `WSASend`, `WSARecv`, `WSASocketW`), 37 `ADVAPI32` | import table |
| graphics | the exe imports **no** dxgi/d3d12; `mgruntime-dx12.dll` imports `dxgi!CreateDXGIFactory2` + 3 `d3d12` functions | import tables |
| direct launch | `DarzasDominionGame.exe` alone **exits with code 0**; `steam://rungameid/1895130` starts it normally | measured — **and corrected in N0.4: that 0 is a *launcher's* exit code.** The image is two-stage: stage 1 `CreateProcessW`s an identical second copy, returns 0 after ~1.1 s, and the copy is the game. An appid is needed (`steam_appid.txt` in the **working directory**, or `SteamAppId` in the environment); `steam_api64` is loaded at runtime, not imported. See [NATIVE-MAP.md](NATIVE-MAP.md) §N0.4 |
| the old IL dump | survives at `hook/work/probe-api/World.il` — 89 MB, 2.22 M lines, 3 584 classes, 23 953 methods — but its method bodies are **control-flow obfuscated** (`switch` dispatcher + `xor` against `hehe…`), and its 1 027 `ldstr` literals are blank in this dump | measured |

Two readings of that last row matter for everything below:

- **The old IL is not a fingerprint corpus.** The strings are empty and the control flow is flattened,
  so "find the native function whose IL looked like this" has nothing stable to match on. What the IL
  *does* still give is the **type graph and the field declarations in order** — `Player` extends
  `Character`, its fields in declaration order, the classes that hold the world, the packet DTOs. That
  is a prior about *layout*, and layout is what offsets are made of. Use it that way and no other.
- **The obfuscation is now also in the native code.** The 5.8.3 image was compiled from obfuscated
  IL, so static decompilation will be a dispatcher soup — the same reason the 5.8.2 reversal was
  done by measurement rather than by reading. Static analysis is a *map*, dynamic anchors are the
  *compass*.

The metadata that survives is exactly the reflectable surface — settings, JSON DTOs, a few contracts
(`Contracts.IPacketProvider`). It is worth one spike of its own (§4, N0.3): if a member name we need
is in that blob, it is a free anchor; if it is not, we ignore it.

---

## 2. What the update killed, and what it leaves standing

| old mechanism | where it lived | state now | replacement |
|---|---|---|---|
| `DOTNET_STARTUP_HOOKS` loads the managed bootstrap before `Main` | [DrelayHookShared.h](../../../hook/native/DrelayHookShared.h#L72), [DrelayMain.cpp](../../../hook/native/DrelayMain.cpp#L20-L23) | **dead** — there is no .NET host to honour the variable | none needed: injection after the window exists (Spike N1) |
| `getJit` → `compileMethod` vtable detour | [DrelayInstall.cpp](../../../hook/native/DrelayInstall.cpp#L811-L815) | **dead** — `clrjit.dll` never loads; the install would log `clrjit=0 coreclr=0` and stop | native detours on imported APIs, not on game methods |
| IL-hash target identity (six targets) | [known-build.json](../../../hook/known-build.json) | **dead** — no IL to hash | runtime **calibration** + a self-check gate (§3.3) |
| managed replacement on the game's thread (the GC-safe entry Phase 2 proved) | [MANAGED-ENTRY-HANDOFF.md](../jit/MANAGED-ENTRY-HANDOFF.md) §0.2 | **dead** — there is no managed target to replace, and the AOT collector knows nothing about a foreign frame | detours placed *inside a native transition* (the one trick, §3.2) |
| reflection field access (`FieldAccessor`, name-based `ldfld`) | [FieldAccessor.cs](../../../hook/managed/Drelay.Bootstrap/FieldAccessor.cs) | **dead** — metadata trimmed | raw offsets, **derived per build** by calibration |
| reward: frame sensor, collision observation, escape, auto-aim, steering, world log | Phases 1–3 | all inert | rebuilt on the anchors in §3.2 |

What survives, and it is the expensive part:

| asset | why it still matters |
|---|---|
| **the solver and its snapshot types** — `DodgeSolver.cs`, `DodgeSnapshot.cs`, `TrajectorySampler.cs` | pure-data C#, no game types, ≈420 KB of tuned decision code. It only needs a snapshot and a write path. |
| **the path planner, dungeon solver, route follower** | same: pure data in, decision out. |
| **`WorldLog`** | its JSON schema is the acceptance test for whatever the state reader produces. |
| **the relay** | works, and is the only ground truth on the wire: packet ids, positions, spawns, kicks. Every memory hypothesis below is validated against it, live. |
| **the evidence discipline** — forced-GC torture, endurance runs, wire witnesses | unchanged; §4 uses the same instruments. |
| **the 5.8.2 client map** (`CLIENT-MAP.md`, 3 389 lines) | wrong about addresses, right about shape. A guide for what to look for, not where. |

---

## 3. The architecture this plan bets on

### 3.1 Three tiers, and the boundary between them

```
game (native AOT, obfuscated)          our native shim (C++, MinHook)
┌────────────────────────────┐         ┌─────────────────────────────────────┐
│ AOT game code              │         │ 1. anchors: QPC, WSASend/WSARecv,   │
│   ↕ P/Invoke (native       │◄────────┤    GetCursorPos, DXGI Present        │
│      transition)           │  detour │ 2. snapshot: raw reads, no calls     │
│ native APIs (kernel32,     │─────────►│    into AOT code, no allocation      │
│  ws2_32, dxgi, mgruntime)  │         │ 3. writes: the input fields          │
└────────────────────────────┘         │ 4. self-check: fail closed           │
                                       └──────────────┬──────────────────────┘
                                                      │ shared memory (existing
                                                      │ `shared.block` shape)
                                       ┌──────────────▼──────────────────────┐
                                       │ decision host (existing C# solver)   │
                                       └──────────────┬──────────────────────┘
                                                      │ packets, as always
                                       ┌──────────────▼──────────────────────┐
                                       │ relay: ground truth, acceptance      │
                                       └─────────────────────────────────────┘
```

### 3.2 The one trick: hook the native transition, not the AOT function

The old hook eventually learned that a **native detour calling into managed code is unsafe on the
game's thread** — the runtime cannot unwind a managed stack interrupted by a native frame without a
transition marker, and the collector died inside its mark phase in roughly one run in four
([PHASE2-SCOPE.md](../jit/PHASE2-SCOPE.md) §4.3). The AOT collector has the same class of problem for the
mirror-image reason: it has **no stack map** for our frame.

So do not put our frame on an AOT stack at all. Every anchor in this plan is a **native API the game
calls from managed code through a P/Invoke**. At that instant the thread is already in a transition
the collector understands, and a foreign frame *inside* the native call is — **hypothesis** — legal.
That hypothesis is N1, and it is the program's first gate. If it is false there is a fallback
worth trying (hook only threads the collector treats as foreign, e.g. the render thread), and after
that the program stops.

This is also why the plan anchors on APIs rather than on game code even where a game function would
be more convenient:

| what we need | native anchor | what it gives |
|---|---|---|
| a frame tick | `QueryPerformanceCounter` — **doubtful: N0.2 measured only five readers, all runtime infrastructure**; hook the timing helper at `0x16589b2`, `Sleep`/`SleepEx`, `GetTickCount64` and the send path together and let the cadence decide — and `DXGI Present` (via `mgruntime-dx12`'s `CreateDXGIFactory2`) | per-frame callback + a return address **inside** the AOT frame loop |
| the movement we send | `WSASend` | the exact bytes the client sends this frame, with a call stack into the game's net layer |
| the world as the server sees it | `WSARecv` / completion | spawns, movements, health — the relay's own view |
| the client's own input | `GetCursorPos`/`GetKeyboardState`/`GetRawInputData`, imported by **`mgruntime-dx12.dll`** (not by the exe); `dinput8.dll` is also loaded | the value the movement law is about to consume |

The return addresses captured at those anchors are the **root set for static analysis**: they are
known-address entry points into the AOT image, inside functions we already know the role of. That is
what makes a 131 765-function image tractable at all.

### 3.3 The gate becomes a calibration, not a pin

The old gate was an identity check: SHA-256 of the assembly, then the IL hash of each of six methods,
and a refusal if anything differed. That is unavailable, and *should not* be imitated — there is
nothing stable to pin. What replaces it:

1. **discovery is performed every run**, not read from a table;
2. **every discovered fact has a self-check**, evaluated before anything is written (e.g. "the struct
   I think is `Player` must have a position that agrees with the relay's own `GmMove` within 0.01
   units for three consecutive frames");
3. **the gate fails closed**: any failed check unhooks and logs, it never patches a guess
   — **this is the specification, not the state.** `known-build-aot.json` records all three named
   checks as `not implemented`, and `Test-NativeCalibration.ps1` (N6) does not exist yet; the
   probes today are fail-closed only in the narrow sense that a bad detour unhooks, not in the
   sense that a wrong derived fact is refused;
4. a **calibration record** (`hook/known-build-aot.json`) stores the exe hash and the result of the
   last successful derivation, so a new build is *named* as new rather than silently mis-read.
   Note what it is not: the retired JIT build's fingerprint gate pinned six methods by IL hash and
   *failed* on any mismatch; this record has nothing to hash, and the tooling **skips** the pinned
   numbers on a different build instead of failing them.

The instrument that enforces this is `Test-NativeCalibration.ps1` (N6), the spiritual successor of
`Fingerprint.ps1` — except that it re-derives instead of comparing. It is **not written yet**;
until it is, the discipline in this section is a rule the spikes follow by hand.

---

## 4. The spikes

Each spike states its question, the method, the deliverable, the **exit criterion** (what makes it
"answered") and the **kill criterion** (what makes the program stop or re-scope). Effort is one
focused engineer.

### N0 — workbench: the image becomes readable

**Question:** can a function be named, xref'd and disassembled reproducibly, offline?

- **N0.1 static workbench.** Import the image into Ghidra headless (11.4.x; a JDK 21 is required and
  the machine has 26 — install Temurin 21 beside it) and measure import time/RAM; in parallel build
  `hook/tools/native/` on **iced-x86** (pip, network works) for the cheap operations that do not need
  a decompiler: `.pdata` function inventory, RIP-relative xrefs, string/identifier census, and a
  per-function disassembly dump. The iced path is primary; Ghidra is for decompiling the handful of
  functions a spike chooses.
- **N0.2 call-graph from anchors.** Given a return address captured at a native API, list its
  containing function (from `.pdata`), its callers and callees (from xrefs), and its basic blocks.
- **N0.3 metadata blob.** Locate and parse the NativeAOT reflection metadata the census already
  found (`Prefs`, `EnableAimbot`, `EnemyData`, …): which types and members survive, and is any of
  them on our list? A free anchor or a dead end, either way answered cheaply.
- **N0.4 launch and injection.** Explain the observed **exit code 0** on direct launch; confirm that
  Steam-launched injection works (poll for the process, `CreateRemoteThread` + `LoadLibraryW`). No
  early-injection requirement exists any more — the old "before `Main`" constraint died with the JIT
  hook — so injecting when the window exists is acceptable.

**Deliverable:** `hook/tools/native/` (scripts + a one-page usage), `docs/aot/NATIVE-MAP.md`
skeleton, and a note on the metadata result.
**Exit:** "what calls this address / what does this function look like" answered reproducibly, and
the game accepting a late `LoadLibraryW` injection.
**Kill:** none — Ghidra being unusable only changes N0.1's tool.

### N1 — the frame, and whether a foreign frame survives the AOT collector

**Question:** can we run our own code at 50–60 Hz inside the game's process without the collector
killing it, and did we find the real frame loop?

Method:

1. a probe DLL hooking `QueryPerformanceCounter` and `WSASend`, logging `RtlCaptureStackBackTrace`
   and the return addresses for 60 seconds of play;
2. identify the derived `Update`/`Draw` from those stacks — the 60 Hz cadence and the relay's own
   frame log are the witnesses; a stack that repeats once per frame is the tick, and MonoGame's
   `Game.Tick` → virtual `Update` shape gives the derived override as the nearest AOT frame below the
   `Game` code;
3. **GC torture** — the Phase 2 instrument, reused verbatim: detour live, collections forced from
   the frame thread itself (a foreign thread deadlocks in `Thread::WaitForGC` — GATE1 §F8), eight
   runs; then a variant that allocates inside
   the detour; then one that calls back into the game (expected to be the failure mode — measure it
   rather than assume);
4. anti-debug sanity: attach a debugger, set a breakpoint, confirm the game does not care
   (`IsDebuggerPresent` is imported, but it is almost certainly CoreLib's `Debugger.IsAttached`).

**Deliverable:** a minimal shim that reports `frame hz`, `anchor hits`, and survives the torture; a
short table of which variants survived.
**Exit:** eight runs × 650 forced collections with the detour live; a frame callback whose count
matches the relay's frame window; the derived `Update` identified by three independent witnesses.
**Kill:** if *every* variant — including a detour that only reads memory and returns — dies in the
collector, and the render-thread fallback also dies, the program stops here.

### N2 — the player — **the decisive gate**

**Question:** can the player object and its field offsets be recovered without symbols, with enough
certainty to write to them?

Method, in the order that fails cheapest:

1. **self-validating search.** The relay decodes `GmMove` and knows the player's x/y/z each frame.
   Scan the process for a float triple matching it; while the character walks, the correct candidate
   tracks the relay within a fraction of a unit; while standing, it is stable. A wrong candidate has
   no reason to agree with the wire.
2. **object recovery.** Walk backwards from the field block for an AOT object header (a
   `MethodTable*` in the first 8 bytes, an obvious object size) and forward for a cluster of
   plausible fields; confirm the cluster with a second, independent wire fact — health from
   `GmHealthUpdate`, the facing angle from `GmMove`, the radius from a known collision distance.
3. **write-watch.** Catch the writer of the position each frame — a `PAGE_GUARD` + VEH page trap or a
   hardware write breakpoint — which yields (a) the movement integrator, and (b) by tracing what it
   reads, the input struct that N4 needs.
4. **stability.** Two launches, two worlds, a death and a respawn. Note whether the AOT collector
   moves objects (if it does, every pointer must be re-derived each frame rather than cached — a
   design decision, not a failure).

**Deliverable:** `Player` snapshot with ≥5 fields and the write-watch result.
**Exit:** 10 minutes of live play in which the snapshot's position agrees with the relay's `GmMove`
within 0.01 units on ≥95 % of frames, across two launches, and health agrees with `GmHealthUpdate`
on every change.
**Kill:** if no candidate survives the walk/stand test before the spike is called off, **the program
stops** —
this is the gate that decides whether anything here is possible.

### N3 — the world: enemies, projectiles, the grid

**Question:** can the dodge's threat set be read at all, and can the client's collision grid?

- Reach the world container from the player (a player knows its world in every client): pointer-chase
  candidates, accept the one whose child collection contains the player's own pointer.
- **Enemies:** validate against the relay's object stream — ids, names, positions, health. The
  `WorldLog` schema ([WorldLog.cs](../../../hook/managed/Drelay.Bootstrap/WorldLog.cs)) is the
  acceptance test, already written.
- **Projectiles:** the hard one. Validate against `GmProjectile` spawns: for each frame, every
  projectile the relay knows about must be in the container with a position consistent with the
  trajectory the relay can re-derive from the same packets. This is far stronger than the 5.8.2
  sensor's own validation, because it is anchored to a second, independent observer.
- **Collision grid:** dimensions arrive on the wire (`GmMapInfo`), so the grid is a 2-D array whose
  dimensions must match; the map log's own walkable/solid counts constrain the search.

**Exit:** per class — enemies ≥95 % of relay-known objects per frame; projectiles ≥95 % with position
error below half a tile; grid dimensions exact on three maps.
**Kill / re-scope:** if projectiles cannot be validated before the spike is called off, the
deliverable degrades to
**auto-aim + escape** (no dodge), which is still a usable product and still needs N2 and N4.

### N4 — actuation

**Question:** can we steer, and does the server accept it?

Reuse Phase 3's protocol verbatim: find the input fields (from N2's write-watch: the integrator reads
them, the input poll writes them), write a heading, and check the three witnesses — the value read
back equals the value written, the heading follows to within 2°, and the relay sees `GmMove` and **no
`GmKicked`**. The run to reproduce is `20261014-040859-p22748` (eight headings, worst residual
`0.0000000 rad`).

The one new question: *when* in the frame the write must land. A detour on `Present` may be a frame
late — 16 ms at 60 Hz, inside the 55–98 ms budget the whole design was justified by
([TIMING.md](../general/TIMING.md)), but it must be measured, not assumed. If it is too late, the anchor moves
to the input poll (`mgruntime`'s `GetCursorPos`/`GetRawInputData`, or `dinput8`), which is earlier in
the frame and still a native transition.

**Exit:** eight-heading sweep with the three witnesses; input released on shutdown.
**Kill:** if no write in any frame phase moves the character without a kick, the product is
auto-aim-only (no steering).

### N5 — the decision host

**Question:** where does the existing C# solver run, and at what cost?

Three options, evaluated in this order and measured against the Phase 3 budget (a 150 µs decision
slice, [PHASE3-SCOPE.md](../jit/PHASE3-SCOPE.md) §5.2):

| option | shape | cost | risk |
|---|---|---|---|
| **A. private CLR in-process** | the shim hosts `hostfxr`/CoreCLR and loads a solver-only build of `Drelay.Bootstrap.dll`; it never registers a startup hook and never hooks the JIT | smallest code change; reuses ≈420 KB of tuned C# | two collectors in one process — ours operates on its own thread and never touches AOT frames; must be measured |
| **B. port to C++** | reimplement `DodgeSolver`/`DodgeSnapshot`/`TrajectorySampler` natively | every tuning change is made twice | none of A, but it is the largest single item in the plan |
| **C. decision in the relay** | snapshot → shared memory → Java solver → back | keeps one runtime, reuses nothing (the solver is C#) | the latency this project was built to avoid, and a rewrite |

The plan recommends **A**, with **B** as the fallback if the two-runtime arrangement cannot be made
to behave. Note that A also preserves the option to keep the *whole* current module set (farmer,
path planner, dungeon solver) without a port.

**Exit:** per-frame cost `p50/p99` for snapshot → decision → write, on a live run, against the 150 µs
slice; a documented waiver if it cannot be met.
**Kill:** none — this is a choice, not a gate.

### N6 — the gate

**Question:** what refuses a bad derivation before it writes to the game?

Implement §3.3: per-fact self-checks; fail-closed behaviour; `hook/known-build-aot.json`; and
`Test-NativeCalibration.ps1`, which runs the derivation against a deliberate set of corrupted inputs
(a shifted offset, a swapped pointer, a struct that is one field short) and must refuse each one.
The old gate's guarantee — "an update produces one line and does nothing, not a crash" — is the bar.

**Exit:** every injected fault is refused, with a named reason, and the game is untouched.
**Kill:** none.

### N7 — end to end

In the order that pays back fastest:

1. **auto-aim** — read enemies (N3), write the aim (N4). Smallest surface, immediate value, and it
   exercises read+write+decision without the dodge's timing.
2. **dodge with the existing solver** — snapshot → solver → steer, then the Phase 3 session protocol
   (`Run-Phase3Session.ps1`) and the endurance run, with the relay's `GmKicked` as the wire witness.
3. **the farmer** — nothing new; it is `PLAN-AUTOFARM.md` on top of (1) and (2).

**Exit:** the Phase 3 acceptance numbers reproduced, and 60 minutes of play with no fault.

---

## 5. Order and the three gates

| # | spike | depends on | gate |
|---|---|---|---|
| N0 | workbench, injection, metadata census | — | — |
| N1 | frame anchor + foreign-frame GC safety | N0 | **Gate 1: mechanism** |
| N2 | the player, and the write-watch | N1 | **Gate 2: the program** |
| N3 | enemies, projectiles, grid | N2 | **Gate 3: scope** |
| N4 | actuation | N2 | — |
| N5 | decision host | N2 | — |
| N6 | calibration gate | N2 | — |
| N7 | auto-aim → dodge → farmer | N3–N6 | — |

**Gate 1 (after N1):** if foreign frames cannot survive the AOT collector, stop.
**Gate 2 (after N2):** if the player cannot be located and validated, stop. This is the real bet;
everything before it is cheap, everything after it is not.
**Gate 3 (after N3):** if projectiles are not readable, re-scope to auto-aim + escape.

N4 and N5 may run in parallel with N3 once N2 closes — they share only the player's fields.

---

## 6. What would stop this plan

1. **The AOT collector cannot tolerate a foreign frame** (N1). Mitigation: the native-transition trick;
   fallback: anchor on a thread the collector treats as foreign; then stop.
2. **The player cannot be located without symbols** (N2). Mitigation: relay-anchored self-validation;
   the search space is small because the position is known every frame. If this fails, nothing
   downstream can work.
3. **The world containers are not reachable from the player** (N3). Mitigation: reach them from the
   receive path instead — the packet handler must have a world reference; re-scope if not.
4. **Obfuscation plus AOT makes static analysis useless** (already partly true). The plan's answer is
   that static analysis is never load-bearing: every fact is discovered dynamically and validated
   against the wire.
5. **A future update moves everything again.** This is now permanent, not an event: the calibration
   gate is designed to re-derive, and the plan should be judged on how cheaply it re-derives (N6 is
   the deliverable that makes updates survivable).
6. **Anti-cheat.** None observed — no driver, no integrity check, and `IsDebuggerPresent` is the only
   debugger-related import. If that changes, this ends.
7. **Effort.** The 5.8.2 program's history says expect two misdiagnoses per spike; this plan is
   counted in spikes, not in dates.

---

## 7. What this plan does not establish

- that the recovered offsets are stable across *sessions* — only across launches, until measured;
- any performance number; the frame budget is N5's output, not this document's claim;
- that the 5.8.3 gameplay logic matches the 5.8.2 documentation. The assembly split is *not* the
  change — the 5.8.2 IL already references `DarzaCore` (64 317 times) and `DarzaGameNet` (23 549
  times) — the change is the toolchain and the rendering backend: a MonoGame NativeAOT image over
  `mgruntime-*` native runtimes, in place of the SharpDX/WindowsDesktop root apphost. Whether the
  game logic itself moved is unknown until a spike reads it, so every semantic claim in
  `CLIENT-MAP.md` is a hypothesis to re-verify, not a given;
- that any of this is worth doing before the relay's 5.8.3 protocol work is confirmed — the proxy is
  the working product and remains the fallback.

---

## 8. Tooling and environment, as measured today

| item | state |
|---|---|
| Python | 3.10.0 with numpy 1.23.2; `pip` reaches PyPI (capstone/iced-x86/frida-tools installable) |
| Java | OpenJDK 26.0.1 (Ghidra 11.4 wants 21 — install a second JDK) |
| Ghidra | **not installed**; no `GHIDRA_HOME` |
| MSVC / build | present — `hook/build.ps1` builds the current artifacts |
| MinHook | vendored at `hook/thirdparty/MinHook` |
| debugger | not verified against 5.8.3 (N1, step 4) |
| the game | `E:\SteamLibrary\steamapps\common\Darza's Dominion`, 5.8.3, NativeAOT |
| the relay | working (operator-confirmed 2026-10-25) |

---

## 9. The first three actions

1. **N0 — done.** `hook/tools/native/` is built on iced-x86 (a full cross-reference scan of the
   7.1 M-instruction image takes 17 s and answers `nmap at|callers|callees|blocks|disasm`), the
   plan's §1 table is one command, and the metadata container is parsed: 76 assemblies, 7 388 types,
   2 298 of them the game's own. Ghidra is deliberately **not** installed: the iced path answers
   every N0 question. Results: [NATIVE-MAP.md](NATIVE-MAP.md) §N0.1–§N0.3.
2. **The 30-minute probe — flown once (menu state).** `hook/tools/native/N1Probe/` is the probe DLL
   and its synthetic host; `Test-Probe.ps1` passes 12/12 offline. Injected into the live game for
   60 s it measured what the plan assumed: QPC is called **half a million times a second**, mostly
   by a spin helper, and the **frame cadence of 58.8 Hz is visible on seven separate sites**.
   ≈56 M intercepted calls, no fault. The wire anchors saw nothing (no login), and Gate 1's torture
   loop is still the outstanding step: [NATIVE-MAP.md](NATIVE-MAP.md) §N1.
3. **N0.4 — done.** See [NATIVE-MAP.md](NATIVE-MAP.md) §N0.4: the exit-0 question is answered (a
   self-relaunching launcher, not the game), the injector is built and passes its synthetic test, and
   the hazard that a naive name-match injection lands in stage 1 — and loses the hook a second later
   — is measured and fixed (`--settle 2000`). The Steam launch is the supported path.

If (2) produces AOT return addresses with plausible frame cadence, Gate 1 is one torture loop away,
and the program is worth starting.

---

## Appendix A — the measurements, and how to reproduce them

```powershell
# the install is no longer a .NET apphost
Get-ChildItem "E:\SteamLibrary\steamapps\common\Darza's Dominion" -File   # only DarzasDominionGame.exe + natives
# the runtime the process actually loads
$p = Get-Process DarzasDominionGame
$p.Modules.ModuleName | Where-Object { $_ -match 'coreclr|clrjit|hostfxr|mscoree' }   # empty
# the toolchain, from the CodeView record
#   …\native\DarzasDominionGame.pdb   (net10.0-windows7.0 / win-x64)
```

The PE facts in §1 — CLR directory `0/0`, 131 765 `RUNTIME_FUNCTION`s, median 73 bytes, sections,
exports, CFG flags, import tables, the identifier census — come from a throwaway Python/PowerShell
parse of the PE headers and are reproduced by the N0 tools. The 5.8.2 IL is at
`hook/work/probe-api/World.il` (89 MB, misnamed: it is the whole client).

## Appendix B — why "re-pin the IL hashes" is not an option

`known-build.json` pins six methods by the SHA-256 of their IL and the assembly by its own hash. In
5.8.3:

- there is **no assembly file** and **no IL** in the shipped artifact;
- there is no `clrjit` to compile that IL, so even a hypothetical embedded IL would never reach a
  detour point;
- even if 5.8.3 had shipped IL, the AOT image carries no per-assembly boundary and no type or method
  metadata for anything that is not reflectable (§1), so there is nothing in the artifact to match a
  pinned method against.

A future build could, in principle, be re-pinned the same way — if the developer ever ships a managed
build again. Until then, identity has to be *derived*, which is what §3.3 and N6 replace the gate with.
