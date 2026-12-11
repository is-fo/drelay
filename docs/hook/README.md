# The hook docs — what is here, and which build it describes

This directory is the written half of the hook work: the measurements, the plans, the
handoffs and the design. It is organised by **which build the document is about**, because
the client changed toolchain on 2026-10-25 and everything written before that describes a
program that no longer exists in the same form.

| directory | what it is | when it applies |
|---|---|---|
| [`jit/`](jit/) | the **legacy JIT build** — the managed .NET hook: `DOTNET_STARTUP_HOOKS`, the `clrjit` `compileMethod` detour, identity by IL hash | the 5.8.2 client; the client in `hook/` for reference |
| [`aot/`](aot/) | the **NativeAOT build** — the current hook: a native shim on IAT anchors, discovery instead of pinning | the 5.8.3+ clients (`DarzasDominionGame.exe`) |
| [`general/`](general/) | everything that is **not about a build**: client research, the dodge and pathfinding design, the feature plans, the solver | both, and neither — these are the claims the hook implements |

**The dating rule.** A document created **before 2026-11-25** is `jit/` unless it is a
general design document. Everything created after that date is `aot/`. Two documents break
the rule on purpose: [`aot/PLAN-NATIVE-HOOK.md`](aot/PLAN-NATIVE-HOOK.md) and
[`aot/NATIVE-MAP.md`](aot/NATIVE-MAP.md) were opened on 2026-10-25, *about* the new image,
before the cutover — they are the AOT plan, not a JIT record, so they sit with the build
they describe. The rule is a default, not a taxonomy: **the build a document is about wins
over the date it was written.**

Outside this directory: [`../bridge/`](../bridge/) is the relay↔hook bridge, and
[`../proxy/`](../proxy/) is the relay itself. The code index — what builds, what runs, and
what evidence exists — is [`hook/README.md`](../../hook/README.md), which is also the entry
point for the operator.

---

## `jit/` — the legacy build (5.8.2)

Read in this order. The build identity comes first, then how bytes get in, then the phases.

| document | what it is |
|---|---|
| [HOOK-BUILD-MATRIX.md](jit/HOOK-BUILD-MATRIX.md) | the verified build: `hook/known-build.json`, `hook/tools/Fingerprint.ps1`, six targets pinned by IL hash, the mutation test that proves the gate can still fail, and why a game update produces one line rather than a crash |
| [HOOK-ARCHITECTURE.md](jit/HOOK-ARCHITECTURE.md) | how the hook gets in and stays in: the JIT detour versus a profiler, injection, identity, GC and pooling safety, the frame budget, the startup self-checks |
| [IMPLEMENTATION-PLAN.md](jit/IMPLEMENTATION-PLAN.md) | the five-phase plan with spikes, deliverables and exit criteria — the map every phase document hangs from |
| [PHASE1-SCOPE.md](jit/PHASE1-SCOPE.md), [PHASE1-HANDOFF.md](jit/PHASE1-HANDOFF.md), [PHASE1-VERIFICATION.md](jit/PHASE1-VERIFICATION.md) | get in: injection before `Main`, the JIT/EE GUID, the target match, the frame-tick patch |
| [PHASE2-SCOPE.md](jit/PHASE2-SCOPE.md), [MANAGED-ENTRY-HANDOFF.md](jit/MANAGED-ENTRY-HANDOFF.md) | observe: the sensor, the managed replacement on the game's thread, the forced-GC torture |
| [PHASE3-SCOPE.md](jit/PHASE3-SCOPE.md), [PHASE3-HANDOFF.md](jit/PHASE3-HANDOFF.md) | act: the movement integrator as a pinned target, the steering protocol and its witnesses |
| [VERIFICATION.md](jit/VERIFICATION.md) | the playbook: five layers from the static gate to the on-the-wire check, and what each can and cannot establish |
| [HANDOFF-LAUNCH-CONFIG.md](jit/HANDOFF-LAUNCH-CONFIG.md) | the launcher: one command, a config file, precedence, game-path discovery |
| [HANDOFF-TS-HIJACK-CRASH.md](jit/HANDOFF-TS-HIJACK-CRASH.md) | the release-blocking `TS_Hijacked` crash on the operator's second machine — twelve configurations and what each ruled out |

**Read this when:** you are working on the managed hook, or you are reading the AOT docs and
want to know which mechanism they replaced. The JIT gate vocabulary (`fails closed`, six
targets, the mutation test) does **not** carry over — see the warning below.

## `aot/` — the NativeAOT build (5.8.3 and later)

The client is one stripped, obfuscated, ~95 MB native image. There is no IL, no `clrjit`,
no startup hook, and no address that survives a game update.

| document | what it is |
|---|---|
| [PLAN-NATIVE-HOOK.md](aot/PLAN-NATIVE-HOOK.md) | **the program**: what the update killed, the one trick (hook a native transition, not an AOT function), the three tiers, and eight spikes with three go/no-go gates. N2 decides whether the programme exists |
| [NATIVE-MAP.md](aot/NATIVE-MAP.md) | the image **as measured**: `.pdata`, the AOT metadata blob and its type graph, the RTR sections, launch and injection, the frame probe |
| [NATIVE-OPERATOR-RUNS.md](aot/NATIVE-OPERATOR-RUNS.md) | one section per live run: the command, what to do while it runs, how to read what comes back |
| [GATE1-GC-ROUTE.md](aot/GATE1-GC-ROUTE.md) | **Gate 1's prerequisite**: how a collection gets forced, why forcing is dead in this image, and how it gets counted instead |
| [HANDOFF-AGENT-HOOK-DEV.md](aot/HANDOFF-AGENT-HOOK-DEV.md) | the operations handoff for an autonomous agent — the harness permission model, the client's own log as a state channel, the build order. **§15–§17 are the current state and supersede earlier sections** |
| [HANDOFF-20261209-AOT-MERGE-AND-DODGE.md](aot/HANDOFF-20261209-AOT-MERGE-AND-DODGE.md) | **the session handoff and the next work order**: what the probe can do after the `0x56`/`ProjHit` work, the measured projectile speeds and flight times, the merge of `feat/aot-direct-call` (`fd734d9`), the design for the first live dodge, and **§5.5 — the dodge host built against that design** (`hook/tools/DodgeHost`, the legacy solver compiled into a net8 host) |
| [HANDOFF-20261209-AUTODODGE-LIVE.md](aot/HANDOFF-20261209-AUTODODGE-LIVE.md) | the autododge session's work order, on branch `feat/autododge`: the first two live runs (the seam proof, the false stale fix, 457 dodge decisions), the operator's verdict that the host *"does not correctly determine where the projectiles actually are"*, the wire-vs-memory answer (`0x56` spawns only, no live positions), the model's falsification against the client's own hits (`hit_angle.py`: 0.21 u p50 perpendicular miss), and the ranked hypotheses and experiments that settle them |
| [PROJECTILE-MEMORY.md](aot/PROJECTILE-MEMORY.md) | **the live projectile reader**: the object graph, the MethodTable learning pass and its instruments (`projnear`, `projgate`, `projmove`), the `drelayProjMem` layout (positions, measured velocities, the zone-scoped serial), and how to read a run's log |
| [HANDOFF-20261209-PROJECTILE-MEMORY.md](aot/HANDOFF-20261209-PROJECTILE-MEMORY.md) | the reader's handoff: runs 1-9, the vote rules that were wrong and the measurements that fixed them, and the reader's acceptance passes. **The decision path has moved on** — see the consumer handoff below |
| [HANDOFF-20261209-PROJMEM-CONSUMER.md](aot/HANDOFF-20261209-PROJMEM-CONSUMER.md) | run 10 (the reader's acceptance pass — a refused zone, then `0x7ff63c3b0db0` at `dist=0.00`, up to 78 bullets, both forms of zone transition), the zone generation the walk now publishes, `ProjMemThreats` (the decision path from observed position + measured velocity, keyed `(zone, serial)`), `--source auto\|ring\|mem`, and the first live steering run's checklist and failure branches |
| [HANDOFF-20261209-DODGE-ALGORITHM-PORT.md](aot/HANDOFF-20261209-DODGE-ALGORITHM-PORT.md) | **the current work order**: the managed dodge's algorithm ported into the AOT host — the measured speed and course (`UpdateSpeed`), the player's own input as intent (`MoveAngle`/`Moving` through `World+0x278 → scene+0x2D0`), the `MoveSpeed` multiplier and the `stand` → `Stop` policy the presets carry, `CouldReach` and the linearity gate — plus the exact list of the old algorithm's inputs the probe still cannot read and what each needs |
| [HANDOFF-20261210-PROJDESC.md](aot/HANDOFF-20261210-PROJDESC.md) | where the disc, the rolled damage and the ownership booleans actually live on the NativeAOT node (`+0x328`, `+0x510`, `0x55C–0x562`), why the declaration order was a trap, and the discovery rule each field is adopted by. **Accepted live 2026-12-10 11:41** |
| [HANDOFF-20261210-DISC-MARGIN.md](aot/HANDOFF-20261210-DISC-MARGIN.md) | **the disc-margin work order**: the run that accepted the field read, measured against the hits it still took — 35 enemy hits, a chosen clearance of p50 0.046 u before them, and 51 % of threat-carrying frames the solver never evaluated. The fixes: `--disc-margin` (the client's disc is a lower bound), a motion-aware threat gate, a median-disc fallback for a bullet's first walk, and the straight-line trajectory as the named next piece of work |
| [HANDOFF-20261210-STEER-FRAME.md](aot/HANDOFF-20261210-STEER-FRAME.md) | **the run after it was worse, and why**: the character walked ~180 deg away from every command because the dungeon's `WorldRotation` is unreadable on the AOT build and the host assumed 0. The measured frame error in each run, the two-path self-calibration (`--rotation auto`) that fixes it, and the failure branches for the next run |
| [HANDOFF-20261210-DISC-STARVE.md](aot/HANDOFF-20261210-DISC-STARVE.md) | **the disc that "always falls back"**: the 20:06 run logged `radiusoff=0x0` on all 242 walks, and the cause was budget accounting, not the offsets — the radius search billed a READ instead of a distinct bullet, so 600 reads at 4 per walk spent the whole window in ~2.6 s on the same few same-size nodes and the two-size rule never confirmed. The per-distinct-bullet search, its `disc=best/scanned` progress and `projdisc` diagnostic, the starvation fixture, and `-ProjFields` as the deterministic pin |
| [HANDOFF-20261210-FRAME-BUDGET.md](aot/HANDOFF-20261210-FRAME-BUDGET.md) | **the stutter was a syscall**: the 21:18 run's walk cost 30-118 ms/tick with ~100 bullets and the game tick fell 56→19 Hz, because `ReadField` called `VirtualQuery` (process address-space lock; measured ~60-100 µs inside the client) 4× per bullet per tick, ~8× per tick on the input path, and ~1 200× every 2 s in the move survey (the older 1-2 s hitch). The `ReadFast`/`ReadField` split, the O(n) survey, `chk=` as the zero-syscall assertion, and the named remaining costs |
| [INPUT-ACTUATION-SPEC.md](aot/INPUT-ACTUATION-SPEC.md) | what the client's movement law consumes, where the fields live, and the conditions under which a write survives |
| [AIM-AND-FIRE.md](aot/AIM-AND-FIRE.md) | **auto-aim on the AOT build without a code patch**: the client ships the aimbot and one float (`Player.AimAssist`, `+0x790`) is its cone — set it to 100 and `FindTarget` is a full circle; the derivation from `World.Update -> UpdateTarget -> FindTarget`, the attack actuator (`GameInput.Shooting`, `+0x178`) that keeps firing on an unfocused window, the settings route for `Prefs.enable_aimbot`, the log lines, and **the live acceptance of 2026-12-11** (10 distinct selected targets, `Attacking=1` on every world frame with `Shooting` cleared pre-write, 56 own hits) |
| [DIRECT-CALL.md](aot/DIRECT-CALL.md) | **how to find and call a client function without symbols** — the hardware watchpoint method, the measured 5.9.0 movement function (`0x45b350`) and input layout, and the keyboard-free/focus-free actuation that replaced `SendInput` |
| [WIRE-STATE-SPEC.md](aot/WIRE-STATE-SPEC.md) | what the wire actually carries, and what the client re-simulates from it — the boundary the dodge has to respect |

**Read this when:** you are picking up the current work. Start with
[HANDOFF-AGENT-HOOK-DEV.md §15](aot/HANDOFF-AGENT-HOOK-DEV.md), then the plan, then the run
guide for the spike you are on. If the task is "call a client function" — movement, a portal, a
menu action — read [DIRECT-CALL.md](aot/DIRECT-CALL.md): it is the method and the measured
addresses for the current build.

## `general/` — research and design

No build in the title, because these documents outlive one.

| document | what it is |
|---|---|
| [CLIENT-FINDINGS.md](general/CLIENT-FINDINGS.md) | the **evidence base**: the frame loop, the projectile model, the collision predicate, the damage arithmetic, the movement law, with `file:line` for every claim |
| [CLIENT-MAP.md](general/CLIENT-MAP.md) | the exhaustive reverse-engineering map of the 5.8.2 client — every field, every accessor, the candidate hook points, and ten ranked unknowns |
| [DODGE-ALGORITHM.md](general/DODGE-ALGORITHM.md) | what the dodge computes: the threat set, trajectory sampling, the solver, the temporal test, the intent ladder, the preventive escape |
| [SPIKE3.2-OFFLINE-SOLVER.md](general/SPIKE3.2-OFFLINE-SOLVER.md) | the offline solver spike: the design, the seven defects it found on the day it was written, the live sessions, and what is still open |
| [HANDOFF-DIRECTED-DODGE.md](general/HANDOFF-DIRECTED-DODGE.md) | the open dodge task: pathfind toward the direction the operator is walking instead of taking the wheel |
| [PLAN-AUTOFARM.md](general/PLAN-AUTOFARM.md) | the farmer: walk to the nearest enemy, the lobby state machine, the recorded route, the dungeon whitelist |
| [DUNGEON-SOLVER.md](general/DUNGEON-SOLVER.md), [PLAN-ENEMY-THREATS.md](general/PLAN-ENEMY-THREATS.md), [RESEARCH-PATHFINDING.md](general/RESEARCH-PATHFINDING.md) | the dungeon solver, enemies as stationary threats, and the path-planning research note |
| [AUTOAIM.md](general/AUTOAIM.md) | the auto-aim module: two modes, the client's own target selection, and what it does not prove |
| [TIMING.md](general/TIMING.md) | the measured client→server window: health cadence, RTT, the server tick, the largest invisible burst, the deadline table |
| [RISKS.md](general/RISKS.md) | the risk register: server validation, the damage the client never claims, GC and pooling hazards, and the non-goals |
| [HANDOFF-ROUTE-BRIDGE.md](general/HANDOFF-ROUTE-BRIDGE.md) | recording and replaying a farm route over the relay↔hook bridge |

---

## The two offline assets the docs lean on

### The 5.8.2 decompile — `hook/work/decomp`

The managed client decompiled to ~1,900 files (~72 MB): field layouts, the input and
movement code, the portal activation path, the scene graph and the packet DTOs. It is the
largest offline asset in the repository, and it is what every `file:line` citation in
`general/` and `jit/` points into.

> **It may not be on this machine.** `hook/work/` is **not committed** — it is scratch. No
> document should assume the decompile is present, and no build or test may depend on it.
> Either copy `hook/work/decomp` in with the session, or regenerate it from the 5.8.2
> install. When it is missing, the citations still name what to read and why; they just
> cannot be followed locally.

It is the **5.8.2** client, not the installed one. Treat offsets and RVAs from it as
hypotheses to be calibrated, and *semantics* — what a method does, which fields it reads,
the order it declares them — as a strong prior. The AOT metadata blob keeps the type graph,
so a shape can be checked against it before a single read is made
([NATIVE-MAP.md §N0.3](aot/NATIVE-MAP.md)).

### The legacy hook source — `hook/managed`

The managed hook and its pure-data decision code. Two of its parts are not historical even
though the build is: **`Drelay.Bootstrap/DodgeSolver.cs`, `DodgeSnapshot.cs` and
`TrajectorySampler.cs`** (≈420 KB of tuned, game-type-free decision code) and the
**`PathPlanner`/dungeon-solver/route-follower** family. They take plain data in and give a
decision out, so they survive the toolchain change unchanged and are the intended core of
the AOT build's decision host ([PLAN-NATIVE-HOOK.md §N5](aot/PLAN-NATIVE-HOOK.md)).

Use `hook/managed` as the **reference implementation** when writing the autododge and the
pathing for the native build — it is where the tuned behaviour lives, including the defects
that were found by measurement. Reuse the algorithms and the tests; do not reuse the
game-facing access layer (`FieldAccessor`, the IL-hash target table), which is dead.

---

## Conventions

- **A new document goes where its subject is, not where the last one went.** A claim about
  the client or a design belongs in `general/` even if it was found while working on a
  build.
- **State the build and the date in the header**, and re-date when a section is superseded.
  These documents are logs as much as specifications: the style is to keep the wrong reading
  and add the correction, so a reader learns the discriminator rather than the answer.
- **"Gate" is overloaded, and that caused real confusion.** Three different things wear the
  word:
  - **the JIT fingerprint gate** — `known-build.json` + `Fingerprint.ps1`: six methods by IL
    hash, fail-closed, mutation-tested. **Dead**, not to be revived.
  - **the AOT gates (Gate 1/2/3)** — go/no-go decisions in `aot/PLAN-NATIVE-HOOK.md` §5:
    mechanism, program, scope. "Gate 1" never means the fingerprint gate.
  - **the calibration gate (N6)** — the intended replacement: per-fact self-checks in
    `known-build-aot.json`, and `Test-NativeCalibration.ps1`. **Specified, not implemented**
    (the record says so itself, and the test does not exist).
  A document that says something "fails closed" should say *which* of the three it means.
- **Links are relative and checked.** If you move a document, fix every inbound link —
  including the ones in [`hook/README.md`](../../hook/README.md), `docs/bridge/`, and the
  code comments that cite `docs/hook/`.
