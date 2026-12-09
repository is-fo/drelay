# Input actuation spec — what to write, where, and when

**Scope.** Read-only analysis of the 5.8.2 decompiled client (`hook/work/decomp`, cited as
`path:line`) plus the decrypted constant pools (`hook/work/_pool_*.txt`). The installed client is
5.9.0 NativeAOT, so every address below is *shape*, not a constant; §6 is the discovery procedure.

**Bottom line.** Steer the character by writing three fields of the live `GameInput` object —
`MoveAngle.Radians` (float), `Moving` (bool), `MoveSpeed` (float) — once per **logic tick**, at a
point that precedes the movement integrator in program order. `MoveAngle` is an *input-frame*
angle; the integrator adds `-WorldRotation` itself (`World.cs:12692`). Nothing clamps the magnitude
client-side (walls are enforced by a swept tile test, `World.cs:13546`); the server is the final gate.

---

**Status 2026-12-09 — the 5.9.0 layout is measured now, and it is not this one.** The relative
layout in §1 did **not** transfer to the NativeAOT build; the live offsets were read out of the
movement integrator's own disassembly and are `MoveSpeed +0x170`, `Moving +0x17B`,
`MoveAngle +0x184` in `GameInput`, reached as `World+0x278 → GameScene+0x2D0 → GameInput`. The
write is delivered at the **integrator's entry** (a detour), which needs no key and no focus, and
the function can also be **called directly**; both are measured, with the method and the current
addresses in [DIRECT-CALL.md](DIRECT-CALL.md). Everything below stays as the 5.8.2 analysis and
as the procedure to re-derive the facts on a new build.

---

## 1. `GameInput` — field declaration order, types, offsets

`DarzasDominion.Darza.Game.UI/GameInput.cs:8-29` — the whole class, unobfuscated:

| # | Field | Type | Size | Source | Block offset (rel. to first `GameInput` field) |
|---|---|---|---|---|---|
| 1 | `Shooting` | `bool` | 1 | `GameInput.cs:10` | +0 |
| 2 | `AutoShooting` | `bool` | 1 | `:12` | +1 |
| 3 | `Moving` | `bool` | 1 | `:14` | **+2** |
| 4 | `Escape` | `bool` | 1 | `:16` | +3 |
| 5 | `Activate` | `bool` | 1 | `:18` | +4 |
| 6 | `ShowBags` | `bool` | 1 | `:20` | +5 |
| — | *padding* | | 2 | alignment | +6..+7 |
| 7 | `ShootAngle` | `Angle` (struct: 1 float) | 4 | `:22` | +8 |
| 8 | `MoveAngle` | `Angle` | 4 | `:24` | **+12** |
| 9 | `MoveSpeed` | `float` | 4 | `:26` | **+16** |

`Angle` is `public struct Angle { public float Radians; … }` with exactly one instance field
(`DarzaCore.Geometry/Angle.cs:18`), so **`MoveAngle`'s offset *is* `Angle.Radians`' offset** — one
4-byte write, not an assignment of a boxed struct. `DesktopInput` is a `GameInput` subclass and
adds no instance field that shifts these (its fields are its own tail:
`DarzasDominion.Darza.Game.UI.Desktop/DesktopInput.cs:45-141`).

**Absolute offsets: unknown, and must stay unknown.** `GameInput : Node` (`GameInput.cs:8`) and
`Node` has ~78 instance fields (`DarzasDominion.Nodes/Node.cs:81-231` and further down), so the
`GameInput` block starts after a base block of order **0x1F0–0x250** bytes. CoreCLR/NativeAOT
lay base fields first and then derived fields in metadata order (no reordering), so the *relative*
layout above is solid **in the 5.8.2 decompile** — on 5.9.0 a one-pass scan for exactly that
triple found no input object (`known-build-aot.json`'s `derived.input_struct.trap`), so treat it
as a hypothesis confirmed by write, not by layout — while the absolute `MoveAngle` address is
roughly `object + 0x200…0x270` — order-of-magnitude only. **UNKNOWN — verify at runtime (§6).**
(What did identify the field on 5.9.0 was the behavioural test: W→A→S moves a candidate by exactly
±π/2 each time. The layout triple is a filter, not the answer.)

---

## 2. `DesktopInput.Update` — the only legitimate writer

`DesktopInput.cs:307-821`. Control flow, in order:

1. `:309` `base.Update(time)` (Node bookkeeping).
2. `:312` clears the controller-aim flag `hehe_…_F41D`.
3. **Focus gate — OS window focus.** `:313 if (!base.Scene.WindowFocused || 1 == 0)` →
   `:315-319` set the touch/aim flag `hehe_…_F418`, `Shooting`, `AutoShooting`, `Moving` **all false**,
   call `hehe_…F5B7()` (hide aim marker) and `return`.
   **`MoveAngle` and `MoveSpeed` are *not* cleared here** — they keep the last value.
4. `:322-341` mouse position, controller right-stick aim, `hehe_…F41D`/`F41B`.
5. **Menu gate — UI focus lock / menu.** `:343 if (!base.Scene.Focused || 1 == 0)` → gameplay block
   `:345-791`; the `else` at `:793-796` runs when a node holds focus: if any of the four movement
   options is `Down(...)` (freshly pressed) it sets `Moving = false`. So while a text field/menu owns
   focus, the poll *only ever clears* `Moving`.
6. `:345` a third poll gate, `!OptionsMenu.Opened`; `:347-359` camera rotation (`ForceAngle == -1f`, float
   pool `[39]`; `WorldRotation ± π·dt·sensitivity`, pool `[6] = 3.1415927`).
7. **Movement gate — `Player.CanMove`** (`:360`). Static bool (`Player.cs:1521`), recomputed from the
   cutscene state (`Player.cs:1621-1698`, `:1736`, `:1807`). If false → `:401-404` `Moving = false`.
8. `:362-378` four direction keys summed into an `IntPoint` (each `InputOption.Held(base.Scene)`).
9. `:379` `Moving = (intPoint.X != 0) || ((uint)intPoint.Y > 0)` — i.e. "any non-zero axis".
10. `:380-383` **only if `Moving`**: `MoveAngle = new Angle(intPoint)`, then
    `MoveSpeed = Crouch.Held(scene) ? Prefs.crouch_speed : 1.0f`.
    `InputOptions.Crouch = 35` (`DarzasDominion.Data/InputOptions.cs:40`), loaded from int pool
    `hehe(162) = 35` (`DesktopInput.cs:252`, `_pool_ints.txt`).
11. `:385-399` controller left stick **overrides** both: `MoveAngle = new Angle(GamePoint(stick))`,
    `MoveSpeed = min(|stick|, 1.0f)`.
12. `:405-411` `Escape`, `ShowBags`; `:650` `Activate`; `:797-803` `Shooting`/`AutoShooting` and
    `ShootAngle` (only when aim input is active).

**When is `MoveSpeed` set?** `MoveSpeed = hehe(2)` and `hehe(2)` is the float pool's `1.0`
(`_pool_floats.txt`, entry `2=1.0`), corroborated independently by
`GamePoint.Normalized`, which divides by it (`DarzaCore.Geometry/GamePoint.cs:30`), and by the
controller clamp to it (`DesktopInput.cs:393-396`). So **normal keyboard move speed = 1.0f**, and
crouch swaps in `Prefs.crouch_speed`. Because `MoveSpeed` is only ever written *while moving*,
its initial value is `0.0f`: **a `Moving = true` write that omits `MoveSpeed` produces a
full-speed-looking walk with zero displacement.** Always write both.

**`Scene.GetKeyHeld`** (`Scene.cs:2002-2009`) is `current.IsKeyDown(k) && previous.IsKeyDown(k)`,
where `current`/`previous` are the `KeyboardState` snapshots refreshed each frame
(`Scene.cs:748`, `:768`, and `:821 previous = current`). Consequence: **a key is only "held" from
its second frame onward** — relevant to the scan procedure and to why a 1-frame synthetic keypress
does nothing. `InputOption.Held/Down/Up` add a secondary binding: `Data` then `Data2`
(`DarzasDominion.Data/InputOption.cs:289-370`), i.e. a player rebind or a mouse binding changes
which physical key works.

**Angle values for W/A/S/D.** `new Angle(IntPoint)` goes through the implicit `IntPoint → GamePoint`
conversion (`GamePoint.cs:263`) into `Angle(GamePoint)`: `Normalize((float)Math.Atan2(Y, X))`
(`Angle.cs:58-61`). `Normalize` (`Angle.cs:73-90`) subtracts the upper bound **only above 2π** and
**adds 2π while below 0** — float pool `[40] = 6.2831855`, `[5] = 0.0` — so the canonical range is
**[0, 2π)**, not (−π, π]. Keys map to `InputOptions` 0/1/2/3 = `WalkUp/WalkDown/WalkLeft/WalkRight`
(`InputOptions.cs:5-8`) via int pool `hehe(0)=0, hehe(1)=1, hehe(5)=2, hehe(6)=3`
(`DesktopInput.cs:256-257, 280`; `_pool_ints.txt`):

| Key | `IntPoint` | `atan2(Y,X)` | **stored `Angle.Radians`** | bits |
|---|---|---|---|---|
| W | (0, 1) | +π/2 | **1.5707964** | `3F C9 0F DB` |
| D | (1, 0) | 0 | **0.0** | `00 00 00 00` |
| S | (0, −1) | −π/2 | **4.7123890** (= 3π/2 — *not* −1.5707964) | `E4 CB 96 40` |
| A | (−1, 0) | +π | **3.1415927** | `DB 0F 49 40` |
| W+D | (1, 1) | π/4 | 0.7853982 | `DB 0F 49 3F` |

The `[0, 2π)` wrap is independently confirmed by the project's own instrumentation: "the client's
`MoveAngle` setter normalises to `[0, 2π)`" (`docs/general/SPIKE3.2-OFFLINE-SOLVER.md:1881-1882`).
**This is the single most likely way to get the scan wrong** (see §6).

---

## 3. Where movement consumes the fields, and the frame order

The integrator is `private void World.hehe_EB2C_E5A5_EE82_E9C5_EF68(float logicDt, float frameDt)`
(`World.cs:12666`; pinned as `movementIntegrator`, IL size 2574, token `0x06002961` — that is the
**5.8.2 JIT-build pin** in `hook/managed/Drelay.Bootstrap/GeneratedBuildTable.cs:74`, generated
from `known-build.json`; nothing hashes IL in the AOT build, so the pin names what to look for,
not an identity check — [PLAN-NATIVE-HOOK.md](PLAN-NATIVE-HOOK.md) §2, §3.3). Body:

```
World.cs:12673  dead / health<=0 / spirit-transfer  -> Moving=false, Shooting=false, AutoShooting=false, zero move vector
World.cs:12683  Player.KnockedUp                    -> knock-up branch
World.cs:12687  else if (GameInput.Moving || Player.Sliding() || Player.MovingTowards)
World.cs:12689    num       = HasEffect(160) ? -π/2 : 0            // float pool [278]=-1.5707964, [5]=0
World.cs:12690    moving    = GameInput.Moving
World.cs:12691    moveSpeed = GameInput.MoveSpeed
World.cs:12692    angle     = moving ? GameInput.MoveAngle.AddRadians(-WorldRotation + num) : slide angle
World.cs:12697    num3      = PlayerFunctions.TilesPerSecond(tile, SPD, slow, speedy, …) * tileSpeed
World.cs:12710    delta     = angle.Position * num3 * dt * moveSpeed     // angle.Position = (cos, sin)
World.cs:12714    vector    = Player.GetMoveVector(delta, moving, dt)
World.cs:12756    vector2   = swept-move clamp against the tile grid
World.cs:12780    Player.Position = vector2
World.cs:12783    Player.TPS.Add(|Δ|, 1.0f)        // measured tiles-per-second
```

**Client-side validation.** No speed clamp exists anywhere on this path: `MoveSpeed` is a bare
multiplier at `:12710` (see `SteeringPilot.cs:966-976`, which relies on exactly that). Walls *are*
enforced: `hehe_…EF73` (`World.cs:13546-13623`) subdivides the step into `ceil(len / 0.25)` pieces
(float pool `[16]=0.25`) and walks them, testing the player AABB's four corners through
`hehe_…EF74` (`World.cs:13625-…`) with axis-separated sliding (full step → X-only → Y-only), so the
client stops at walls but will happily accept an absurd `MoveSpeed` and leave it to the server.

**Frame order.** `DarzaWindow.cs:1836-1843`: `CurrentScene.PreUpdate()` → `CurrentScene.UpdateScene(Time)`
→ `CurrentScene.LateUpdate()`. Inside `Scene.UpdateScene` (`Scene.cs:830-1079`):

| # | Step | Where |
|---|---|---|
| a | scene bookkeeping, controller tick, mouse/touch dispatch, hover | `Scene.cs:830-1004` |
| b | `Update(time)` → `Node.Update` → children | `Scene.cs:1005`; `Node.cs:2347-2355` |
| b1 | `BaseNode.Update` → **`World.Update`** (World added itself to `BaseNode`) | `World.cs:5372`, `:5342`, `:9473` |
| b2 | **integrator reads `GameInput`** (only if a logic tick occurred) | `World.cs:9565-9567` |
| c | `UI.Update(time)` → child `GameInput` node → **`DesktopInput.Update` writes `GameInput`** | `Scene.cs:1029`; `GameScene.cs:412`; `DesktopInput.cs:307` |

Keyboard state is snapshotted earlier still, in `PreUpdate` (`Scene.cs:748, 768, 821`), and focus in
`Scene.cs:674-703`.

**Answer to "is my write overwritten before the read?"** — the poll runs **after** the integrator in
every frame, so:

* a write placed anywhere in `[PreUpdate … the integrator call]` of frame *N* **is** read by frame
  *N*'s integrator and is *not* clobbered before that read;
* a write placed **between the integrator (`World.cs:9567`) and the poll (`Scene.cs:1029`)** of the
  same frame — e.g. in `World.LateUpdate` or in a thread that happens to run there — **is
  clobbered** and lost;
* a write placed after the poll (LateUpdate, draw, next `PreUpdate`) survives to the next tick;
* **either way the poll re-writes `Moving` every frame while `CanMove` is true** (and `MoveAngle`/
  `MoveSpeed` whenever a key is held), so **the write must be re-issued every logic tick**. Writing
  `MoveAngle` once and expecting it to persist is exactly the bug documented at
  `SteeringPilot.cs:990-993`.
* The integrator only runs when `time.LogicElapsedSec > 0` (`World.cs:9565`) — i.e. on logic ticks,
  `ClientTime.LogicElapsedSec`/`LogicTotal` (`DarzasDominion.Graphics/ClientTime.cs:15-17`), not on
  every render frame. The placement proven **in the managed hook** is inside the integrator's own
  replacement, immediately before the original runs (`SteeringPilot.cs:953-960`, `:979-986`;
  `docs/hook/jit/PHASE3-HANDOFF.md:349`) — JIT-build evidence: no AOT run has yet written
  `MoveAngle` from an integrator detour, so the native equivalent is unproven.

Other readers of `Moving` (side effects of steering): an in-progress nexus cast is **cancelled** by
`Moving` (`World.cs:13043-13046`), and death/exit clear it (`World.cs:7912`, `:8043`). `Shooting`
is read a few lines later at `World.cs:12805`, `ShootAngle` at `:12815`, `Escape` at `:12838`.

---

## 4. Object graph and discovery anchors

```
DarzaWindow.CurrentScene            static Scene          DarzaWindow.cs:448
   └─ (is) GameScene                                     GameScene.cs:337
        ├─ GameScene.GameInput      instance GameInput     GameScene.cs:307, assigned :362/:368
        │     └─ Node child of Scene.UI                     GameScene.cs:412  (UI.Update → Update)
        ├─ GameScene.hehe_…E942     private World           GameScene.cs:319,353
        └─ World.Shared             static World            World.cs:4216
              └─ World.GameScene    public readonly         World.cs:4306
                    └─ .GameInput   → same object as above
```

`GameInput` is instantiated **once per GameScene** in `GameScene.Begin`
(`GameScene.cs:359-369`: `DesktopInput` on desktop, `MobileInput` on mobile) and hooks itself into
`Scene.UI` (`:412`). `Node.Scene` is a private field on `Node` (`Node.cs:121`), so a `GameInput`
pointer also leaks back to `Scene` and thence to `World`.

**Candidate anchors, best first:**

1. **The integrator's `this` (recommended).** Detour `World.hehe_EB2C_E5A5_EE82_E9C5_EF68`
   (`World.cs:12666`) — already the pinned `movementIntegrator` target. Its first argument is the
   `World*`, so per logic tick you hold the exact object the read will come from. From there:
   `World + off(GameScene) → GameScene + off(GameInput) → GameInput`. Two one-time offset
   discoveries (validated once, cached per build) and zero heuristics thereafter. No static address
   needed, no scan, no false positives. This is also where the write belongs (§3).
2. **`World.Shared`** (`World.cs:4216`) — a static whose value is a GC-heap `World`. Requires
   locating the static field's slot (AOT: per-module statics region), which is build-specific.
   `World.GameScene` is `readonly` and set in the constructor (`World.cs:4306`, `:5356`).
3. **`DarzaWindow.CurrentScene`** (`DarzaWindow.cs:448`) — static `Scene`, cast to `GameScene`.
   One hop shorter than (2) but statics are equally awkward in AOT.
4. **`ClientTime.Time`** (`ClientTime.cs:5`) — a static, but it carries no pointer to the world;
   only useful as a timing source.

In the managed-injection path this project already resolves the graph by plain reflection —
`sceneField.FieldType.GetField("GameInput")` then `.GetField("MoveAngle")` then `Angle.Radians`
(`TraceRecorder.cs:296-350`; `SteeringPilot.cs:369-425`), which is why §6's scan is only needed for
the metadata-free path.

---

## 5. Focus gating, and whether a direct write bypasses it

Two distinct gates, both inside `DesktopInput.Update`:

| Gate | Predicate | Effect on a *polled* frame |
|---|---|---|
| OS window focus | `base.Scene.WindowFocused` (`Scene.cs:168`) ← `hehe_…E911`, set in `Scene.PreUpdate` from `DarzaWindow.Broker?.IsGameWindowFocused() ?? DarzaWindow.Game.IsActive` (`Scene.cs:674-703`) | `DesktopInput.cs:313-320`: `Shooting`, `AutoShooting`, `Moving` forced **false**, return. `MoveAngle`/`MoveSpeed` untouched. |
| UI focus lock / text field | `base.Scene.Focused` (`Scene.cs:156-166` = focused node ≠ null or focus-lock counter > 0, `:172-180`) | gameplay block skipped; `:793-796` clears `Moving` on a fresh movement-key press. |
| (extra) | `OptionsMenu.Opened`, `Player.CanMove` | block skipped / `Moving=false` (`:345`, `:360`, `:401-404`). |

Focus is *dropped* after 510 ms of the window being unfocused (`Scene.cs:676-703`, during which
`ResetInputState()` runs, `:689`) and hover/touch dispatch is skipped while `hehe_…E911` is false
(`Scene.cs:911`). The `[Focus] … input gated / input left enabled` lines quoted in
`docs/aot/HANDOFF-AGENT-HOOK-DEV.md:183-188, 279` are emitted **outside the game** (they name the
foreground *pid/hwnd* of other processes, which the client cannot observe); that tag's string lives
in the encrypted string pool, so no code site can be cited, and the authoritative predicate is
`Scene.cs:674` above.

**Yes — a direct memory write bypasses the focus gate completely.** Focus is only ever consulted by
the *poll* (§2 gates 1–2) and by input-dispatch/hover code; the movement integrator never looks at
`Scene.Focused`, `WindowFocused`, `OptionsMenu.Opened` or even `Player.CanMove` — it branches solely
on `Player`/`PlayerDead`/`Player.Health`/`KnockedUp` and then on `GameInput.Moving`
(`World.cs:12673-12687`). So an unfocused client keeps walking on a written `Moving = true`, which
is precisely the behaviour the project already exploits for firing (`FireControl`,
`docs/general/PLAN-AUTOFARM.md:148-172`). Two consequences to respect:

* the write **must** be re-issued every logic tick, because the unfocused poll zeroes `Moving`
  every frame (harmless, it happens after the read — but it means a write issued once is gone);
* since the integrator ignores `Player.CanMove`, an actuator can move during a cutscene or while
  dead-ish states are being set. **Replicate the gate yourself** (skip the write when
  `Player.CanMove` is false, or when `Player.InCutscene`), or you will move when the client
  deliberately would not — the one behaviour a human never produces, and therefore the one most
  likely to be flagged.

---

## 6. Dynamic discovery procedure (AOT, injected DLL, no metadata)

### 6.1 Preferred: object-first via the integrator detour

1. Resolve the integrator dynamically (signature scan — the Phase 0 IL-hash table is *not*
   usable here: there is no IL to hash, and §3.3 of the plan replaces that gate with per-run
   calibration; `GeneratedBuildTable.cs:68-76` holds the 5.8.2 identity — `World`, 2574-byte IL,
   hashed — only as a description of what to look for).
2. Detour it. On entry, `rcx` = `World*` (x64 instance method). Cache it; it is stable for the
   life of the world.
3. One-time differential offset discovery for `World.GameScene` (`World.cs:4306`) and
   `GameScene.GameInput` (`GameScene.cs:307`): scan the object's own field words (first ~0x600 bytes
   of `World`, then of `GameScene`) for a heap pointer whose target satisfies the §1 layout test —
   on a W-held frame exactly one field of `GameScene` points to an object containing `1.5707964f`,
   and on a D-held frame that same object contains `0.0f`.
4. Within the `GameInput` object, don't scan: **test the known relative layout** (§1) —
   `MoveAngle` at `base+12`, `Moving` at `base+2`, `MoveSpeed` at `base+16`, with the base being
   8-aligned. Because the base is unknown but the *relative* layout is fixed, the test is:
   there exists `B` such that `[B+12]` is an angle, `[B+16] == 1.0f`, `[B+2] ∈ {0,1}` and
   `[B+2]` tracks key-held. One frame of W plus one idle frame validates the whole triple.

### 6.2 Fallback: blind differential scan over committed heap

Only if the detour path is unavailable. Procedure (all while the window is **focused**, no crouch,
no menus, no controller):

1. Drive the **real keyboard** (synthetic `SendInput` is fine); note the 2-frame rule
   (`Scene.cs:2002-2009`): **hold each key for ≥ 3 frames, sample on the 3rd.**
2. Snapshot the heap (writable, committed, private, non-image; filter by allocation granularity)
   and keep only 4-byte-aligned addresses whose float value is within `1e-5` of **1.5707964**.
3. Hold **D** (release W first, wait 3 frames, sample): intersect with addresses now equal to
   **0.0**.
4. Hold **S**: intersect with **4.712389** (3π/2). If you instead intersect with −1.5707964 you
   will get an empty set — that value is never stored, because `Normalize` maps into `[0, 2π)`
   (`Angle.cs:73-90`).
5. Hold **A**: intersect with **3.1415927**. Then hold **W+D** as a fifth test: **0.7853982**.
6. The surviving set should be tiny (ideally 1). Validate each survivor address `P`:
   * `[P+4] ≈ 1.0f` (`MoveSpeed`) — this alone kills most angular-array hits;
   * `[P-10] == 1` while a key is held **and `0` within 1 frame of releasing all keys** (`Moving`);
   * `[P-12 .. P-7]` are the six bools (`Shooting`, `AutoShooting`, `Moving`, `Escape`, `Activate`,
     `ShowBags`) — `Escape`/`Activate` should be 0 unless pressed;
   * `(P-12) % 8 == 0` (object base alignment);
   * `[P-4]` (`ShootAngle`) is an angle in `[0, 2π)` or 0 — press the mouse and watch it change;
   * press **Crouch**: `[P+4]` becomes `Prefs.crouch_speed` (defaults differ from 1.0) and returns
     to `1.0` on release — a decisive confirmation that `[P+4]` really is `MoveSpeed`.
7. Cache `P` (and the two offsets from §6.1) for the session; re-derive per process.

**Pitfalls, in the order they bite:**

* **The S value.** Expecting −π/2 makes step 4 fail. Expected set is `{π/2, 0, 3π/2, π}` for
  `{W, D, S, A}` — *in the client's stored order*, not `atan2`'s raw output.
* **`MoveAngle` holds its last value when idle** — it is assigned only inside `if (Moving)`
  (`DesktopInput.cs:380-383`), so an idle player keeps e.g. 1.5707964f forever. Sample *while the key
  is held*; and because the poll runs after the read (§3) a sample can be one frame stale, so wait
  ≥ 2 frames after changing keys before asserting equality.
* **Many objects hold π/2, 0, and π** — projectile headings, `Angle.Random` results, array
  elements, `MathF` constants in static data. This is why the sequence must be an **intersection
  over four different values in four different frames** at the *same* address, plus the
  `MoveSpeed == 1.0f` neighbour test. Never accept a single-value hit.
* **`CanMove` false ⇒ no write at all.** During cutscenes, menus-adjacent states, or just after a
  death the poll takes the `:401` branch; the scan then churns. Confirm `Player.CanMove` is true
  (or that the character actually walks when you press W by hand) before each capture.
* **Unfocused window ⇒ `Moving` never true** (`DesktopInput.cs:313-320`), and `MoveAngle` freezes.
  Run the scan focused; the *write* test in §6.3 may then be run unfocused deliberately.
* **Rebinds and controller.** `InputOption.Held` honours `Data2` and mouse bindings
  (`InputOption.cs:298-370`); with a controller connected the left stick overrides `MoveAngle` and
  `MoveSpeed` every frame (`DesktopInput.cs:385-399`). Disconnect or leave the stick centred.
* **Two `GameInput` objects** if a previous `GameScene` is still unreclaimed: require the
  `Moving`↔key lockstep on the *same* address across all four steps.
* **Do not write 8 bytes at `MoveAngle`** — that is `MoveAngle` (4) + `MoveSpeed` (4); writing a
  `double` or a 64-bit angle clobbers the speed multiplier to a garbage float.
* Old/other processes: match the pid to the game window; `DarzaWindow.CurrentScene` is per process.

### 6.3 Validation criteria for the write

1. **Read-back:** write `P`, read `[P]` next tick — must be exactly the value written (the field
   is a plain float; the client overwrites it only through the poll). This is the receipt the
   project already has for 1951 frames ("the value read back from `MoveAngle` equalled the value
   written", `docs/jit/IMPLEMENTATION-PLAN.md:455-459`, `PHASE3-HANDOFF.md:105-108`).
2. **Displacement direction:** over the next logic tick, `Player.Position` moves by
   `≈ TilesPerSecond(…) · dt · MoveSpeed` in the direction `MoveAngle − WorldRotation`
   (`World.cs:12692`, `:12710`) — i.e. `MoveAngle` alone if `WorldRotation == 0`, which it is
   unless the operator rotated the camera (`DesktopInput.cs:347-359`) and was 0.0° on every logged
   frame of the project's run (`PHASE3-HANDOFF.md:262-266`).
3. **Wire witness:** the client emits its own `GmMove` built from `Player.GamePoint`
   (`World.cs:9969-9993`), so the outbound position stream must show the same heading *without any
   packet authored by the hook* — the whole reason this mechanism ranks first
   (`docs/jit/IMPLEMENTATION-PLAN.md:533`).
4. **No kick:** the relay observes no `GmKicked` (id 185) with a movement reason, and the session
   does not disconnect. That witness is explicitly still outstanding in
   `docs/jit/IMPLEMENTATION-PLAN.md:459-462`; treat "no kick observed" as *absence of evidence*
   until a relay log is attached to a run.
5. **Negative control:** with the write disabled, the same frames must show no displacement from
   the hook (the operator's own input aside).

---

## 7. Uncertainty ledger

| Claim | Confidence | Basis |
|---|---|---|
| Field declaration order and relative offsets (+0…+16) | medium | `GameInput.cs:10-26`, `Angle.cs:18`; base-first layout is CLR rule — but 5.9.0's behavioural scan did not confirm the triple, so derive `Moving`/`MoveSpeed` by write-verify beside the discovered `MoveAngle` copies |
| Absolute offset of `MoveAngle` | **low** (≈0x200–0x270) | `Node` has ~78 instance fields; no layout dump for 5.9.0 — measure |
| `MoveSpeed` normal value `1.0f` | high | float pool `2=1.0`; `GamePoint.cs:30`; controller clamp `DesktopInput.cs:393` |
| W/D/S/A stored radians `{π/2, 0, 3π/2, π}` | high | `Angle.cs:58-90` + pool `5=0.0`, `40=6.2831855`; matches `SPIKE3.2…:1881` |
| Poll runs after the integrator; write must be per-tick | high | `Scene.cs:1005` vs `:1029`; `World.cs:9567` |
| Integrator ignores focus and `Player.CanMove` | high | `World.cs:12673-12687` has no such test |
| No client-side speed clamp | high | `World.cs:12710`; wall-only clamp `World.cs:13546-13623` |
| `[Focus]` tag is not game-emitted | medium | no grep hit in the decompiled tree or hook sources; text in `HANDOFF-AGENT-HOOK-DEV.md` names foreign pids |
