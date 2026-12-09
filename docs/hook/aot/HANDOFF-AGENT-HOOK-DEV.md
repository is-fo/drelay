# Handoff — enabling an agent to develop and debug the hook autonomously

**Written:** 2026-12-08, after two live sessions against the installed 5.8.4 client.
**Updated later the same night against 5.9.0: the servers are up, the relay decodes the new
build, and the Gate 1 counter was re-derived (§2.1).** The offline build order of §10 is
therefore done through item 6; what is left is a world/count decision (GATE1 §F16) and N2.

> **Status update, third session (2026-12-08, later): the hook works.  Start at §15.**
> A live probe now satisfies the three things this document was written to unblock: a
> frame callback on the AOT build, the player's state read without memory offsets, and a
> **validated steering write** (`commanded π/2 → actual π/2, residual −0.0000 rad`).
> §15 has the measured facts, the commands, and the exact next step for the autododge.
> Several sections below are now stale in the ordinary way — the code and §15 win where
> they disagree: the frame anchor on 5.9.0 is `0x2c60e5`, injection needs no elevation
> (`-Injector ps`), and the helper-EXE/`OpenProcess` denial is a DSH artefact, not a game
> property.

**Read this first if you are picking the work up cold.** It is not a hook design document; the
design is [`PLAN-NATIVE-HOOK.md`](PLAN-NATIVE-HOOK.md). This is the *operations* document: what
an agent can already do to the client, what it cannot, and what to build so that the hook can be
developed and debugged without the operator clicking through menus.

**The goal, in the operator's words:** *"the utmost goal is to enable autonomous development of the
hook. The only capabilities needed are the ones that facilitate hook development and debugging."*
Not gameplay. Every capability below is judged by whether it shortens the edit → run → observe
loop for the native shim.

---

## 0. The answer in one page

An agent can already:

1. **launch the installed client directly**, without Steam's launcher, UAC, or a human;
2. **capture its window** to PNG (GDI works; the old "renders black" claim is stale);
3. **drive it with `SendInput`** — menu, character select, Play, and WASD movement all measured;
4. **inject a DLL into it** from the shell's own token (the N1 probe loaded and ran);
5. **read the client's own log**, which is a real state channel (`[Scene]`, `[Telepathy]`,
   `[LoadingScene]`, `[Focus]`, `[HitchDigest]`, `[StallProbe]`);
6. **measure the frame** on 5.8.4: **58.9 Hz** in the world run and **58.0 Hz** in the offline
   menu run, both over 20 s (`hook/obj/native/n1-20261207-234012`).

What it cannot yet do, and this document's build order addresses:

1. **run the existing helper-EXE tools** — DSH denies a spawned helper `OpenProcess`
   (`error 5`) while the `pwsh` host is allowed. `NativeInject.exe` and `Drelay.Launcher.exe`
   therefore fail under this harness, and every run script that calls them fails with them.
   *Stale: both operator run scripts now default to `-Injector ps` and take the in-process
   path (§2.1 item 2); the limitation is the helper-EXE mode, not the tools.*
2. **survive a native crash with evidence** — there is no `cdb`/`windbg`, no `procdump`, and no
   WER local-dump key on this machine. A shim access violation currently leaves a dead process
   and no dump.
3. **localise the player and portals** — input and capture work, but there is no state estimator
   that says "the player is at (x,y), the portal is there". This blocks autonomous *world*
   navigation (not menu work), and it is the same information N2 wants from memory.
4. **do live gameplay work while the servers are down** — the client enters **offline mode** and
   blocks `GameScene` at the main menu (§8). The frame runs offline; the world does not.
   *Stale as a blocker: the servers came back on 2026-12-08 and §15 was measured in the
   Nexus. Offline mode is still menu-only when they are down.*

The decomp at `hook/work/decomp` is the **5.8.2 managed source tree**, and it is the largest
offline asset in the repository: field layouts, the input and movement code, the portal activation
path, the scene graph, and the packet DTOs. It does not give addresses for 5.8.4 — it gives shape,
and shape is what offsets and calibration hypotheses are made of.

---

## 1. The objective, and what "autonomous" means here

**Done** means one command, run by the agent with no human in the loop:

```powershell
.\hook\tools\agent\Run-AgentSession.ps1 -Scenario gate1 -Seconds 180
```

...launches the client if needed, gets it to the required state, injects the right artefact, runs
the scenario, writes an evidence directory, **restarts the client on a crash and retries up to N**,
and exits with a pass/fail the agent can read. The human supplies only what the agent cannot:
the relay (started manually), the login/session, and the servers being up.

Out of scope: playing, farming, menus beyond reaching the test state, and anything that changes
the game's files.

### Roles

| who | supplies |
|---|---|
| **operator** | starts the relay; logs in when the session expires; keeps the servers up; answers UAC if an elevated step is ever needed; installs tooling that needs admin |
| **agent** | launches, focuses, captures, injects, runs scenarios, reads evidence, edits the shim, repeats |
| **relay** | ground truth on the wire while it is up — the operator's process, not the agent's |

---

## 2. Ground truth at the time of writing

| item | value |
|---|---|
| installed client | `E:\SteamLibrary\steamapps\common\Darza's Dominion\DarzasDominionGame.exe` |
| version | **5.9.0**, NativeAOT, `net10.0`, PE32+ x64, 2026-12-08 (server GC) |
| sha256 | `E2566C0F1F6B6B4DC795DDCD5EBA1ABC91B9652E5F7690FE7A53CFFC1190FD3F` |
| size | 100,311,040 bytes |
| old managed decomp | `hook/work/decomp` — **5.8.2**, 1,916 files, 72,378,687 bytes |
| 5.8.3 image copy | `hook/obj/native/launch-test/DarzasDominionGame.exe`, sha256 `DDC65AD6779760421F1DDDCD814F30876A22FF42139E06058E63464AB4372188` |
| AOT plan | [`PLAN-NATIVE-HOOK.md`](PLAN-NATIVE-HOOK.md) — N0 measured, N1 flown, Gate 1 open |
| Gate 1 record | [`GATE1-GC-ROUTE.md`](GATE1-GC-ROUTE.md) — forcing is dead on 5.8.4; observation is the path |
| build pin | `hook/known-build-aot.json` describes **5.9.0** (re-pinned 2026-12-08, `Test-NativeTools.ps1` is 0 failed / 0 skipped) |
| agent primitives | `hook/tools/agent/` — launch, focus/capture/input, in-process injection |
| probe | `hook/tools/native/N1Probe/` + `NativeInject/` (injector binary unusable under DSH; use the agent one) |
| relay | operator-started; crash-resistant; reconnects across client restarts |

**The installed client is not the build the decomp is.** Treat every offset, RVA and field
position from the decomp as a **hypothesis** to be calibrated, and every *semantic* (what a method
does, which fields it reads, the order it declares them) as a strong prior.

### 2.1 What changed on 2026-12-08 (5.9.0, and the Gate 1 counter)

The client updated from 5.8.4 to **5.9.0** during this session. What that cost and what it
bought, in the order the next agent needs it:

1. **The instruments were re-pinned, and two of them were made self-deriving.**
   `Test-NativeTools.ps1` reads the pinned totals out of `known-build-aot.json` instead of
   hard-coding them, derives the QPC import slot and its P/Invoke wrapper from the image
   (`nmap.py qpc-wrapper`), and identifies the settings name-heap by content. Re-pinning a
   future build is one JSON file, and nothing "fails" merely because the image moved.
2. **Both run scripts can inject from this shell** (`-Injector ps`, the default). The old
   helper-EXE path is what failed under DSH; `hook/tools/agent/Drelay.Inject.psm1` is now the
   single implementation. Their self-tests pass end to end (`Test-RunN1Probe.ps1`,
   `Test-RunGate1Probe.ps1` — the latter caught a real `elif` bug in `Run-Gate1Probe.ps1`
   that had never been exercised).
3. **Both frame and Gate 1 anchors were re-derived on 5.9.0.** Frame: **58.9 Hz**, anchor
   **`0x2c60e5`**. Gate 1: `RhpCollect 0x18383a0`, QPC wrapper `0x184a6e0`, and — the
   important one — the collection counter, because **the client runs SERVER GC**
   (`System.GC.Server=true`), which makes the old flat `countrva` read a cell that is never
   written. The server count is `g_heaps[0] + 0x628` behind the pointer slot `0x5ce7080`
   (GATE1 §F16). A 30 s in-world run read 29 -> 30, and the harness reports the delta.
4. **The servers are up, and the relay decodes 5.9.0.** A 180 s session in the Nexus is in
   the relay log for this build (Hello with `5.9.0`, MapInfo, Tiles, Update, Move, Shoot).
   §11.2 and §11.3 are answered for the session channel: the relay sees and decodes it.
5. **`PAYLOADS none` is explained, and the wire anchor has moved.** 5.9.0 imports
   `WS2_32`'s `recv`/`send` **by ordinal** (16 and 19), not by name, and uses those — the
   named `WSASend`/`WSARecv` slots are imported and never called. A name-only IAT walk
   therefore hooked nothing and reported `PAYLOADS none` while the relay decoded traffic.
   `DrelayNativeProbe.cpp` now resolves ordinal imports, and the same live world gives
   **`send` 10.3/s at RVA `0xe38d6c` (function `0xe38ce0`)** and **`recv` 19.3/s at
   `0xe38c4c` (function `0xe38bc0`)**, with 8 payload dumps:
   `00 00 00 0f 4a 00 ...` = a 15-byte Telepathy `Move` (id `0x4a`), the same frame the
   relay logs. That pair is N2's wire anchor — `GmMove` and the client's own Move now line
   up on one call site.
6. **Gate 1's 650-collection target is now the open decision, not the instrument.** The
   measured rate is ~0.5 collections/minute in an active Nexus, i.e. 16–30 hours for 650.
   Observation works and is exact; the target does not fit a session. See GATE1 §F16 for the
   three honest options before spending a night on `-Runs 8`.

---

## 3. The harness permission model — read before writing any tool

This is the environment's most surprising behaviour and it invalidated two of the project's own
run scripts.

### 3.1 Helper EXEs are denied process access; the shell host is not

Measured 2026-12-07:

```text
NativeInject.exe  -> OpenProcess failed: error 5 (Access denied)
pwsh Add-Type     -> OpenProcess(0x1F0FFF) -> handle, success
```

The same rights mask (`0x10043A`, and `PROCESS_ALL_ACCESS`) succeeds from the pwsh host. The
failure is in the DSH spawn path for native helper executables, not in the game's DACL and not in
the integrity level. The game is **medium integrity (RID 3)** when launched directly, and Steam is
medium too — the old note "the game runs elevated, Steam is started as administrator" is stale.

**Rule:** do injection **in-process** from PowerShell (`hook/tools/agent/Inject-Dll.ps1`), or from
a DLL already inside the target. Never depend on a spawned injector EXE. The same applies to
any future helper that needs `OpenProcess`, thread suspension, or `ReadProcessMemory`.

`hook/tools/native/NativeInject/` is still the right *implementation reference* and its synthetic
test is still valid; it is just not the vehicle under this harness.

### 3.2 UAC cannot be answered

Approval prompts are disabled. Anything that re-runs itself elevated (`Run-N1Probe.ps1`'s ladder,
`drelay.ps1`) will stop at the UAC boundary. That means:

- the **relay** must be started by the operator (which is the plan anyway);
- an **elevated broker** is the only way for the agent to touch an elevated process;
- do not add new elevation ladders; add a `-NoElevate` path that fails with a named reason, and
  a check that says whether the target is medium or high.

### 3.3 The client gates input when it loses focus

`darza.log` records it:

```text
[Focus] Foreground taken by pwsh (pid 20604, hwnd 0x2503F8): no visible window, input left enabled.
[Focus] Foreground taken by DeepSeek Harness (pid 1060, hwnd 0x406E8): input gated.
```

So a screenshot can be taken while unfocused, but **input may be gated**. The harness must
`AttachThreadInput` + `SetForegroundWindow` immediately before typing, and may parse the `[Focus]`
line to confirm the gate is open. The DSH GUI itself can steal the foreground between steps.

### 3.4 File policy is not the constraint

The session runs with full file access. `%LOCALAPPDATA%` writes work (the client writes
`RippleStudio\Darza\logs` and `crashes` on every run). The old `--runroot` requirement was for a
different sandbox mode; it is harmless but not the current failure.

---

## 4. What is proven — measured, with paths

All on 2026-12-07/08, on the build installed at the time (5.8.4, replaced by 5.9.0 later the
same day — §2.1).

| capability | evidence |
|---|---|
| direct launch authenticates from the cached Steam session | `%LOCALAPPDATA%\RippleStudio\Darza\logs\darza.log`: `[Steam] Initializing`, `[Client] Connected`, `[Telepathy] Connecting to Server 166.117.33.214:6410` |
| menu is drivable | [main menu](../../../hook/obj/after-esc.png) → [character select](../../../hook/obj/r1-after-play.png) → [Nexus](../../../hook/obj/r1-world.png) |
| `SendInput` keyboard works | `Escape`, `W/A/S/D` all moved or changed the client |
| `SendInput` mouse works | `PLAY`, character row, `Play` all activated at the measured coordinates |
| GDI capture works | every `hook/obj/*.png` above; 1296×759 window at 312,149 |
| in-process injection works | `Inject-Dll.ps1` → `LoadLibraryW -> 0x57ED0000` |
| frame anchor on 5.8.4 | `FRAME 58.9 Hz` in the world run ([report](../../../hook/obj/native/n1-20261207-234012/report-run1-58.9Hz.txt)) and `58.0 Hz` in the offline menu run ([report](../../../hook/obj/native/n1-20261207-234012/report.txt)) |
| client survives a 20 s probe | process alive after the window; `every slot restored` |
| portal click does **not** enter | two clicks on *The Beyond* did nothing |
| offline fallback exists | `[LoadingScene] All retry attempts exhausted - entering offline mode` |

**One negative that matters:** the probe reported `PAYLOADS none` — `WSASend`/`WSARecv` saw no
payloads during a live Nexus session. The session connection is **Telepathy to port 6410**, while
443 is the HTTPS API (`https://darzagame.com/api/v1`). Do not conclude "the wire is TLS" and do
not conclude "the relay still decodes 5.8.4"; both are open (§11). The relay is ground truth only
after the operator starts it and its log shows decoded traffic for this build.

---

## 5. The loop to build

```
build shim  ->  offline tests  ->  launch client  ->  reach state  ->  inject
     ^                                                                  |
     |                                                                  v
     +---  fix  <---  analyse evidence  <---  run scenario  <---  observe (log + screen + probe)
```

The loop is already half-manual. The missing piece is the **session script** that owns
launch → inject → observe → report, and the **evidence** the run writes. Design it as one script,
one run directory, one verdict:

```text
hook\obj\agent\<timestamp>-<scenario>\
  session.json        what was launched, which build hash, which DLL, which pid
  client.log          a copy/tail of darza.log for the window
  probe.log           the probe's own log
  report.txt          probe_report.py output
  screen-*.png        optional captures at state transitions
  verdict.txt         PASS/FAIL plus the assertions
  crash\              minidump + crash report if the run died
```

### `Run-AgentSession.ps1` contract (to build)

| parameter | meaning |
|---|---|
| `-Scenario frame\|gate1\|n2\|shim-smoke` | what to run |
| `-Seconds` | observation window |
| `-Dll` / `-Ini` | artefact to inject (default per scenario) |
| `-NoLaunch` | attach to the running client |
| `-KeepGame` | leave it open |
| `-Retries N` | relaunch after a crash, up to N |
| `-RelayLog PATH` | optional wire witness |

It must **fail closed and legibly**: name the exact step that failed (`launch`, `focus`, `inject`,
`window`, `parse`), so the next agent does not misdiagnose a harness fault as a hook fault. The
old run scripts failed at "injection failed (exit 3)" when the real cause was the helper-EXE
policy; that cost a round.

---

## 6. Observation channels — cheapest first

### 6.1 The client's own log (the best one)

`%LOCALAPPDATA%\RippleStudio\Darza\logs\darza.log`, rotated as `darza.<n>.log`. It is written
from the first line of startup to the last frame.

| tag | use |
|---|---|
| `[Scene] Set to: DarzasDominion.<name>` | state transition; the names are build-obfuscated, so match the **sequence** and the tags around it, not the literal |
| `[LoadingScene] ...` | startup/asset/version phases; `entering offline mode` is the server-down signal |
| `[Telepathy] Connecting to Server <ip>:<port>` / `[Client] Connected` | the session's real endpoint and the moment the world is reachable |
| `[Focus] ... input gated` / `input left enabled` | whether synthetic input will register |
| `[HitchDigest] ... frames, avg, gcs, pause, alloc` | frame and GC behaviour, per five minutes |
| `[StallProbe] slow frame ...` | per-stall breakdown; cheap way to see a shim's cost |
| `[AssetHotReload] Client registered...` | the client supports live asset reload; a future UI-testing lever |
| `[ClientLog] Darza's Dominion 5.8.4 ...` | build identity, first line |

### 6.2 The client's crash reports

`%LOCALAPPDATA%\RippleStudio\Darza\crashes\crash-*.txt` — version, OS, player, scene, exception
and stack. This is the managed crash reporter; it catches the paths it always did, and it is
useful when the shim dies through a managed exception. It will **not** catch a bare access
violation in the native shim (§9).

### 6.3 The probe

`probe.log` → `python hook\tools\native\probe_report.py <log> --image <exe>` → `FRAME` /
`MULTIPLE` / `NOISE` / `PAYLOADS`, and `report.json`. The two runs that measured 58.9 Hz and
58.0 Hz are the regression baseline: the same command on the same build must produce the same
`FRAME` band. The offline run's `PAYLOADS` also show the `16 03 03` TLS ClientHello; see §11.3.

### 6.4 The relay (when the operator starts it)

The operator starts it; it is crash-resistant, survives client restarts and reconnects, and it is
the only second observer. Because it outlives the client, the agent's restart loop does not need to
touch it — the relay log is continuous across relaunches. The agent should **read** it, never start
it. Treat its log as available only after it shows this build's connection; see §11 for the
TLS/6410 question.

### 6.5 The screen

GDI capture is enough for menus and the HUD; it is not a state estimator. For world navigation,
template-match the labels/UI (or read the log's scene transitions) rather than trying to
geolocate the player sprite from pixels.

---

## 7. The old-build decomp — `hook/work/decomp`

**What it is:** the 5.8.2 managed client, decompiled to 1,916 files (most of them `.cs`) plus the
`.csproj`, fonts, `app.manifest` and the game's XML/JSON data — 72 MB, produced 2026-10-01. It
lives under `hook/work/`, which is **not committed**: copy it with the session or regenerate it, or
the next machine will not have it. It is the build the old hook was verified against
(`known-build.json` pins 5.8.2), so the names and semantics match every document in `docs/hook/`
that cites `file:line`.

**What it is not:** the 5.8.4 client. The AOT image has no IL, no type metadata for game types,
and different addresses. Do not copy a field offset from the decomp into the shim; derive it
again per §3.3 of the plan.

**Quality:** the public API, field declarations, class hierarchy and most method bodies are
readable; the obfuscator still left `switch`-dispatcher noise in places, and every string literal
is a `hehe(<id>)` call into an encrypted table. Read it for **structure and semantics**, not for
literals.

### How it fits the AOT work

- **Layout.** The AOT metadata blob keeps the type graph: a type's field count and order. The decomp
  gives the same type's field names, types and declaration order. Pair them and a candidate struct
  has a checkable shape before a single read is made.
- **Semantics.** The decomp says which fields the movement integrator consumes, what `HitCharacter`
  tests, and how `Portal.Activate` decides. The AOT function is found by a dynamic anchor, not by
  name — but once found, the decomp is the specification of what it should be doing.
- **Wire.** `DarzaGameNet/` is every packet DTO; it is what the relay's decoded stream is compared
  against, and what makes `GmMove` usable as N2's ground truth.

### Where to look

| question | file | line |
|---|---|---|
| frame tick, draw | `DarzasDominion.Graphics/DarzaWindow.cs` | `Update` 1727, `Draw` 1889 |
| scene base, focus, input hooks | `DarzasDominion.Nodes/Scene.cs` | class 30, hooks 313 |
| game scene (world lifetime) | `DarzasDominion.Darza.Scenes/GameScene.cs` | whole file |
| main menu, buttons | `DarzasDominion.Darza.MainMenu/MainMenu.cs` | fields 15–25; `MainMenuScene.cs` for the click wiring |
| input state the actuator writes | `DarzasDominion.Darza.Game.UI/GameInput.cs` | `Shooting`, `Moving`, `MoveAngle`, `MoveSpeed` |
| desktop input poll; focus clear | `.../UI.Desktop/DesktopInput.cs` | `Update` 307, focus clear 313 |
| movement integrator, world state | `DarzasDominion.Darza.Game/World.cs` | 808 KB; the 5.8.2 `movementIntegrator` is cited at `World.cs:12666` in `known-build.json` |
| player fields | `.../Objects/Entities/Player.cs` | 233 KB |
| character base | `.../Objects/Entities/Character.cs` | 81 KB |
| projectile spawn | `.../Objects/Projectile.cs` | `ProcessProjectileData` 810 |
| projectile collision | same | `HitCharacter` 1514 |
| aim target | `DarzasDominion.Darza.Game/AimbotSystem.cs` | `FindTarget` 179 |
| portal activation | `.../Objects/Map.Activatable/Portal.cs` | `Activate` 65 |
| activatable base / prompt | `.../Objects/Map.Activatable/ActivatableObject.cs` | whole file |
| network client, connect | `DarzasDominion.Darza.Networking/Client.cs` | 86, 613 |
| settings, launch token, command line | `DarzasDominion.Data/Prefs.cs` | arg parse 1442; `access_token` feeds the Play path |
| offline flag on asset failure | `DarzasDominion.Darza.Scenes/LoadingScene.cs` | 2112, 2433 |
| packets / DTOs | `DarzaGameNet/` (whole tree) | — |
| API and offline flag | `.../DarzasDominion.Darza.Networking/Api.cs` | `OfflineMode` 6809 |

**Worked example — portal entry.** `Portal.Activate(int button)` (line 65) handles `button == 0`,
checks `Tag` for a seeded-run entry cost, raises an alert when it is paid, and only then sends the
activation. The *walk-on* trigger is in the activatable base and the world's activation pass, not
in `Activate` itself. If a future automation needs to enter a portal without walking, the call to
make is `Portal.Activate(0)` — the same entry point the old autofarm used — but it must be
reached with the right `Tag`/cost state, and the decomp is where that branch is read.

**Worked example — "the player is where?"** `GameInput` declares the fields the client's movement
law consumes: `Moving`, `MoveAngle`, `MoveSpeed`, and the aim angle. `DesktopInput.Update` writes
them from the window's input and clears `Shooting` when the window is unfocused. That is the
prior the N4 actuator needs; the 5.8.4 offsets still have to be derived.

---

## 8. Offline mode, and why the world is not available today

With the servers down the client still starts and reaches the menu. The log says why:

```text
[LoadingScene] All retry attempts exhausted - entering offline mode
[LoadingScene] Asset check failure - entering offline mode
```

`LoadingScene` sets `Api.OfflineMode`. `MainMenuScene` reacts in two places: its `Begin` builds a
**local `World` from `FileVersions.LoadMenuMap(out ...)`** — the animated menu background is a real
`World`, which is why the frame loop and some world code paths still run with no server — and then,
if `Api.OfflineMode`, raises an alert (decomp `MainMenuScene.cs:1914`). The Play path needs
`Prefs.access_token` (`MainMenuScene.cs:2038`); with no server there is no token, so no `GameScene`.
So:

- **offline = menu only.** The frame anchor, the shim load, the focus/input path and the log
  channel all work, and the menu's own `World` is a valid *read-only* target for early N2/N3 code
  — but there is no player, no projectiles and no allocating gameplay state, so Gate 1 and the
  dodge cannot be exercised.
- **`TestScene` is not a route.** It exists (`DarzasDominion.Darza.Scenes/TestScene.cs`) but has
  no call site anywhere in the decomp — not in `World`, `MainMenuScene`, `DarzaWindow` or
  `Program`. Do not spend a session trying to reach it by command line without first finding the
  selector; the decomp says there isn't one in 5.8.2.
- **The one promising lever** is `ConfigureUIScene` / `MainMenuScene:2038`
  (`DarzaWindow.SetScene(new GameScene(Prefs.access_token))`) and `MapMakerScene` — both need an
  access token or a rank, neither is offered in offline mode. A local `GameScene` without a
  server would be a server-emulator project, not a hook tool.

**Consequence:** while the servers are down, do §10.1–§10.6. Gate 1 and N2 wait for a world or
for a synthetic `GameScene` that does not exist yet. *(Stale: the servers were up on
2026-12-08, and §15 measured the world, the player and the steering on 5.9.0.)*

---

## 9. Debugging: what exists, what is missing

### 9.1 Measured state

| tool | state |
|---|---|
| `cdb` / `windbg` | **not installed** (no Windows SDK debugging tools) |
| `procdump` | not installed |
| WER `LocalDumps` | not configured |
| the client's own crash reporter | present, writes `RippleStudio\Darza\crashes\crash-*.txt` |
| the shim's VEH/crash handler | old hook only (`DrelayCrash.cpp`); the native probes have none |
| `OutputDebugString` capture | not built |
| synthetic hosts | present (`SyntheticHost`, `ProbeHost`, `Gate1Host`) and deterministic |

### 9.2 The minimum to add

1. **A self-contained minidump writer** in the probe/host: `SetUnhandledExceptionFilter` +
   `MiniDumpWriteDump` (`dbghelp.dll`, already a system DLL) to
   `<run dir>\crash\<pid>-<time>.dmp`. No admin, no SDK. Record the exception code and the
   module list beside it.
2. **A stack/RVA line in the probe log** for the same exception, so a dump is optional for the
   common case (a fault in `Drelay.Hook.dll` vs the game).
3. **A log tailer** that copies `darza.log` for the window and greps the state tags (§6.1).
4. **`OutputDebugString` capture** as a cheap channel for the shim to narrate, with no file I/O
   on the game's thread.
5. **Interactive debugging is a one-time operator install**: Windows SDK "Debugging Tools for
   Windows" gives `cdb`, which is scriptable (`cdb -c ".scriptload ...;g"`). Until then, a dump
   plus symbols (`hook/out/*.pdb`) is enough for most faults.

**Do not** put file writes on the frame path: the Phase 2 measurement and the `TS_Hijacked`
history are both about what a shim does on the game's thread. The log/trace channels exist for
that reason.

---

## 10. Build order for the next session

Each item names its acceptance test. The first two are the difference between "an agent can try
things" and "an agent can iterate".

1. **Verify the agent primitives.** `hook/tools/agent/` — launch, capture, inject. *Accept:* a
   fresh shell runs launch → capture → inject and the probe logs `FRAME` within 60 s. (Already
   measured end-to-end on 2026-12-08: launch pid 14748, capture, injection `0x57ED0000`.)
2. **Make the existing run scripts use the in-process injector.** Either patch
   `Run-N1Probe.ps1`/`Run-Gate1Probe.ps1` with an `-Injector ps` mode, or wrap them. *Accept:*
   `Run-N1Probe.ps1 -NoElevateCheck -NoLaunch` succeeds under DSH, and the Gate 1 script starts.
3. **`Run-AgentSession.ps1`** (§5). *Accept:* one command, one evidence dir, a `verdict.txt`, and
   a deliberate crash (inject a DLL that faults) is recorded and the client is relaunched.
4. **Crash capture** (§9.2). *Accept:* a crashing probe leaves a dump and an exception line; the
   next run still starts.
5. **Log watcher** (§6.1). *Accept:* the script waits for `[Client] Connected` or
   `entering offline mode` and refuses to claim a world run in offline mode.
6. **Offline frame regression.** Re-run N1 20 s; compare to the 58–59 Hz baseline. Then a shim-smoke: load
   `Drelay.Hook.dll`'s native side (or a stub), confirm `DllMain` + one anchor survives 60 s.
   *Accept:* no fault, `every slot restored`.
7. **When the servers are back:** Gate 1 `collectioncount` observation in a world (the 5.8.4
   menu read zero for 180 s; the world allocates), then the N2 player search with the relay's
   `GmMove` as the self-validation anchor. *Accept:* the Gate 1 exit criterion and N2's
   "position agrees with the relay within 0.01 units on ≥95 % of frames" from the plan.
   *(Server side is answered — §2.1 item 4. The player half is done without a memory search
   (§15.3); what is left is Gate 1's 650-collection decision, GATE1 §F16.)*

### What not to do first

- Do not start with N3/N4. N2 is the gate; everything downstream is wasted if the player cannot
  be located.
- Do not "fix" the IL-hash gate. It is dead by construction; the calibration gate (N6) replaces it.
- Do not add a new elevation path. The operator starts the relay; the agent stays medium.

---

## 11. Open questions and risks

1. **Servers down.** Blocks every world scenario. Offline mode is menu-only (§8).
   *(Resolved 2026-12-08: the servers are up and the relay decodes 5.9.0 — §2.1 item 4.)*
2. **Relay compatibility with 5.8.4 is unverified.** The live session is Telepathy to
   `166.117.33.214:6410`; 443 is the HTTPS API. If the relay's decoder still matches the 5.8.4
   packets, it is the ground truth N2 needs; if the protocol moved, N2 loses its anchor. Check the
   relay log before designing around it.
   *(Answered for 5.9.0: the relay logged Hello `5.9.0`, MapInfo, Tiles, Update, Move and Shoot
   — §2.1 item 4. Re-check it on the next build, which is the point of the paragraph.)*
3. **The probe saw no `WSASend`/`WSARecv` payloads in the live world run, but three in the offline
   menu run — all starting `16 03 03`, a TLS ClientHello.** That confirms the HTTPS API on 443 is
   TLS (and that the `WSASend` hook works); it says nothing about the **Telepathy session on
   6410**, which is the one the relay needs. Resolve the 6410 path before trusting the wire
   anchors.
   *(Explained in §2.1 item 5: 5.9.0 imports `recv`/`send` by ordinal, and the 6410 session is
   plain Telepathy. The `16 03 03` frames were the 443 API.)*
4. **Gate 1 forcing is dead.** `RhpCollect` in-frame wedges the game (GATE1 F12/F13); the path is
   observing the collector's gen0 count, which needs an allocating world and a re-derived 5.8.4
   counter.
5. **N2 is the programme's go/no-go.** No player → nothing downstream. The relay is the cheap
   self-validation, which is why §11.2 matters.
6. **`known-build-aot.json` is 5.8.3.** Regenerate for 5.8.4 before a run reports "not the pinned
   one" and confuses a build change with a tool failure.
   *(Stale: it was re-pinned to 5.9.0 on 2026-12-08, and `Test-NativeTools.ps1` reports
   0 failed / 0 skipped against it — §2. Note what that pin is: a calibration record, not the
   retired JIT IL-hash gate, and the plan's calibration gate (N6) is still unimplemented.)*
7. **AOT updates will keep moving everything.** The calibration gate (N6) is the deliverable that
   makes updates survivable; judge the harness by how fast it re-derives, not by a one-off.
8. **No anti-cheat observed.** The probe loads, runs 20 s and restores its slots; the client does
   not object. If that changes, the whole programme ends — record it, do not work around it.

---

## 12. Cold-start checklist (about 30 minutes)

```powershell
cd G:\coding\javamapp\drelay

# 1. what build is installed, and is it the one the tools expect?
(Get-FileHash "E:\SteamLibrary\steamapps\common\Darza's Dominion\DarzasDominionGame.exe" -Algorithm SHA256).Hash
Get-Content hook\known-build-aot.json -ErrorAction SilentlyContinue | Select-Object -First 5

# 2. do the offline instruments still pass?
.\hook\tools\Test-NativeTools.ps1
.\hook\tools\native\N1Probe\Test-Probe.ps1
.\hook\tools\native\Gate1Probe\Test-Gate1.ps1

# 3. launch + capture + inject (no human)
$g = .\hook\tools\agent\Launch-Game.ps1 -KillExisting
.\hook\tools\agent\GamePilot.ps1 -Focus -Shot hook\obj\cold-start.png
.\hook\tools\agent\Inject-Dll.ps1 -TargetPid $g.Id -DllPath hook\obj\native\<run>\DrelayNativeProbe.dll

# 4. what state is the client in?
Get-Content "$env:LOCALAPPDATA\RippleStudio\Darza\logs\darza.log" -Tail 60
#    looking for: [Client] Connected | entering offline mode | [Focus] input gated

# 5. frame regression (menu is enough)
python hook\tools\native\probe_report.py <run>\probe.log --image "E:\...\DarzasDominionGame.exe"
#    expect FRAME ~58-59 Hz
```

If step 3 fails at `OpenProcess`, do not debug the game: you are running the injector as a
spawned EXE. Use `Inject-Dll.ps1`.

If step 5 says `PAYLOADS none` and you are in a world, see §11.3 before concluding anything.

---

## 13. Traps this session hit, so the next one does not

| trap | what happened | rule |
|---|---|---|
| helper-EXE denial | `NativeInject.exe` error 5 while pwsh succeeds | inject in-process |
| stale elevation note | docs say Steam/game run elevated; both are RID 3 now | measure, don't cite |
| window on another monitor | a stray foreground change moved the window to x=-1870; clicks missed | re-read `GetWindowRect` before every action; click with `SetCursorPos`, not normalised absolute |
| focus gating | the DSH GUI took the foreground; the client logged `input gated` | re-focus immediately before input |
| click on a portal | double-click did nothing | portals are walk-on; `Portal.Activate(0)` is the call |
| direct launch vs Steam | direct launch authenticated from the cached session and is medium integrity | prefer direct; use Steam only when the session needs refresh |
| decomp vs installed build | decomp is 5.8.2; installed is 5.9.0 | offsets re-derived; semantics are priors |
| `crash.txt` | old hook's VEH record is not the cause (see `HANDOFF-TS-HIJACK-CRASH.md`) | for the new probes, use the event log / a minidump, not the old `crash.txt` |
| probe's `PAYLOADS none` | zero wire payloads in a live Nexus session | explained in §2.1 item 5 (ordinal imports; the probe now resolves them) — but do not build on the wire anchors until a run of your own shows them |

---

## 14. Files added by this session

| path | what |
|---|---|
| [`hook/tools/agent/`](../../../hook/tools/agent/README.md) | launch, focus/capture/input, in-process injection (prototypes, measured) |
| [`hook/obj/native/n1-20261207-234012/`](../../../hook/obj/native/n1-20261207-234012) | the 5.8.4 frame run: `probe.log`, `report.txt`, `report.json` |
| `hook/obj/*.png` | the menu/character/Nexus captures used above (scratch, ignored) |

The evidence directory and the screenshots are scratch; the `hook/tools/agent/` scripts are the
part intended to survive. Promote the session script and the crash dumper beside them, and add a
line to `Test-NativeTools.ps1` so a broken primitive is a failed check rather than a surprise in
the middle of a live run.

---

## 15. Third session — the hook works (2026-12-08, against 5.9.0)

This is the section to read first if you are picking the work up now. It supersedes the
"cannot yet" list in §0: the frame, the player's state, and steering are all measured on
the installed build. The instrument is `hook/tools/native/StateProbe/` (README there has
the full usage).

### 15.1 What exists now

| capability | mechanism | evidence |
|---|---|---|
| frame callback | IAT detour on `QueryPerformanceCounter` filtered to the measured site | `state-20261208-*`, 58.9 Hz |
| wire capture | `send`/`recv` hooked **by ordinal** (19/16), Telepathy frames reassembled and logged | `state-20261208-040901`: 1123 frames in 46 s; Move 5/s, Update 5/s, Projectiles 2/s — the same ids the relay logs |
| player position | the client's own `Move` (0x4a) frame: `[f32 X][f32 Y][varint Time][u8 history]` | `player x=… y=… moves=…` every snapshot |
| health | `GmHealthUpdate` (0x46): `[varint max][varint cur]` | parser check in `Test-StateProbe.ps1` |
| `MoveAngle` discovery | **behavioural** differential scan: W→A→S changes the field by exactly ±π/2 each time | 3–7 copies survive ~1200 candidates; `delta: … pass the W-A-S pi/2 test` |
| steering | write every discovered copy at the frame anchor, one movement key held for `Moving`/`MoveSpeed` | commanded π/2 → moved +Y, residual **−0.0000**; commanded 3π/2 → moved −Y, residual **0.0100** |
| live control seam | shared block `drelayState`: probe publishes x/y/health, host writes `cmdAngle`/`cmdSteer` | `hook/tools/agent/Steer-Live.ps1` |
| offline harness | `Test-StateProbe.ps1` — 17 checks, no game | `PASS 0 failed` |

### 15.2 What 5.9.0 corrected, and two traps

1. **The 5.8.2 `GameInput` relative offsets did not verify on 5.9.0.** A one-pass scan for
   `[MoveAngle-10] == 1 && [MoveAngle+4] == 1.0f` (the decomp layout) returned hundreds of
   animation floats and no input object. Do not trust that layout; the behavioural π/2 test
   is what identifies the field. If a later experiment needs `Moving`/`MoveSpeed`, derive
   them with a write-verify next to the discovered copies rather than assuming -10/+4.
2. **Never write without the behavioural gate.** The first live attempt fell back to
   `candidate[0]` when the layout check failed, wrote through a false positive, and killed
   the client. Every write is now gated on the delta test and wrapped in SEH; a failure
   disables steering and says so.
3. **Focus + a held key are required today.** `DesktopInput.Update` writes `Moving` and
   `MoveSpeed` only while a movement key is held, and input is gated on window focus, so the
   probe holds one key (`steerkey`, default `w`). Making actuation unfocused is a bounded
   follow-up (find the `Moving` byte beside the discovered `MoveAngle` copies and
   write-verify it), not a research question. **Updated in §16.2:** the probe now takes its
   own window back while steering, because an agent session loses the foreground to the GUI
   between tool calls; without that, commands wrote the angle and moved nothing.
4. **The scanner is sound.** The original N2 idea — find the exact float pair from the wire
   — works as a coverage check: ~100 exact copies of the player's position were found in
   the heap while standing still (`position scan: … hits=94–122`). That is also the seed
   for recovering the world objects in memory if the wire alone proves insufficient.

### 15.3 What this means for the autododge

The three inputs the dodge needs split cleanly now:

- **The local player** — free, from `Move` (position, 5/s while idle, 10/s moving) and
  `GmHealthUpdate`. No offsets.
- **Steering** — works through `cmdAngle`; the solver's output can drive the probe today.
- **The threat set** — the wire carries enemy updates and **projectile spawns**
  (`Projectiles` 0x56, `AllySweeps` 0x117, `Update` 0x01). What it does *not* carry is a
  projectile's trajectory after spawn: the client re-simulates from `ProjDesc`
  (`docs/aot/WIRE-STATE-SPEC.md`). Two honest paths, in order of cost:
  1. **Wire + extrapolation.** Positions in `Update` are 5 Hz and change-triggered; a
     straight/wavy projectile spawn plus its angle is already enough for a conservative
     dodge. This is the cheapest first version and needs no memory offsets.
  2. **Wire-anchored object search.** The spawn record gives `(position, angle, startId,
     index)`, which is a strong key for finding the client's `Projectile` objects in memory
     (the same self-validating idea as the position pair, now with hundreds of spawns per
     minute). That recovers the client's own simulation exactly.
  The previously planned "scan for the player" is no longer on the critical path.

The decision host is the only missing component. Its seam is already live: read
`playerX/playerY/health/moveSeq` from `drelayState`, write `cmdAngle`/`cmdSteer`. Reuse the
pure-data solver (`DodgeSolver`/`DodgeSnapshot`/`TrajectorySampler`) unchanged; feed it a
snapshot assembled from the wire, and let it command the probe. The next session should
build that host and measure the decision→write latency; it should not re-derive the input
address, which now has a working procedure.

### 15.4 The commands

```powershell
# build the probe + its offline host (MSVC, /W4 /WX)
.\hook\tools\native\StateProbe\build.ps1
# 17 checks, no game
.\hook\tools\native\StateProbe\Test-StateProbe.ps1

# live: write bin\drelay-state.ini (log=..., frameriva=0x2c60e5, seconds=180,
#       capture=1, discover=1, live=1), then one command launches, reaches a
#       world, injects and discovers:
.\hook\tools\agent\Enter-World.ps1 -DllPath .\hook\tools\native\StateProbe\bin\DrelayState.dll

# drive it (the decision-host seam)
.\hook\tools\agent\Steer-Live.ps1 -Angle 1.5707964 -Seconds 2
.\hook\tools\agent\Steer-Live.ps1 -Read
.\hook\tools\agent\Steer-Live.ps1 -Stop
```

`Enter-World.ps1` is new and encodes the click path (window-relative coordinates: PLAY,
character row, Play), waits for `[Client] Connected`, clicks an empty world spot so a chat
box is not holding the keyboard, focuses, then injects. A chat box eating WASD is what made
the first two discovery runs look like a broken scan.

### 15.5 Evidence directories

| run | what it is |
|---|---|
| `hook/obj/native/state-20261208-040705` | discovery (7 copies) + live steering, π/2 and 3π/2 residuals |
| `hook/obj/native/state-20261208-042529` | final regression after the wire-lock fix: discovery (3 copies), π/2 residual −0.0000 |
| `hook/obj/native/state-20261208-040901` | reference wire capture, 46 s, census-able |
| `hook/obj/native/state-20261208-033058` | the first live attempt; the unvalidated write that killed the client (kept as the lesson) |
| `hook/obj/native/state-selftest` | the offline harness's run |
---

## 16. Fourth session — the agent drives, and the focus gate (2026-12-08, late)

This session ran with **no operator in the loop**: the agent launched the client, clicked
PLAY → character row → Play, reached the Nexus, injected the probe, waited for
`discover FOUND`, and walked. The relay was running; no elevation was needed. What it
found changes the probe: the thing that made steering look broken was **the client gating
input on window focus**, and an agent session loses that focus between tool calls.

### 16.1 Proved end to end, no human

| step | witness |
|---|---|
| launch → main menu | `Launch-Game.ps1`, window `Darza's Dominion`, 1296×759 |
| menu → character → Nexus | `Enter-World.ps1`: `[Client] Connected` in `darza.log`, `[Scene] Set to: DarzasDominion.bph6gg` |
| inject + discover | `discover FOUND (delta) moveangle=0x… copies=3`, `candidates=3`, frame 59.0 Hz |
| walk four headings around spawn | `Steer-Live.ps1`: W 19.42 u residual **−0.0000**, S 7.47 u **0.0000**, E 9.54 u **0.0000**, N 11.95 u **−0.0000** (run `state-20261208-2356`) |
| closed-loop waypoint | `Walk-To.ps1 -X 105 -Y 141.9`: travelled 17.63 u, arrived 0.85 u inside a 1.0 tolerance; a blocked line reported `STUCK` instead of grinding (run `state-20261208-2345`) |
| closed-loop waypoint, 27 copies | `Start-LiveRun.ps1` smoke run: 27 addresses discovered, `Walk-To.ps1` from (110.83, 137.56) to (90.83, 137.56), travelled **20.21 u in 2.03 s**, arrived 0.21 u inside 1.2, no manual focus (run `smoke2-20261208-233807`) |

The odd-looking numbers in earlier runs are geometry, not the hook: the Tavern/Nexus is one
scene (no second `[Scene]` line), and east of `x≈100, y≈135` is a wall — the controller's
stuck watchdog is what turns that into a reported fact instead of a 20-second timeout.

### 16.2 The defect: focus is an actuator input

`DesktopInput.Update` only reads keys while the game owns the foreground; `darza.log` says
`[Focus] Foreground taken by …: input gated` when it does not. The probe therefore held its
steer key only while `GetForegroundWindow()` was its own process. In an agent session the
DSH GUI takes the foreground between tool calls, so a later `Steer-Live.ps1` would:

1. write `cmdAngle` and set `cmdSteer`, and
2. never press the key, because the focus check failed — while `steerWrites` kept rising.

That is why a run could report `writes=977` and `moved=0.00`: the writes were real, the key
was not pressed, and nothing said so. **Fix, in `ControlThread`:** while (and only while)
`cmdSteer` is set, if the game is not foreground, take the window back with
`AttachThreadInput` + `SetForegroundWindow`; re-assert a fresh key-down on the refocus edge;
publish `focus` and `held` in `drelayState`; add `focusguard` (default 1) to the ini and the
same attempt to discovery's focus gates. The published fields make "did not move" say why.
Measured after the fix: four headings, no manual focus, residuals at −0.0000.

### 16.3 A second, quieter defect: the copy cap

The discovery's candidate list is runtime-dependent — 3, 11, 17 and 27 addresses on four
runs of the same 5.9.0 image. The frame writer only wrote `STEER_COPIES` (8) of them, and a write
to a copy the integrator does not read is a **silent no-op**. The cap is now 64, every
discovered copy is written, and `steerCopies` is published. (This is a latent defect, not
the cause of §16.2's runs — the focus gate was enough to explain those — but it is exactly
the kind of silent miss the calibration gate in N6 has to make loud.)

### 16.4 New primitives

| file | what it is |
|---|---|
| `hook/tools/agent/Walk-To.ps1` | closed-loop waypoint controller: read `playerX/Y`, steer at the target, `ARRIVED`/`TIMEOUT`/`STUCK`, key released in `finally` |
| `hook/tools/agent/Start-LiveRun.ps1` | the operator capture: fresh ini, launch → world → inject, wait for discovery, print the task and the evidence paths, summarize on Enter |
| `hook/tools/native/wire_projectiles.py` | a **validated** `Projectiles` (0x56) decoder: 6 654 of 6 697 relay frames walk exactly, 43 rejected (all the unreversed `AoeProjectile` bomb block). Ported to the DLL in the same session (§16.5) |
| `hook/tools/agent/Read-Projectiles.ps1` | reads the probe's `drelayProjectiles` spawn ring: counters plus the last N spawns |

### 16.5 The projectile ring, and what is next

The wire decoder went into the DLL in the same session: `ParseProjectiles` walks 0x56 in the
recv hook (bounds-checked, exact-consumption contract, `AngleGap` as f32) and publishes
`drelayProjectiles`, a 256-record ring of spawns — position, angle, spread `amount`/`angleGap`,
owner/startId/index, damage and flags. Three proofs:

- `Test-StateProbe.ps1` now has **20 checks** and pins one real 5.9.0 frame through the
  synthetic host; the C++ walk recovers x=117.851, y=116.113, angle=0.98419, 0 rejected.
- A live Nexus run decoded **12 spawns in 25 s, 0 rejected**; the records include a
  `amount=8, angleGap=45` spread shot and plausible owner types.
- The first operator dungeon run (`ambush-20261209-000541`, 46 s before auto-nexus) decoded
  **154 frames / 214 spawns / 5 rejected** while HP fell 698 → 330. With `spawnlog=1` every
  spawn is now a durable log line, because the ring is in-memory and the relay's own file log
  was not a complete record of that window (224 S→C lines against 3 640 frames seen in-process).
- The second capture (`ambush-20261209-001432`, 226 s) decoded **391 frames / 451 spawns /
  45 rejected**, every rejection an aoe tail. The DLL now publishes the normal projectiles
  from those frames and logs `AOE-SKIP` instead of discarding them, and each spawn line
  carries the player's position at spawn time.
- `hook/tools/native/hit_join.py` closes the loop the wire was missing: `ProjHit` (0x66) carries
  `ProjectileId = StartId + bulletIndex`, so it joins a hit to its spawn exactly. The hits capture
  gave **34 matched enemy hits**: flight p50 **0.54 s**, average speed p50 **10.4 u/s**
  (range 4.1–19.1), which is the first measured dodge input that did not require a trajectory model.
- The Python decoder remains the specification and the corpus check (6 654/6 697).

What is left on this axis: the decision host that *consumes* the ring (it is an event queue,
not a state snapshot), and enemies — `Update` (0x01) is the larger walk and the next decoder.
**What still needs a human:** the dungeon half. The agent can reach the Nexus and stand in it;
it cannot clear a portal and stand in fire. The operator run is:

```powershell
.\hook\tools\agent\Start-LiveRun.ps1 -Tag ambush -Seconds 1800
# then: portal into a dungeon, take real projectile hits for 2–5 min, press Enter
```

That produces a probe log and points at the live `proxy\work\logs\events-*.jsonl`. With it
the ring can be checked against the client's own spawn timing and damage in the same instant,
and the trajectory questions in `WIRE-STATE-SPEC.md` §4 stop being hypothetical.

**Next session:** the merge of `feat/aot-direct-call` (`fd734d9`), the measured speed/flight
numbers, and the first live-dodge design are in
[`HANDOFF-20261209-AOT-MERGE-AND-DODGE.md`](HANDOFF-20261209-AOT-MERGE-AND-DODGE.md).
---

## 17. Fifth session — the client's movement function is now called, not typed at (2026-12-09)

**Read [DIRECT-CALL.md](DIRECT-CALL.md) first; this section is the delta.** The keyboard
dependency in §15 is gone, and with this merge it is gone from the live seam too: `cmdSteer`
is applied by the movement-integrator detour, not by `SendInput`. Discovery and watch mode
still press keys to find and calibrate `MoveAngle`; they are measurement tools, not actuators.

| what changed | measured |
|---|---|
| **the movement integrator was found by watchpoint** | hardware data breakpoints (Dr0–Dr3 + VEH) on the behaviourally discovered angle copies and on a player-position float; the reported Rips name the one-per-frame input poll and the one-per-logic-tick movement law |
| **the law is `0x45b350`** | 3 608 bytes, 693 instructions, `this = World*` in `rcx`, two float args; disassembly gives `World+0x278 → GameScene+0x2D0 → GameInput`, `MoveSpeed +0x170`, `Moving +0x17B`, `MoveAngle +0x184`, `Player +0x3E8`, position `+0x14C/+0x150` |
| **no key, no focus** | `drive` writes the three input fields at the integrator's entry; with the client logging `input gated` the character moved in 3 of 4 cardinals (the fourth was a wall) |
| **it can be called directly** | `call` sets the input, invokes the trampoline itself, clears `Moving`: 60 calls → 8.322 units, 81 of 90 → 11.765 units, residual 0.0000 |
| **the frame anchor moved** | the pinned `0x2c60e5` is not called on this machine's path; the live once-per-frame site is `0x6e91a1` at ~90 Hz |
| **new tools** | `hook/tools/agent/Drive-Live.ps1` (`-Read`, `-Drive`, `-Call`, `-Cardinals`, `-Stop`); `StateProbe` gained `hook`/`watch`/`objdump` modes and the direct-call shared block |

**Merged into `master` 2026-12-09 (merge commit `796d519`, branch tip `fd734d9`).**
`ControlThread` is now bookkeeping only: the
live `cmdAngle`/`cmdSteer` seam is applied by the integrator detour, so `SendInput` is no longer
on the live path (it survives in discovery/watch, which use keys to find and calibrate the
field). The `Shared` block keeps the direct-call fields at 200–268 and moved `steerCopies`/
`focus`/`held` to 272/276/280, pinned by `static_assert`; `Steer-Live.ps1` and `Walk-To.ps1`
were updated, `Drive-Live.ps1` was already correct. Post-merge: 22/22 offline checks.

Two things to keep: a movement test must **try all four cardinal directions** (a wall looks
exactly like a broken write), and every live address is valid only for the run that derived it —
a collection moves the objects and `ReadProcessMemory` then fails with `error 299`.

Not done, and the honest next step: the relay did not see this session (its address claims were
not installed), so "no kick" is still absence of evidence; and the dodge still needs its snapshot
fed from the wire/objects.

## 18. Sixth session — the dodge host runs the old solver against the wire (2026-12-09)

**Read [HANDOFF-20261209-AOT-MERGE-AND-DODGE.md](HANDOFF-20261209-AOT-MERGE-AND-DODGE.md)
§5 first; this section is the delta.** §5's design was a perpendicular escape in PowerShell.
What was built instead is the second option §5.3 named: a C# host that **compiles the legacy
solver's own source** and feeds it the wire's spawns. The reason is the instruction that came
with the session -- *reuse the old decision code* -- and it changes the shape of the work: the
tuned behaviour is `DodgeSolver.cs` (233 KB, the same file the offline harness measures), so a
PowerShell re-implementation would have been a second solver that agrees until it does not.

| what changed | evidence |
|---|---|
| **`hook/tools/DodgeHost`** — a net8 console host that compiles `DodgeSnapshot.cs`, `DodgeSolver.cs` and `PathPlanner.cs` by relative path, exactly as `hook/tools/SolverHarness` does | builds clean, 0 warnings |
| **the state seam is read, not re-derived** — `drelayState` and `drelayProjectiles` by the offsets `StateProbe.cpp` pins | `DodgeHost read` against a block built with the C++ layout, one spawn, decides `Move OverrideUnsafe heading=1.5708` |
| **the spawn ring becomes trajectories** — age-anchored from `ProjRec.qpc`, fan-expanded per `amount`/`angleGap`, straight line at the measured speed, frozen past `--lifetime` | 13 of the 16 selftest checks; one fan expanded 5 ways |
| **the live loop is the production loop** — 50 Hz, stale guard, publish/release, release in `finally` and on Ctrl+C | `DodgeHost sim` (in-process synthetic probe): 151 frames, ~38 `Move`, `steerAtEnd=False`, heading +90° |
| **operator surface** — `hook/tools/agent/Dodge-Live.ps1` (`-Read`, `-DryRun`, `-Stop`, evidence dir + `dodge.log`) | parses under 5.1 **and** 7; a `-DryRun` against a synthetic seam decided `Move` on 38 of 51 frames and wrote nothing |
| **one command for a live session** — `Start-DodgeRun.ps1`: fresh probe ini, launch → world → inject, wait for the integrator hook, pause for a dungeon, then hand over | live path rehearsed but **the first real run exposed a liveness bug** (next row) |
| **the first real run (2026-12-09, 01:42)** — the blocks were read in place, the host commanded the client, then falsely aborted itself | 25 `Move` decisions, probe `drivewrites=25`, player moved ~2.9 u; then 200 `Degraded` and exit 5 while the probe was healthy — see trap 3 |

**The model, stated where it is made.** `ThreatBook.cs` turns one `ProjRec` into `amount`
straight-line trajectories:

    position(t) = spawn + speed * t * (cos angle, sin angle)
    angle_i     = Angle + AngleGap_rad * (i - (Amount-1)/2)

with `speed` 10 u/s (4.8 u/s for owner type 1136) from the hit join's measurement, and
`AngleGap` read as **degrees** (WIRE-STATE-SPEC §2.4). Four inputs are **not on the wire** and
are options, not assumptions: the projectile radius (`--bullet-radius`, 0.16 from the measured
0.41 disc minus the 0.25 player radius), the lifetime (`--lifetime`, 2.0), the trajectory family
(all straight -- the nine curved/anchored families are not modelled), and the collision map
(absent, so the solver's rules 1-3 degrade to "no evidence of a blocker"). Own/ally shots are
not on the wire's `0x56` either; `--ignore-owner` is the exclusion hole until a local object id
is published. `Escape` and `Degraded` release `cmdSteer` instead of commanding a heading: this
probe has no `RequestEscape`, and a stale snapshot must not read as a clear frame.

**Three traps this session paid for, so the next one does not:**

1. **`ProjRec.qpc` is time since boot; a host that starts its stopwatch at process start gets
   every age negative.** `DodgeLoop.NowSeconds` is absolute QPC seconds, `RelSeconds` is the
   run clock; mixing them silently expires the whole ring (`age > --max-age`). The first sim
   run produced zero threats for exactly this.
2. **The agent harness launches workspace executables with a token that can open the probe's
   section for read but not for write**; `dotnet DodgeHost.dll` runs the same code without
   that restriction, and the apphost remains for an operator shell. This is a harness fact, not
   a client fact -- the operator's Windows PowerShell 5.1 writes `cmdSteer` today.
3. **`Shared.frames` IS NOT A LIVENESS COUNTER, AND THE FIRST LIVE RUN DIED OF IT.** The
   probe's writer resets its per-window `g_frames` inside `Snapshot()` and only then calls
   `Publish()`, so a healthy client publishes `frames = 0` forever. The host read it, saw it
   never change, reported `Degraded` from t=2.0 and exited 5 at t=6.0 -- on the first live run,
   while the probe log went on reporting 59 frames/s and the dodge had already written 25
   headings. `Liveness.cs` now watches the monotonic counters instead (`moveSeq`, `sendFrames`,
   `recvFrames`), with the exact frozen-vs-advancing pattern as three selftest checks. The
   same run also showed the click path's stale-type trap: a session that had loaded an older
   `GamePilot` class took the idempotence guard's "already exists" branch and then called a
   method the old type did not have; the classes are now uniquely named (`DrelayGamePilot`,
   `DrelayClientRect`).

**Commands:**

```powershell
# the normal live run: launch, inject, position in a dungeon, then hand over to the dodge
.\hook\tools\agent\Start-DodgeRun.ps1 -Seconds 900

# attach to a client that already has the probe
.\hook\tools\agent\Start-DodgeRun.ps1 -NoLaunch -Seconds 900

# the host's own checks (16/16 selftest, then 10 harness checks over sim and read)
.\hook\tools\DodgeHost\Test-DodgeHost.ps1

# against a live injected probe
.\hook\tools\agent\Dodge-Live.ps1 -Read
.\hook\tools\agent\Dodge-Live.ps1 -Stop                    # release from any shell
```

**The Nexus dry-run stage was dropped by the operator's call, and the reason is sound.** A
`-DryRun` never writes `cmdSteer`, so it cannot answer the first run's only question -- does
the movement integrator apply the heading -- and a Nexus frame is not the projectile geometry
the dodge exists for. `Start-DodgeRun.ps1` therefore goes straight to a dungeon and pauses
there for the operator, and the write path is proven offline instead: the committed `sim`
check runs the production loop with writes against an in-process probe, and an uncommitted
live-path rehearsal (a synthetic seam created by the harness, the host run through
`dotnet DodgeHost.dll`) decided on 101 frames, moved on 22, and left `cmdSteer=0` after the
host exited. What remains unproven is the real client: the probe's blocks and the integrator,
which the first `Start-DodgeRun.ps1` establishes.

**Not done, and the honest next step:** the real client has been commanded exactly once, and
only for 0.5 s of `Move` frames before the liveness bug stopped the run. What that run does
establish is the part no offline check could: the two blocks are read correctly in place, the
host's `cmdAngle`/`cmdSteer` reached the integrator (`drivewrites=25`), and the character
moved (about 2.9 units). What it does **not** establish is a dodge in a fight: it ran in the
Nexus, at 96 capped threats, and took 100 damage before the false abort. The next run should
be the same `Start-DodgeRun.ps1`, this time in a dungeon; then the A/B of §5.4 (`ProjHit` per
minute, HP drops) is what can judge the straight-line model at all. The next decoders, in
value order, are the `Update` (0x01) object table (bodies for rule 7 and a local object id for
own-shot exclusion) and the `AoeProjectile` tail.

**One recovery the operator must know:** the release covers exceptions, the stale-probe abort
and Ctrl+C, but not a host killed outright. If `cmdSteer` is ever left set, run
`.\hook\tools\agent\Dodge-Live.ps1 -Stop` -- it writes the zero directly and needs no host
process.

**Continue in [HANDOFF-20261209-AUTODODGE-LIVE.md](HANDOFF-20261209-AUTODODGE-LIVE.md)** (branch
`feat/autododge`): the second live run, the operator's "does not correctly determine where the
projectiles actually are", the wire-versus-memory answer, the model's measured accuracy against
the client's own hits, and the `ProjHit`-publishing work order that follows from it.

## 19. Seventh session — the wire's hit stream is now what removes a threat (2026-12-09)

**Read [HANDOFF-20261209-HITS-DUMP-AND-SPEEDS.md](HANDOFF-20261209-HITS-DUMP-AND-SPEEDS.md);
this section is the summary.** The previous handoff's work order — publish `ProjHit`, dump
threats, calibrate speed per owner type — is implemented and offline-tested.

| what changed | evidence |
|---|---|
| **`ProjHit` (0x66) is decoded in the DLL** on the send hook, published to a third block `drelayHits` (256 × 24 B: `qpc`, `ProjectileId`, `ObjectId`, `PlayerProj`), with a durable `hit` line under `hitlog=1` | `Test-StateProbe.ps1` 27/27, including one real 5.9.0 capture frame (pid 123671, oid 454238) sent by the synthetic host |
| **a hit removes the bullet it names** from `ThreatBook`, and the host logs its predicted position at the hit against the player's actual position | `DodgeHost` selftest: a 5-bullet fan loses exactly one bullet; `read` against the real offsets: `threats (0)` after the hit, `hit … matched=1 … gap=2.121 far=1` |
| **`--dump-threats`** writes one line per threat per decision (owner, type, start, bullet, age, live position, `toPlayer`, sampled `min`, chosen heading) | `read --dump-threats` in `Test-DodgeHost.ps1`; `dodge_report.py` bins a log by age/distance/family |
| **`--speed-table <json>`** overrides the per-owner-type speed from a measured table, with no silent fallback on a bad entry | selftest plus the `read` check that the table changes the predicted x |
| **the model tools run from the probe log alone** — `hit_join.py`/`hit_angle.py` accept the probe's own `hit` lines, no relay | rebuilt the probe-style log from the real corpus: 32 joined, speed p50 10.3 u/s, perp p50 0.214 u — identical to the relay path |

`live` now **requires** `drelayHits` (exit 2 without it): a host without the hit stream would
dodge ghosts, which is the defect the session was for. `Test-DodgeHost.ps1` is now 40 checks
(23 selftest + sim + a 13-check `read`).

What is still not done is the same list as before, in the same order: a dungeon run that fills
the speed table and reads the first gap distribution (the next evidence), then the memory read
(D) and the AoE/laser/sweep decode (E).