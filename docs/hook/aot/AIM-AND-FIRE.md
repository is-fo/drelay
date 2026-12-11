# Auto-aim and the attack actuator on the NativeAOT build

**Status: built into `StateProbe`, proven offline, and ACCEPTED LIVE 2026-12-11.** The
two writes and their witnesses are measured against the installed 5.9.0 image; the
offline suite covers order, counters, the refusal control and the client's own
answer; and one live session (38 minutes probed, ~53 s in a zone with enemies)
showed the shipped selection choosing targets and the client's own attack path
firing on an unfocused window. The run's numbers are in §5 and in
`hook/obj/native/aim-20261211-173006/verdict.txt`.

This is the AOT successor to [`../general/AUTOAIM.md`](../general/AUTOAIM.md). The
legacy module replaced `AimbotSystem.FindTarget` with a managed method; this build
does **no code patch at all**. It writes the one float the client's own cone is
computed from, and lets the shipped target selection, projectile leading, weapon
gates and shot geometry run unchanged. The attack actuator is a second one-field
write, and it is what makes the feature work when the window is not focused.

---

## 1. The two fields, and why they are the whole feature

| what | where | value | what it changes |
|---|---|---|---|
| `Player.AimAssist` | `Player + 0x790` (`float`) | `100.0` | `FindTarget` keeps candidates within `min(AimAssist * pi / 20, pi)` of the aim direction (`AimbotSystem.cs:293`). With `AimAssist = 0` — the value with no gear affix — the cone is zero and the shipped aimbot finds **nothing**, which is the "only works when the cursor is already close" behaviour. At `>= 20` the clamp gives `pi`, a full circle. |
| `GameInput.Shooting` | `GameInput + 0x178` (`bool`) | `1` | `Player.Attacking = Shooting && !KnockedUp` is computed **inside the movement integrator** (`World.cs:12805`), and `Player.Shoot` is called from the same function. `DesktopInput.Update` clears `Shooting` on every frame the window is not focused (`DesktopInput.cs:313-321`), so the game's own Auto-Fire stops on an alt-tab; re-writing the byte at the integrator's entry is in front of the read in the same call, focused or not. |

Everything downstream is the client's: `AimbotSystem.FindTarget` (priority and
invulnerability), `UpdateTarget`'s glow, `CalculateAimAngle`'s leading and weapon
curves, `Player.Shoot`'s rate of fire, mana and animation.

`Prefs.enable_aimbot` gates the two call sites (`AimbotSystem.cs:187`,
`Player.cs:2970`). It is a `GameSettings`-backed option, not a field: it is loaded
from `settings.dat` at startup, so the correct way to set it is the settings store,
**before** launch — `hook/tools/agent/Set-AimbotSetting.ps1`. On this machine it was
already `True` (the legacy module leaves it on), which is also why nothing about
aiming is written here.

---

## 2. The derivation (measured, not carried over from 5.8.2)

The build is the pinned 5.9.0 image (`DarzasDominionGame.exe`, sha256
`e2566c0f…`). RVAs are from the image and are stable for that hash; every one of
them is a hypothesis on a new build.

### 2.1 `Player.AimAssist = +0x790`

The chain starts at the movement integrator, because `World.Update` is where the
aimbot and the integrator are called, in that order (`World.cs:9564`, `:9567`):

```
World.Update                  0x4508a0
  0x450e20  call 0x42f140      AimbotSystem.UpdateTarget(Player, World)   [290 bytes]
  0x450e7f  call 0x45b350      the movement integrator (DIRECT-CALL.md)
```

`UpdateTarget` (0x42f140) is recognisable by its two static `Enemy*` slots — it
loads the statics block at RVA `0x5be1140`, compares `[+0x10]` (current) and
`[+0x18]` (previous), and clears the old target's glow (`Enemy + 0x3A8`) to
`0xFF000000`. Its only call is `0x42de80`, **`FindTarget`** (1 868 bytes).

Inside `FindTarget`, the aim-cone block is:

```
0042e221  mov rsi,[rbp+10h]                 ; the Player argument (arg1)
0042e225  movss xmm0,[rsi+790h]             ; <-- Player.AimAssist
0042e22d  cmp byte ptr [rbx+4],0            ; the mobile/controller bonus branch
0042e26e  addss xmm0,[1454fae74h]           ; + 2.0f (controller aim)
0042e276  xorps xmm1,xmm1
0042e279  ucomiss xmm1,xmm0
0042e27c  jae 0x42e430h                     ; AimAssist <= 0 -> return null, no target
0042e282  mulss xmm0,[1454fae78h]           ; * pi
0042e28a  divss xmm0,[1454fae7ch]           ; / 20.0
0042e292  movups xmm7,[1454fae80h]          ; pi, pi, pi, pi
0042e299  minss xmm7,xmm0                   ; min(AimAssist*pi/20, pi)
```

The constants read from `.rdata` at those RVAs are `2.0f`, `3.1415927f`, `20.0f`
and `3.1415927f`. That is the documented `AimAssist * pi / 20` formula and nothing
else, and `AimAssist` is the only float read from the Player object on that path —
so `+0x790` is the field, not a correlation. `[rbp+18h]` in the same block is the
`World` argument, which is what makes the two stack slots the two parameters.

Note the two other rules inside `FindTarget` survive the wide cone and are the
reason this is still a sane aimbot: enemies closer than `sqrt(75)` (≈8.66 u) are
candidates **regardless** of the cone, and enemies the client's `GetEnemyPriority`
does not recognise are never candidates. The cone only gates the far half.

### 2.2 `GameInput.Shooting = +0x178`

The integrator's own disassembly names the whole input block. From the movement
read (`0x45b4d1`–`0x45b532`) the base is `rsi = [World+0x278] -> [+0x2D0]`, and the
attack block later in the same function is:

```
0045bc5c  mov rcx,[rbx+278h]                     ; GameScene
0045bc63  mov rsi,[rcx+2D0h]                     ; GameInput
0045bc6a  mov byte ptr [rsi+17Bh],0              ; Moving = false     (dead/cutscene branch)
0045bc71  mov word ptr [rsi+178h],0              ; Shooting, AutoShooting = false
...
0045bcc7  movzx ecx,byte ptr [rax+84Bh]          ; Player.Attacking (previous)
0045bcdf  cmp byte ptr [r8+178h],0               ; <-- GameInput.Shooting
0045bce7  jne 0x45bcee
0045bce9  xor r10d,r10d                          ;   not shooting -> Attacking = 0
...
0045bcf1  cmp dword ptr [r10+598h],0             ;   KnockedUp
0045bcf9  setle r10b
0045bd01  mov [rdx+84Bh],r10b                    ; Player.Attacking = Shooting && !KnockedUp
...
0045bd1b  cmp byte ptr [r8+179h],0               ; AutoShooting (tutorial-world gate)
...
0045c0cf  cmp byte ptr [rcx+17Ch],0              ; Escape
...
0045beaa  lea rdi,[rcx+180h]                     ; GameInput.ShootAngle (Angle)
0045bed0  addss xmm0,[rdi]                       ; + ShootAngle
```

So the measured layout is `Shooting +0x178`, `AutoShooting +0x179`, an unnamed
bool at `+0x17A`, `Moving +0x17B`, `Escape +0x17C`, `ShootAngle +0x180` (4 bytes),
`MoveAngle +0x184`, and `Player.Attacking +0x84B`. Note that this is **not** the
5.8.2 relative layout (`DIRECT-CALL.md` §6 already paid for that assumption once).

The write is placed at the detour's entry, before `g_integratorOrig(...)`, so it
happens before the client's own read at `0x45bcdf` in the same call. The probe
reads `Player.Attacking` back **after** the original returns: that is the fire
witness, and it distinguishes "the byte was written" from "the client's own gates
accepted it".

### 2.3 The target witness

`AimbotSystem`'s current target is `*(*(module + 0x5be1140) + 0x10)`. The probe
reads it with two `ReadFast`s and publishes it; non-zero means the shipped
selection ran and chose an enemy. It never dereferences the enemy. The RVA can be
set to 0 (`aimtargetrva=0`) to disable the read, which the offline fixture does.

---

## 3. Running it

```powershell
# 1. the in-game aimbot setting must be ON (it is a persisted GameSettings key).
#    Close the client first: it rewrites the store on exit.
.\hook\tools\agent\Set-AimbotSetting.ps1 -Enable

# 2. a probe ini with the two switches, then launch/enter a world/inject
#    (see hook/tools/agent/Enter-World.ps1).  The important keys:
#       aim=1  aimassistoff=0x790  aimassistval=100
#       fire=1 shootingoff=0x178
#    plus the normal  hook=1 hookrva=0x45b350  capture=1

# 3. read the evidence -- it writes nothing
.\hook\tools\agent\Read-Aim.ps1            # one reading
.\hook\tools\agent\Read-Aim.ps1 -Watch     # once a second
```

`Read-Aim.ps1` prints, from the shared block: `aimState`/`aimValue`/`readback`/
`aimTarget`/`aimWrites` and `fireState`/`shootingIn`/`attacking`/`fireWrites`.

Do not combine `fire=1` with a steering command unless you want the character to
shoot while it walks: the two actuators are independent (moving writes
`MoveAngle`/`Moving`/`MoveSpeed`; firing writes one byte), so they compose. The
dodge host's frames are unaffected.

---

## 4. Reading the probe log

`<run dir>\state.log` (the ini's `log=`), one line at arm time and one block per
`window` seconds:

| line | means |
|---|---|
| `aim=1 aimassistoff=0x790 aimassistval=100.00 aimtargetrva=0x5be1140` / `fire=1 shootingoff=0x178 attackingoff=0x84b` | the configuration the probe actually parsed; a typo'd key shows as a default here |
| `aim: Player.AimAssist (+0x790) was 0.0000, wrote 100.0 -- ...` | the field was read, was a plausible AimAssist, and was widened. **This is the "it resolved" line.** |
| `aim: REFUSED -- Player+0x… read <value>, which is not a plausible AimAssist; nothing was written` | a wrong offset: the readback was outside `[-0.001, 20]`. This is the safety gate, not a run failure. |
| `aim: the client's own AimbotSystem selected a target at 0x…` | **the selection ran and found an enemy** — the witness the live run is for |
| `aim state=1 off=0x790 value=100.00 readback=… writes=… target=0x… player=0x…` | periodic; `target=0x0` with enemies in range means the selection did not choose one (see §6) |
| `fire: GameInput.Shooting (+0x178) held true at the integrator entry (it was 0)` | the byte was written; `(it was 0)` is what the client's own poll left on an unfocused frame |
| `fire: the client's own Player.Attacking (+0x84b) became 1 …` | **the client consumed it** and its attack path is running |
| `fire state=1 off=0x178 writes=… shootingIn=… attacking=…` | periodic; `attacking=0` while `writes>0` means the client's own gates (dead, knocked up, cutscene, spirit) refused it |

---

## 5. What is proven, and what is not

**Proven offline** (`Test-StateProbe.ps1`, the "auto-aim and the attack actuator"
section): the two writes happen at the integrator entry and are read by the client
simulation later in the same call; the old AimAssist value is recorded; the counter
and the shared block are published; a field that does not read as an AimAssist is
refused with nothing written; and `Player.Attacking` becoming 1 is read back after
the client's own call.

**Measured on the live image**: every RVA and offset in §2, by disassembly of the
shipped code and its constants.

**Accepted live, 2026-12-11** (`hook/obj/native/aim-20261211-173006`, 38 min probed,
53 one-second snapshots in a world):

```
aim: Player.AimAssist (+0x790) was 0.0000, wrote 100.0 -- ...
fire: GameInput.Shooting (+0x178) held true at the integrator entry (it was 0); ...
fire: the client's own Player.Attacking (+0x84b) became 1 ...        <- accepted
aim: the client's own AimbotSystem selected a target at 0x253d6088290 ...
aim state=1 ... readback=100.0000 writes=3 target=0x253d6088290
fire state=1 off=0x178 writes=2965 shootingIn=0 attacking=1
```

* the aim field held `100.0000` on every world snapshot (3 writes total: the first, plus
  two re-assertions when the field came back different — a new `Player` after a zone
  change, or a gear-driven `RecalculateAimAssist`; either way it is why the write is
  repeated rather than done once);
* the client's own `AimbotSystem` had a **non-null target on 18 of the 53
  snapshots, 10 distinct targets** over the session — the selection ran and chose;
* `Player.Attacking` was **1 on all 53 snapshots**, and `Shooting` as the client left
  it was **0 on all 53** — i.e. the client's own poll had cleared the byte on every
  tick (the unfocused case) and the probe's write is what kept the attack running;
* **56 of the player's own projectiles registered hits** (`ProjHit`, `playerproj=1`).

So the feature is proven end to end on the live client: the write lands, the
client's own selection runs, its own attack path consumes the held input, and its
own shots connect. What the run does *not* prove is attribution of the aim angle
per shot (the client's target witness is present but the per-shot bearing is not
logged); the natural next measurement is to read the target's position and the
`Projectiles` spawn angle together, which would also make the "shots bend toward
the target" claim a number rather than an observation.

One operational limit measured the same day: the client's menus cannot be driven
from outside — synthetic clicks on `Play` at the character screen do not take
(GamePilot's clicks and keyboard both worked on the main menu, and stopped being
acted on at the character screen), so a live run still needs one click from the
operator before the probe has a world to read.

**Not proven, and not expected**: a live `GmKicked` absence. Aiming is a client-side
angle a player could produce with a mouse, and firing is the client's own input
byte, but no `--aim` session has been run against the relay yet.

---

## 6. Failure branches, and what each means

| symptom | meaning | next step |
|---|---|---|
| `aim state=0` and no `aim:` line | `aim=1` did not reach the probe (ini in the DLL's directory, or a typo; the `aim=` header line at start-up says what was parsed) | fix the ini; the probe does not hot-read it |
| `aim: REFUSED` | the offset does not hold an AimAssist on this build | re-derive: `nmap callers 0x45b350` → the `UpdateTarget` call, `nmap callees` → `FindTarget`, and read the `[player+off]` that feeds `*pi/20` (§2.1) |
| `aim state=1` but `target=0x0` with enemies visible | `Prefs.enable_aimbot` is off (the console option is the gate), or the weapon's range/priority filters every enemy | `Set-AimbotSetting.ps1` (game closed) and check the in-game Auto-Aim option |
| `target=0x…` but shots do not bend | the `Player.Shoot` path is not using the target (weapon has no projectiles / is a laser or sweep / the client is in a tutorial world) | read the outbound `Projectiles` spawn angles against the target bearing; the wire is the witness |
| `fire state=1`, `writes>0`, `attacking=0` | the client's own gates refused it: dead, knocked up, cutscene, spirit transfer, or a menu had focus | expected in those states; the write itself is fine |
| no `fire:` or `aim:` line at all | the integrator hook did not install (`hook=0` or `hook: ... failed N` in the log) | the hook runs from `hook=1`; without it there is no per-tick actuator |

## 7. Why not hook `FindTarget`?

Because the detour is the part that needs the most maintenance and buys nothing
here. The 5.8.2 module hooked `FindTarget` because the JIT build had to replace the
selection to escape the cone; on this build the cone is one float, and the client's
selection (priority, invulnerability, the near-radius rule) is better than a
reimplementation. The only behavioural difference is the priority mode: this
install's `aimbot_priority_mode` is 3, so the client's own third selection order is
what runs, and `AimAssist` does not change that. If a "closest" or "highest hp"
order is wanted, set `aimbot_priority_mode` in the same settings store (0 is
closest); a native replacement of `FindTarget` remains possible — the address is in
§2.1 — but it is not needed for a full-circle aimbot.

## 8. One side effect, stated plainly

The `enable_aimbot` setting is the in-game options-menu aimbot toggle, and the game
persists it. This feature does not change it at runtime; it only refuses to work
when it is off. `Set-AimbotSetting.ps1` makes the change explicitly and reversibly
(`-Disable`, plus a timestamped `.bak`), and refuses while the client is running.

Firing has its own side effect: with `fire=1` the byte is held every tick, so the
character shoots *while focused too* — the client's own Auto-Fire option and the
mouse button are not consulted. That is deliberate (it is what an actuator is), but
it means `fire=1` is not a background-only mode. Use `fire=0` for focused play.
