# agent — the primitives an agent needs to drive the client

Three prototype scripts, promoted from the 2026-12-07/08 session because they were measured
working against the live 5.8.4 client. They are the seed of the autonomous hook-development
loop, not a finished harness. Read
[`docs/hook/aot/HANDOFF-AGENT-HOOK-DEV.md`](../../../docs/hook/aot/HANDOFF-AGENT-HOOK-DEV.md) first:
it says what is proven, what is missing, and what to build next.

| file | what it does | verified |
|---|---|---|
| `Launch-Game.ps1` | starts `DarzasDominionGame.exe` directly with `SteamAppId`, waits for the real window, returns pid/hwnd. Without `-GamePath` it discovers the install through [`..\Find-GamePath.ps1`](../Find-GamePath.ps1) (Steam registry → library list → app manifest, then the pinned record, a running client, and the common library layouts) | yes, 5.9.0, 2026-12-08; discovery measured 2026-12-09 on `C:\Program Files (x86)\Steam` |
| `GamePilot.ps1` | focus, capture the window to PNG, `SendInput` keys and clicks | yes: menu → character → Nexus, WASD |
| `Enter-World.ps1` | attach to the running client (or launch it), wait for `[Client] Connected`, then inject a DLL; **no menu automation** — you click through PLAY/character/Play | attach/wait/inject logic exercised offline 2026-12-10 |
| `Steer-Live.ps1` | the decision-host seam: read the probe's `drelayState` block, write `cmdAngle`/`cmdSteer`, report where the character actually went | yes: π/2 → +Y residual −0.0000, 3π/2 → −Y residual 0.01 |
| `Walk-To.ps1` | closed-loop waypoint walk over the same seam: read the wire position, steer at a world point, stop on arrival, and report `STUCK` when a wall is in the way | yes: 17.6 units, `ARRIVED` at 0.85/1.0; the stuck case reported on a blocked line |
| `Start-LiveRun.ps1` | one command for an operator capture: fresh ini, launch/attach → wait for a world → inject, wait for the integrator hook, print instructions, then summarize the evidence paths | scripted, not yet flown end to end by an operator |
| `Drive-Live.ps1` | **the same seam with no keyboard at all**: `-Read`/`-Drive`/`-Call`/`-Cardinals`/`-Stop` against a probe that hooks the movement integrator (`hook=1`). `-Call` invokes the client's own movement function and reports the displacement it caused | yes, 2026-12-09: four cardinals focused and unfocused (`input gated`), explicit calls residual 0.0000 — [DIRECT-CALL.md](../../../docs/hook/aot/DIRECT-CALL.md) |
| `Inject-Dll.ps1` | `LoadLibraryW` injection from **this shell's own token** (a thin wrapper over the module) | yes, N1 and Gate 1 harness loaded |
| `Drelay.Inject.psm1` | the injection as a function (`Invoke-DllInjection`) so the run scripts can use it as `-Injector ps` without spawning anything | yes, both run scripts' self-tests |
| `Read-Memory.ps1` | `ReadProcessMemory` primitive: dwords/qwords by RVA or VA, non-zero cells by default, loud on an unreadable address | yes, used to read the GC counters (GATE1 §F16) |
| `Read-Projectiles.ps1` | reads the probe's `drelayProjectiles` spawn ring (last N spawns + counters); the event-queue half of the decision-host seam | yes: 12 live Nexus spawns, 0 rejected, amount/gap/owner fields plausible |
| `Dodge-Live.ps1` | starts [`hook/tools/DodgeHost`](../DodgeHost) against the probe's four blocks. `-Read` (seam + blocks + one decision), `-DryRun`, `-Stop`, `-DumpThreats`, `-DiscMargin`, `-SpeedTable`, `-MaxThreats`, `-Source auto\|mem\|ring`, `-NoLog`; runs until Ctrl+C unless `-Seconds N` asks for a bound; writes an evidence directory with `dodge.log` (decisions, hits, optional per-threat lines) | offline: 62 checks green; live runs 2026-12-09/10 |
| `Start-DodgeRun.ps1` | **the one command for a live dodge session**: fresh probe ini (`live=1`, `hook=1`, `capture=1`, `dumpwire=0`, `discover=0`, `projmem=1`, `projfind=1`), attach/launch → wait for a world → inject, wait for a hooked, ticking integrator, then run `Dodge-Live.ps1` **with no pause and no timeout**. Defaults are the good 2026-12-10 configuration: `-Tag disc20 -DirectionLean 2.0 -DiscMargin 0.1`. `-NoLog` (or `-Log:$false`) turns both the probe log and the decision log off | the disc20 configuration was flown live on 2026-12-10; this revision changes the startup path (no menu automation, no discovery walk, no Enter, no timeout) |
| `Start-ProjFieldsRun.ps1` | **the 2026-12-10 field acceptance run**: starts `Start-DodgeRun.ps1 -ProjDump` for a bounded `-SessionSeconds` window, then judges the evidence — the `projfield`/`projmem` lines, the dodge log's `src=`, and a live `read`/`projread` for the host's `own-shots` coverage. No builds, no suites | **ran live 2026-12-10 11:41**: the field read passed (all three `projfield` lines, `rad == count` on the walks past a bullet's first) — the decision half it exposed is [`HANDOFF-20261210-DISC-MARGIN.md`](../../../docs/hook/aot/HANDOFF-20261210-DISC-MARGIN.md) |

`Read-Memory.ps1` is also the seed of the N2 reader: it is the same `OpenProcess` +
`ReadProcessMemory` pair the player search needs, and it makes "readable but wrong" visible
(a zero cell is distinguishable from an unreadable one).

## Why these are PowerShell and not EXEs

DSH refuses `OpenProcess` to a **spawned helper EXE** (`NativeInject.exe` gets
`error 5 Access denied`) while the same call from the `pwsh` host succeeds. `Inject-Dll.ps1`
therefore does the whole injection in-process with `Add-Type` P/Invoke. Do not replace it with
a helper executable and do not call `NativeInject.exe` from this harness — see the handoff §3.

The one exception is `Dodge-Live.ps1`: its decision code is the legacy solver
(`hook/tools/DodgeHost` compiles the same source files), so a PowerShell re-implementation
would be a second solver. The wrapper starts it through `dotnet DodgeHost.dll`, because an
agent harness can launch a workspace executable with a token that opens the probe's shared
block for read but not for write; a human shell can use the apphost.

The scripts run under **both Windows PowerShell 5.1 and pwsh 7**, because the operator's own
shell is 5.1. Two things are avoided for that: `UIntPtr` casts (5.1 cannot convert an `Int32`
to `UIntPtr`, so the P/Invoke SIZE_T parameters are `IntPtr`) and the .NET Core-only
`BitConverter.Int32BitsToSingle`/`SingleToInt32Bits` (a byte round trip is used instead).

## Usage

```powershell
# the autododge: launch/attach, wait for a world, inject, run until Ctrl+C
.\Start-DodgeRun.ps1
.\Start-DodgeRun.ps1 -NoLog          # no probe log, no decision log

# launch, or attach to an already running client
$game = .\Launch-Game.ps1 -KillExisting
# the install is found automatically; say so explicitly only when discovery guesses wrong:
$game = .\Launch-Game.ps1 -KillExisting -GamePath "D:\Games\Darza's Dominion"
.\GamePilot.ps1 -Focus -Shot G:\coding\javamapp\drelay\hook\obj\shot.png
.\GamePilot.ps1 -Key ([char]0x1B)          # Escape -> main menu
.\GamePilot.ps1 -Click -ClickX 422 -ClickY 654   # screen coords; use -Virtual for absolute

# inject a probe built for this window
.\Inject-Dll.ps1 -TargetPid $game.Id -DllPath ..\..\obj\native\...\DrelayNativeProbe.dll
```

## Rules these encode

- Re-read `GetWindowRect` before every action: the window may be on either monitor and may
  move between launches.
- Click with `SetCursorPos` then a relative down/up, **not** normalised `MOUSEEVENTF_ABSOLUTE`
  without `VIRTUALDESK`: this desktop has a monitor at negative X.
- `AttachThreadInput` + `SetForegroundWindow` is required; plain `SetForegroundWindow` can be
  refused while the DSH GUI owns the foreground.
- The client gates input when a visible window takes the foreground (`[Focus] ... input gated`
  in `darza.log`). Re-focus immediately before sending input.

## What the 2026-12-09/10 sessions fixed in these scripts

- **DPI.** At 175 % display scaling a DPI-unaware `pwsh` saw `GetWindowRect` in logical units
  while `CopyFromScreen`/`SetCursorPos` used physical pixels: the capture showed the window
  *behind* the game and every click landed ~27 px off. `GamePilot.ps1` calls
  `SetProcessDPIAware()`. The dodge path no longer clicks at all, so this only affects the
  standalone capture/menu primitive.
- **pwsh 5.1.** `[UIntPtr]$n` throws (`[UIntPtr]::new([uint32]$n)`), `System.IO.MemoryMappedFiles`
  cannot be `Add-Type`d by name (load `System.Core`), and `BitConverter.Int32BitsToSingle` does not
  exist (use `ToSingle(GetBytes(...))`). `Drelay.Inject.psm1`, `Read-Memory.ps1` and
  `Steer-Live.ps1` are fixed.
- **`Enter-World.ps1`** waits for `[Client] Connected` and injects only after the world is up;
  it no longer drives the menus, clicks an empty world spot, or focuses the window. The
  movement-integrator actuator does not need the foreground.
- **Movement tests** must try all four cardinal directions: a wall produces zero displacement with
  a perfectly good write. `Drive-Live.ps1 -Cardinals` does that and marks each direction blocked.
