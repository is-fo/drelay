# Calling the client's own functions — measured on 5.9.0, 2026-12-09

**Status: measured live, and it moves the character.** This page records the first time the
NativeAOT client was driven by **calling one of its functions**, rather than by synthesising
keyboard input. The function is the movement law (`World.hehe_EB2C…` in the 5.8.2 decomp,
`World.cs:12666`), found here without symbols, called from an injected DLL, and validated in
all four cardinal directions — once with the client focused, once with the client **unfocused
and logging `input gated`**.

The point is not "movement". It is that the *method* used to find and call that function
generalises: a known data field, a hardware watchpoint, a disassembly of the two instructions
the CPU reports, a detour, and a call. That chain works for any client method whose address can
be reached this way, and it is the doctrine the project already wrote down — *call the function
the input handler calls* ([`PLAN-AUTOFARM.md`](../general/PLAN-AUTOFARM.md),
[`DODGE-ALGORITHM.md`](../general/DODGE-ALGORITHM.md)) — finally executed on the AOT build.

**Merged 2026-12-09 (`fd734d9`).** The direct-call work is now on `master`: the live
`cmdAngle`/`cmdSteer` seam no longer uses `SendInput`, `ControlThread` is bookkeeping only, and
the integrator detour is the actuator for `Steer-Live.ps1`, `Walk-To.ps1` and the dodge host.
Press-key code remains only in discovery and watch mode, which use it to *find and calibrate*
`MoveAngle`; it is not on the live path.

---

## 0. The answer in one page

```powershell
# 1. build and inject the probe (it hooks QPC, send/recv and the movement integrator)
.\hook\tools\native\StateProbe\build.ps1
.\hook\tools\native\StateProbe\Test-StateProbe.ps1          # 22 checks, no game
#    ini next to the DLL: frameriva=0x6e91a1, hook=1, hookrva=0x45b350, live=1
.\hook\tools\agent\Enter-World.ps1 -DllPath .\hook\tools\native\StateProbe\bin\DrelayState.dll

# 2. drive it -- no keyboard, no focus requirement
.\hook\tools\agent\Drive-Live.ps1 -Read
.\hook\tools\agent\Drive-Live.ps1 -Drive -Angle 1.5708 -Seconds 2
.\hook\tools\agent\Drive-Live.ps1 -Call  -Count 60 -Angle 0
.\hook\tools\agent\Drive-Live.ps1 -Cardinals -Seconds 1.2     # all four, wall-aware
```

Both modes are keyboard-free:

| mode | what happens | why it is not "just" a memory write |
|---|---|---|
| **drive** (`cmdSteer`) | at the *movement integrator's entry*, the probe writes `GameInput.MoveAngle/Moving/MoveSpeed` for the commanded heading and then lets the client's own call run | the write is delivered at the exact point the client's movement law reads it, per logic tick; no key, no focus, no `SendInput` |
| **call** (`cmdCall`) | no per-tick write at all: the frame anchor sets the input, **invokes the integrator itself** through the trampoline with a chosen `dt`, then clears `Moving` | any displacement is produced by *our* call; the client's own tick in the same frame reads `Moving = 0` and does not move |

Measured, on the live 5.9.0 client (hash `e2566c0f…`, the pinned build):

```
# focused, drive, 1.5 s each
W (+Y)  commanded 1.5708  moved 9.074  actual 1.5708  residual  0.0000
D (+X)  commanded 0        moved 3.895  actual 0        residual  0.0000
A (-X)  commanded 3.1416   moved 6.425  actual 3.1416   residual  0.0000
S (-Y)  commanded 4.7124   moved 9.395  actual -1.5708  residual -0.0460   (wrap; see §5)

# unfocused -- client's own log line: "[Focus] Foreground taken by zen (pid 4836): input gated."
W (+Y)  moved 1.076 ;  D (+X) moved 0 (wall) ;  A (-X) moved 3.054 ;  S (-Y) moved 8.589

# explicit calls, unfocused
requested 60, made 60, commanded 4.7124, moved 8.322, actual -1.5708, residual 0.0000
requested 90  made 81  commanded 1.5708, moved 11.765, actual 1.5708, residual 0.0000
```

Evidence directories (scratch, `hook/obj/native/`): `direct-20261209-0240` (final, focused +
unfocused + calls), `direct-20261209-0210` (first focused drive + call), `direct-20261209-0145`
(the position watch that found the integrator), `direct-20261209-0130` (angle watch + object dump).

---

## 1. Why keyboard input is the wrong actuator

The other session's approach — synthesise W/A/S/D with `SendInput` — works, and it is how the
first steering validation was done, but it is the weakest link in every test:

1. **Focus gate.** `DesktopInput.Update` returns early when the window is not focused and forces
   `Moving = false` (`INPUT-ACTUATION-SPEC.md` §2, §5). The DSH GUI or any browser takes the
   foreground between tool calls, so a run can silently stop steering. Measured this session:
   `[Focus] Foreground taken by zen (pid 4836): input gated.`
2. **A held key is required.** The poll only assigns `MoveAngle`/`MoveSpeed` *while* a movement
   key is held, so the probe had to hold a key for the whole test — and the character then walks
   because of the key, not because of the command.
3. **A chat box eats WASD.** The old `Enter-World.ps1` clicked an empty world spot for exactly
   this reason; the direct actuator does not use the keyboard and no longer clicks.
4. **It is not what the hook needs to do.** The autododge has to steer on its own schedule, from
   inside the game, focused or not; a synthetic key is a detour through the OS.

Writing the three input fields is the documented fix (`INPUT-ACTUATION-SPEC.md` §3–§6), but the
5.8.2 relative layout for `Moving`/`MoveSpeed` **did not transfer** to 5.9.0, and the AOT metadata
does not carry the game's types (`nmap aot-find GameInput` → `ABSENT`; 1 273 `DarzasDominion`
types survive, none of them the input class). So the offsets had to be measured, and the tool that
measures them is the subject of this page.

---

## 2. The method — known data → code → ABI → detour → call

This is the reusable part. It needs no symbols, no decompiler and no offsets from an older build.

### Step 1 — one validated data address

You need a field you can *prove* is the thing you think it is. Here it was already available: the
behavioural scan proves `MoveAngle` by pressing W, then A, then S and keeping only the float that
changes by exactly ±π/2 each time (`StateProbe`'s `delta` path). No layout, no guess — the client's
own behaviour is the witness.

Any other validated field works the same way: the player position (agrees with the client's `Move`
packets), health (agrees with `GmHealthUpdate`), a projectile position.

### Step 2 — hardware watchpoint: data → code

The CPU can tell you which instructions touch an address. `StateProbe` arms **Dr0–Dr3** on the
discovered addresses (read/write, 4 bytes) for a short window, catches
`EXCEPTION_SINGLE_STEP` in a vectored handler, and records `Rip` plus the register file for every
distinct site:

```
watch start: 3 address(es) for 2000 ms
watch done: 1092 hit(s), 6 distinct site(s), 54 thread-arms last pass
watch site addr=0x7ff6379fb52b hits=182 code=e8 90 67 c9 ff eb 42 48 8b 93 e8 03 00 00 f3 0f 10 82 b8 08 00 00 …
watch regs addr=0x7ff6379fb52b rax=… rbx=… rcx=0x0 rdx=0xb rsi=0x22bc4c8398c rdi=0x1 …
```

The sites fall into two kinds, and the hit *rate* separates them: one per frame (the input poll,
≈90/s here) and one per logic tick (the movement law, ≈52/s here). The register file is what makes
the disassembly readable: `rsi` pointing at the discovered float says "this instruction reads it
through `[rsi]`".

Rules that are not optional:
- breakpoints are **per thread** — arm every thread, and re-arm while the window is open (a new
  thread does not inherit them);
- set **RF** in `EFlags` before continuing or the same instruction faults forever;
- **never arm the probe's own threads**, and never write the field while watching;
- keep the window short (§6).

### Step 3 — disassemble the reported instructions

Subtract the runtime module base to get an RVA, then read the image with the workbench:

```powershell
python hook\tools\native\nmap.py disasm 0x45b500 --stop 0x45b540
python hook\tools\native\nmap.py blocks 0x45bb78          # which function contains it
```

The operand displacement **is** the field's offset in the object, and the function prologue gives
the ABI. For the movement law this produced the whole layout in one reading (§3): `mov rbx,rcx`
sets `this = World*`, and the constant `0x184` in `add rsi,184h` is `GameInput.MoveAngle`.

### Step 4 — get `this`, and make the function callable

Detour the function (the probe uses MinHook from `hook/thirdparty/MinHook`, the same trampoline
library the old native hook used). At entry the first argument is the object the function was
called on — for the integrator, `World*` in `rcx`. MinHook keeps a trampoline, which is both "call
the original" and "a callable copy of the function".

```
hook: integrator 0x45b350 hooked, trampoline=0x7ff637590fc0
```

### Step 5 — call it, and let the client's own wire be the witness

Two placements, both on the game's thread:

- **at the function's entry** (`drive`): write the input fields, then run the original. The
  client's own tick does the moving, with our input. This is the correct replacement for key
  input and the phase the spec prescribes.
- **from the frame anchor** (`call`): set the input, invoke the trampoline with the arguments the
  client would pass (`dt = 1/60`), clear `Moving`. This is a genuine direct call: the displacement
  in that window is caused by it, and the client's own tick later in the frame sees `Moving = 0`.

The witness is the client's own `Move` (id `0x4a`) packet, which the probe already decodes:
position before/after, displacement, actual heading, residual. `Drive-Live.ps1` prints exactly
that, and `-Cardinals` repeats it in all four directions.

---

## 3. The measured 5.9.0 facts

Image `DarzasDominionGame.exe`, sha256 `E2566C0F1F6B6B4DC795DDCD5EBA1ABC91B9652E5F7690FE7A53CFFC1190FD3F`
(size 100 311 040). Offsets are **from the function's own disassembly**, not from the 5.8.2 layout.

| fact | value | how it was measured |
|---|---|---|
| movement integrator | RVA **`0x45b350`**, `0x45b350..0x45c168` (3 608 bytes, 693 instructions, 56 blocks) | the position write-watch named `0x45bb78`; `nmap blocks` gives the function |
| its ABI | `void (World* this /*rcx*/, float /*xmm1*/, float /*xmm2*/)` | prologue `mov rbx,rcx` / `movaps xmm6,xmm1` |
| `World` → `GameScene` | `+0x278` | `mov rax,[rbx+278h]` at `0045b4d1` |
| `GameScene` → `GameInput` | `+0x2D0` | `mov rsi,[rax+2D0h]` at `0045b4d8` |
| `GameInput.MoveSpeed` (float) | **`+0x170`** | `movss xmm7,[rsi+170h]` at `0045b4e7` |
| `GameInput.Moving` (bool) | **`+0x17B`** | `movzx edi,[rsi+17Bh]` at `0045b4df`, gates the angle branch |
| `GameInput.MoveAngle` (float) | **`+0x184`** | `add rsi,184h` … `addss xmm0,[rsi]` at `0045b4f6`, `0045b527` |
| `World` → `Player` | `+0x3E8` | `mov rdx,[rbx+3E8h]` before every position access |
| `Player` position | **`+0x148`** (x), `+0x14C` (y), `+0x150` (z) | **corrected 2026-12-09** from a live player-object dump (`projmem-20261209-024725`): `+0x148`=119.5, `+0x14C`=132.5, `+0x150`=0.0 against the client's own `Move` (119.50,132.50). The earlier reading here, `+0x14C/+0x150`, is one float late — it returns `(y, 0)`. See [PROJECTILE-MEMORY.md](PROJECTILE-MEMORY.md) §3.0. |
| frame anchor (live) | RVA **`0x6e91a1`**, ~90 Hz on this machine | QPC site census; the pinned `0x2c60e5` is **not called** on this build/GPU path |
| logic-tick rate | ≈52/s while in a world | watch-site hit rate (one hit per tick) |
| tile rate implied by a call | ≈0.139 units per `dt = 1/60` call | 60 calls → 8.322 units |

Two independent corroborations of the layout: the behavioural scan's third copy
(`0x…+0x184`) is exactly the field the integrator adds to the angle; and the disconnect between
`Moving` (`+0x17B`) and `MoveAngle` (`+0x184`) is why a "write `Moving` at `MoveAngle-10`" from the
5.8.2 decomp would have corrupted an unrelated field.

The annotated core of the integrator (`nmap disasm 0x45b4d1`):

```
0045b4d1  mov rax,[rbx+278h]              ; World -> GameScene
0045b4d8  mov rsi,[rax+2D0h]              ; GameScene -> GameInput
0045b4df  movzx edi,byte ptr [rsi+17Bh]   ; Moving
0045b4e7  movss xmm7,dword ptr [rsi+170h] ; MoveSpeed
0045b4ef  test edi,edi
0045b4f1  je 0045b532h                    ; not moving -> slide/knock-up angle
0045b4f6  add rsi,184h                     ; -> MoveAngle
0045b50f  movss xmm1,[r14+7Ch]            ; WorldRotation
0045b515  xorps xmm1,[1454FBAA0h]         ; -WorldRotation
0045b51f  addss xmm0,[rbp-14Ch]           ; + num (-pi/2 if effect 160, else 0)
0045b527  addss xmm0,[rsi]                ; + MoveAngle
0045b52b  call 00400F1CC0h                ; Angle.Normalize
```

---

## 4. What it unlocks

The same five steps answer the questions that have been blocking every other feature:

- **Portal / activatable** — `Portal.Activate(0)` (the worked example in
  [`HANDOFF-AGENT-HOOK-DEV.md` §7](HANDOFF-AGENT-HOOK-DEV.md), and `PLAN-AUTOFARM.md`) becomes
  findable by
  watching a portal's state field, or by walking the same disassembly from the activation pass.
- **Menu and UI actions** — the click path is already scriptable with `SendInput`; a direct call to
  the button handler removes the coordinate and focus fragility.
- **Casting / aiming** — the aim angle is a sibling field of `MoveAngle` in the same object; the
  `AutoShooting`/`Shooting`/`ShootAngle` fields are reachable from `GameInput` once its base is
  reachable (it is: `World → +0x278 → +0x2D0`).
- **The dodge** — steering no longer depends on a key or focus, which was the last environmental
  hazard in `PLAN-NATIVE-HOOK.md` §N4. The next session can drive from the solver with
  `cmdAngle`/`cmdSteer` and does not have to re-derive anything on this page.

What is *not* claimed: no kick was observed, but that is absence of evidence; the wire witness
here is the client's own `Move` decode, not the relay. The relay was running but its address
claims were not installed for this session, so it saw no traffic — a future run should claim
`18.145.161.25` and use the relay log as the second observer.

---

## 5. Wall handling (why every test tries four directions)

A commanded heading produces *no displacement* when the character is against a wall, even though
the write, the integrator and the wire are all correct. Measured here: with the client unfocused,
`D (+X)` moved 0.0 units while the other three moved. Therefore:

- the probe's `PickMovingKey` (used by the watch) tries W, A, S, D in turn and keeps the first
  direction that actually moves, reporting each attempt;
- `Drive-Live.ps1 -Cardinals` drives all four and marks each `Blocked` instead of concluding from
  the first one;
- a residual near ±π is a **wrap**, not an error: `Angle.Normalize` maps into `[0, 2π)`, so a
  commanded `4.7124` (3π/2) reads back as `-1.5708` when measured with `atan2` over a short
  displacement (`-0.046` residual above is a diagonal step, not a wrong heading).

---

## 6. Traps this session paid for

| trap | what happened | rule |
|---|---|---|
| **5.8.2 layout** | `Moving = MoveAngle-10`, `MoveSpeed = MoveAngle+4` did not verify; the real gaps are `-0x14` and `-0x09` | never copy a relative layout; read it out of the disassembly |
| **metadata is trimmed** | `nmap aot-find GameInput` → `ABSENT`; the game's types are gone, only data types survive | layout must be measured, not looked up |
| **discovery stalled twice** | the layout fast-path read ~1 000 candidate addresses and the discovery thread never logged again; the writer thread (which then owned discovery) went silent with it | `ReadField` validates the page with `VirtualQuery` first; discovery runs on its own thread; every step is logged and a watchdog names a stall (`discover STALLED at step N reading=0x…`) |
| **GC moves objects** | `ReadProcessMemory` on a watch address a few minutes later → `error 299` (partial copy); the object had been collected/moved | every address is valid for the run that derived it; dump in-process, immediately, or re-derive |
| **DR slots are per-thread** | the first arm pass only caught the game thread’s reads | arm all threads, re-arm while open, and set RF or the same instruction re-faults |
| **DPI (175 %)** | a DPI-unaware `pwsh` captured the window *behind* the game and clicked into it; `GetClientRect` said 731×411 for a 1304×784 window | `SetProcessDPIAware` before any window geometry; client area is 1280×720 at this window size; `Enter-World.ps1` asserts it and clicks client coordinates |
| **pwsh 5.1** | `[UIntPtr]$n` throws, `Add-Type -AssemblyName System.IO.MemoryMappedFiles` fails, no `BitConverter.Int32BitsToSingle` | `[UIntPtr]::new([uint32]$n)`, load `System.Core`, use `ToSingle(GetBytes(...))` |
| **one silent client exit** | a client died with no managed crash report after a long watch run | keep watch windows short (2 s), never write while watching, and treat a silent fault as unexplained until a minidump exists |
| **integrated GD IAT detours** | two DLLs hooking the same QPC slot would nest | one probe per process; restart rather than re-inject |

---

## 7. Re-deriving this on a new build

The image hash is the identity; a new build makes every number above a hypothesis.

1. **Frame anchor** — inject with `discover=0`, read the `site qpc … rate=` lines, pick the one at
   the frame rate (~90/s here). The pinned `0x2c60e5` is not guaranteed to be called.
2. **`MoveAngle`** — `discover=1`, `layout=0`; the delta scan prints `discover FOUND (delta)` and
   the `dump`/`dwords` lines. Three to seven copies survive.
3. **Watchpoint** — `watch=1`, `watchpos=4`, `watchposonly=1` finds the integrator from the player
   position (the position scan prints 80–700 hits; any one that a *store* touches is enough).
4. **Disassemble** — `nmap blocks`/`disasm` on the reported RIP, subtract the module base; read the
   displacements into `sceneoff`, `inputoff`, `angleoff`, `movingoff`, `speedoff` (ini keys; the
   defaults are the 5.9.0 values).
5. **Validate** — `Drive-Live.ps1 -Cardinals`, focused and unfocused; then `-Call`.

`known-build-aot.json` records the derivation (`derived.movement_function`, `derived.input_struct`)
so the next build's numbers are a diff, not a mystery.
