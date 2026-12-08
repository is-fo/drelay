# NATIVE-MAP — the 5.8.3 NativeAOT image, as measured

**Date opened:** 2026-10-25. **Applies to:** `DarzasDominionGame.exe`, SHA-256
`ddc65ad6…372188`, 94 584 320 bytes (the build pinned in
[`known-build-aot.json`](../../../hook/known-build-aot.json) *when this page was written*
— the record has since been re-pinned to 5.9.0). **Status: N0 (the static
workbench, the launch question and the metadata) is answered and every number here is
reproducible from one command; the N1 probe has flown — injected into the live
game, 60 s of menu-state play, a 58.8 Hz frame cadence measured — and Gate 1's torture
loop has been attempted and **failed on the forcing call** (GATE1 §F12/F13), so what
remains is the observation series, not a forced one.** This is the forward map for
[PLAN-NATIVE-HOOK.md](PLAN-NATIVE-HOOK.md); it records what has been *measured*,
with the command that measured it, and nothing else. Where a spike has not run, the
section says so rather than guessing.

> **The installed client is now 5.9.0 (2026-12-08, `E2566C0F…FD3F`, 100 311 040 bytes, runtime
> 10.0), not the 5.8.3 this page maps** — via 5.8.4, which these notes were first written
> against. The mechanisms still hold — the IAT walk, the metadata container, the RTR sections,
> the QPC wrapper shape — and the GC fingerprints still match, but every pinned *address*
> moved. Both halves have since been re-derived on 5.9.0: the frame site `0x2c60e5` at 58.9 Hz
> and the Gate 1 anchors ([GATE1-GC-ROUTE.md](GATE1-GC-ROUTE.md) §F16: `RhpCollect 0x18383a0`,
> QPC wrapper `0x184a6e0`, counter via `-CountPtrRva 0x5ce7080`). On an unpinned build
> `Test-NativeTools.ps1` reports `NOT the pinned one` and **skips (not fails)** the pinned
> numbers — deliberately unlike the retired JIT fingerprint gate: `known-build-aot.json` is a
> calibration record, not a fail-closed identity check. Nothing else on this page has been
> re-verified against 5.9.0.

**To run one of the live spikes, read:** [NATIVE-OPERATOR-RUNS.md](NATIVE-OPERATOR-RUNS.md)
— the command for each run, what to do while it runs, and how to read what comes back.

**Read with:** [PLAN-NATIVE-HOOK.md](PLAN-NATIVE-HOOK.md) (the program),
[`hook/tools/native/README.md`](../../../hook/tools/native/README.md) (the workbench and
its usage), [CLIENT-MAP.md](../general/CLIENT-MAP.md) (the 5.8.2 shape — right about shape, wrong
about addresses).

**How to check this document is still true:**

```powershell
.\hook\tools\Test-NativeTools.ps1                 # 39 checks; pinned numbers are skipped, not failed, on a new build
.\hook\tools\native\N1Probe\Test-Probe.ps1        # the probe's mechanism, 12 checks, no game
python hook\tools\native\nmap.py info             # the §1 table of the plan, one command
python hook\tools\native\nmap.py aot-info         # the metadata blob: 76 scopes, 7 388 types
```

---

## 1. The image, reproduced

Every number here is `nmap info` / `nmap size-hist` output on the pinned build; the
plan's §1 table is the same set of facts and this is where they are regenerated.

| fact | value |
|---|---|
| file | 94 584 320 bytes, PE32+ x64, preferred base `0x140000000`, image size `0x5abb000` |
| entry point | RVA `0x16b7b70` — `sub rsp,28h; call 0x16b8490; add rsp,28h; jmp 0x16b79f0` |
| CLR header | absent (data directory 14 is `0/0`) |
| `.text` | RVA `0x1000`, vsize 23 986 808 |
| `.rdata` | RVA `0x16e2000`, vsize 65 451 196 |
| `.data` | RVA `0x554e000`, vsize 2 381 800 (1 847 296 stored) |
| `.pdata` | RVA `0x5794000`, vsize 1 581 180 → **131 765** `RUNTIME_FUNCTION`s, median **73** bytes |
| exports | **39** (`Brotli*`, `_kBrotli*`, `DotNetRuntimeDebugHeader` at `0x570f850`) |
| imports | KERNEL32 **206**, WS2_32 **29**, ADVAPI32 37, bcrypt 19, CRYPT32 21, ncrypt 7, USER32 **1**, 9 CRT stubs |
| CFG | `GuardFlags = 0x100` (`CF_INSTRUMENTED`), guard function table `0`, count `0` → not enforced |
| code inventory | 7 101 376 instructions decoded across `.text` |

Two facts the plan cites and this workbench now checks rather than repeats: the
graphics API is **not** in the exe's import table, and **`GetCursorPos` is not
imported by the exe at all** — only USER32!`…` (one import) is, which is why the input
anchor has to live in `mgruntime-dx12.dll`.

The instruction count is new, and it matters for effort: 7.1 M instructions is what
`xscan` walks in 17 s, which is why per-function analysis is cheap and whole-image
decompilation is not.

---

## N0.1 — the static workbench

**Question:** can a function be named, xref'd and disassembled reproducibly, offline?

**Answer: yes, on the iced-x86 path, and that path is sufficient.**

- `hook/tools/native/` exists and is the instrument: `pemap.py` (PE + `.pdata`),
  `xscan.py` (xrefs, disassembly, basic blocks), `census.py` (strings, clusters),
  `meta.py` (the AOT name heaps), and `nmap.py` as the front door. Usage is one page:
  [`hook/tools/native/README.md`](../../../hook/tools/native/README.md).
- Cost, measured on the pinned build: a full cross-reference scan is **17 s** and
  produces **4 218 552** references over **7 101 376** instructions; the cache is
  `hook/work/native/xrefs-<sha256>-<size>.npz` and every later query is instant. The
  cache key is the image hash, so a new build cannot silently reuse an old map.
- **Ghidra is not installed** (`GHIDRA_HOME` empty; the only JDK is 26, Ghidra 11.4
  wants 21). This is a deliberate deferral, not a gap in the answer: the iced path
  answers every N0 question, and a decompiler is only worth its install cost once a
  spike has a function it cannot read from its disassembly. The first candidate for
  that is the movement integrator in N2, and the trigger to install Ghidra is
  recorded here so the decision is not re-made each spike.

**What is not answered:** import time and RAM for a Ghidra headless import (never run).
One command when it matters: `analyzeHeadless <proj> native -import
<image> -postScript …` — the plan's own item N0.1.

## N0.2 — the call graph from an anchor

**Question:** given a return address captured at a native API, what is the containing
function, who calls it, and what does it look like?

**Answer: yes — and the anchor slots are now enumerated statically.** Four commands,
on any address: `nmap at` (who refers), `nmap callers` (who calls the containing
function), `nmap callees`, `nmap blocks` / `nmap disasm`.

The worked example is the plan's own first anchor, `QueryPerformanceCounter`:

```
$ python hook/tools/native/nmap.py at 0x16e2608        # the QPC import slot
5 reference(s)
    0x15eaaa9 (mem in func 0x15eaaa0)
    0x16589c1 (mem in func 0x16589b2)
    0x1658a1d (mem in func 0x16589b2)
    0x16b75b7 (mem in .text)          <- a shadow thunk, not a .pdata function
    0x16b84f9 (mem in func 0x16b8490)
```

and the wrapper a detour would sit on:

```
015eaaa0  sub rsp,28h
015eaaa4  lea rcx,[rsp+30h]
015eaaa9  call qword ptr [1416E2608h]      ; import KERNEL32!QueryPerformanceCounter
015eaaaf  mov rax,[rsp+30h]               ; <- the captured return address lands here
015eaab4  add rsp,28h
015eaab8  ret
```

**A finding that changes N1's first experiment.** The plan says QPC is "called by the
tick loop". Statically, it has **five** readers, and every one of them is runtime
infrastructure rather than a game frame:

| reader | what it is |
|---|---|
| `0x15eaaa0` | the six-instruction P/Invoke wrapper above (a general QPC→time helper) |
| `0x16589b2` | the runtime's timing primitive: QPC + QPF, a 64-bit `imul` by `0x431BDE82D7B634DB`, then a `pause` back-off loop bounded at 30 iterations, then QPC again — a **spin/sleep-until** helper, not a per-frame sampler |
| `0x1658970` | the same neighbourhood: `Thread.Sleep` (`SleepEx`, with a 1000 ms threshold and a `0x10624DD3` divide) |
| `0x16b8490` | `__security_init_cookie` (`0x2B992DDFA232` constant, `GetSystemTimeAsFileTime` + `GetCurrentThreadId` + `GetCurrentProcessId` + QPC) — once per process |
| `0x16b75b7` | a **shadow thunk** (`jmp qword ptr [IAT]`), the AOT compiler's stub for the import; not in `.pdata` at all |

So "QPC is called by the tick loop" is **unverified and doubtful**: QPC here is the
runtime's clock, read by a helper the game may or may not call once per frame, and by
the security-cookie initialiser exactly once. This does not kill the anchor — hooking
the *helper* at `0x16589b2` (or the thunk at `0x16b75b7`) is still a native transition —
but N1's probe should log **all** of them and let the 60 Hz cadence say which one is the
frame, instead of assuming QPC's own call rate is the frame rate. That is exactly the
kind of correction the plan expects to pay for with measurement.

The shadow thunks are a structural fact worth carrying: the AOT compiler emits a
`jmp qword ptr [IAT]` stub per imported function, **not described by `.pdata`**, so a
return address captured inside one resolves to no function. `nmap at` prints
`(mem in .text)` for those instead of inventing a containing function, and
`nmap function_at` refuses rather than guessing.

**What is not answered:** nothing structural. The return address of a *detour* on an
IAT slot is the instruction after the `call`, which is inside the calling function; the
probe in N1 is what turns that into a frame cadence.

## N0.3 — the metadata blob

**Question:** which types and members survive trimming, and is any of them an anchor?

**Answer: the container is intact and it is the opposite of a dead end — but not by
name.** The *names* are gone, which is what a string census sees; the *types* are not.
The NativeAOT `EmbeddedMetadata` blob is present, unpinned, and it carries **7 388 types
across 76 assemblies with their methods and field lists in declaration order**, of which
**2 298 are the game's own**. That is the 5.8.2 "layout prior" the plan asked for
(§1: "the type graph and the field declarations in order … that is a prior about
*layout*"), recovered from the shipped image for free.

### How it is found

`nmap aot-info`, on the pinned build:

```
RTR[0]  .rdata rva=0x5082d88  version 16.0  33 entries, 24 bytes each
blob      rva=0x16e2f00  3579656 bytes in .rdata
scopes    76: DarzaCore, System.Private.CoreLib, Newtonsoft.Json, … , DiscordRPC, …
types     7388
```

The path is the module's ReadyToRun header, not an export: `RTR\0` at
`.rdata 0x5082d88`, 33 section entries, and entry `id 313` is the metadata blob at
`0x16e2f00`, 3 579 656 bytes, starting with signature `0xDEADDFFD`. There is no
version field in the blob; the RTR header's **16.0** is what says .NET 10. The byte
format — compressed ints that are *not* ULEB128, length-prefixed UTF-8 with no NUL, and
low-bit-tagged record handles — is specified in
[`hook/tools/native/NATIVEAOT-METADATA.md`](../../../hook/tools/native/NATIVEAOT-METADATA.md)
and implemented in `hook/tools/native/metablob.py`.

**A correction to the first reading of this section**, kept because the mistake is
instructive. An earlier pass walked the *strings* and reported "the world types are not
there": `Player`, `World`, `Enemy`, `Projectile`, `PlayerId`, `Health`, `MoveAngle`,
`GameInput` all had zero occurrences in any dense name chain. That is still true and it
is also misleading — those names were **renamed**, and the types they belong to are all
present under names like `DarzasDominion.svuw94`. The other half of the same
misreading was the prefix: names looked "length-prefixed with twice the string length"
(`0x12` before a 9-character name). That doubling is the metadata's own integer
encoding — `dec_u` writes `value << 1` in its one-byte form — so the ad-hoc heap walker
had accidentally been decoding the right container with the wrong theory. One parser
later, the container answers the question the heap walker could not.

### What survives, measured

| assembly | types | |
|---|---|---|
| `DarzasDominion` | **1 173** | the game client |
| `System.Private.CoreLib` | 989 | |
| `DarzaCore` | **644** | the game's data/objects |
| `NLog` | 513 | |
| `DarzaGameNet` | **481** | the protocol |
| `Steamworks.NET` | 452 | |
| `MonoGame.Framework` | 240 | |
| `DarzasDominionGame` | 11 | the AOT entry assembly |
| … 68 more | | |

Of the 2 298 game types, 2 259 have obfuscated names (`DarzaCore.a4vz8a`,
`DarzasDominion.svuw94`) — the obfuscator renamed the type *and* its members, which is
why a name search finds nothing. What was **not** renamed is the important part for a
memory search: **the field and method lists, in serialization order, with counts**.

```
DarzaCore.pkhc3s           168 methods, 694 fields
    fields: jez8di, zhxh8t, h3b7v3, brmyaa, uyws14, fipbvy, UpgradeProgress, v96bvi,
            CharacterId, DroppedFor, Float, SubDesc, Traits, wfgtnw, …
DarzasDominion.svuw94      448 methods, 393 fields
DarzasDominion.lzl974        0 methods, 562 fields
```

The handful of readable member names (`CharacterId`, `UpgradeProgress`, `DroppedFor`,
`SubDesc`, `Traits`) are the ones the JSON/settings serializer reaches by name, which is
also why they were not renamed.

### What that is worth, and what it is not

- **Worth a lot for N2.** The plan's N2 is a memory search validated by the relay. A
  candidate object's field block can now be matched against a metadata type by *shape* —
  field count, the order of a few neighbouring fields, and the types a field list implies
  (a 694-field type is not the player; a class with a position triple, a health, a
  radius and a small method count is a candidate). That turns "search for a float
  triple" into "search for a float triple in a struct that looks like *this*", which is
  a much smaller space and a checkable hypothesis.
- **Not an address.** The metadata gives names and shapes, not `MethodTable*` values. The
  type → `MethodTable` mapping lives in the other ReadyToRun sections (ids 301–336); it
  was **not** parsed, and it is the next step if a spike wants "where is this type's
  vtable". Recorded here so nobody re-derives the census to answer that question.
- **Not the settings anchor, either, but the settings mechanism is real.** The 275-name
  table at `0x188e85e..0x188fa58` (`DrawTileBlend` … `EnableAimbot` … `Language`) is the
  `Prefs` type's field list inside this same blob, so `Prefs.enable_aimbot` is still
  reachable the way the 5.8.2 hook reached it — by name through the settings loader —
  while the *type* name itself is absent from the reflectable table.

**What is not answered:** the type → `MethodTable`/vtable mapping (sections 301–336),
and therefore no address at all. N0.3 answered the question it was given — *which*
types survive — and produced an unplanned asset in the process.

## N0.4 — launch and injection, measured

**Question:** why does a direct launch exit 0, and does a late `LoadLibraryW` injection
work?

**Short answers.**

1. **Exit 0 is the *launcher's* exit code, not the game's, and it is returned on the
   failure path too — so it diagnoses nothing.** `DarzasDominionGame.exe` is a
   **two-stage self-relaunching launcher**: the process a direct launch creates spawns a
   second process from the *same image with the same command line* (ppid = stage 1), then
   returns 0 about a second later. Every earlier observation of "direct launch exits 0,
   no window" is a statement about stage 1 only, and a second `DarzasDominionGame.exe` is
   what actually runs.
2. **The switch between "silent exit" and "reaches the graphics stack" is the appid, not
   a successful Steam connection.** With an appid available — `steam_appid.txt` in the
   **working directory**, or `SteamAppId` in the environment — stage 1 loads the renderer
   and gets as far as SDL. Without one it exits 0 in **0.85 s** having printed nothing.
   A *bogus* appid (`999999`) still gets as far as SDL, so the gate is the appid lookup,
   not `SteamAPI_Init`'s return value: hypothesis (a) is right that there is an early
   `return 0` on the Steam path, and wrong that the return follows an init *failure*.
3. **A copied-directory launch with `steam_appid.txt` gets two stages further and still
   fails, for an unrelated reason.** On this machine SDL platform init dies
   (`NoSuitableGraphicsDeviceException: Failed to initialize SDL platform!`,
   `SDL_Init failed: Haptic error CoCreateInstance`) and stage 2 puts up a
   `Darza's Dominion: Error` window. So the appid file answers the exit-0 question
   completely, and does **not** make the copy playable. The Steam-launched instance is
   operator-confirmed working, so the remaining difference is in Steam's launch
   environment, not in the appid.
4. **Injection works offline, end to end, and the two-stage launch is the one hazard the
   injector must handle.** `CreateRemoteThread` + `LoadLibraryW` was proved against a
   synthetic host with three independent witnesses (`hook/tools/native/NativeInject/`,
   `hook/tools/native/Test-Injection.ps1`). Injecting "the process called
   DarzasDominionGame.exe" without care hits **stage 1**, which exits ~1 s later: the
   module loads cleanly (test 3a below returns PASS) and the hook silently disappears with
   it. `NativeInject --settle <ms>` fixes that by refusing candidates younger than the
   launcher's lifetime (test 3b).

Everything below is on the copy at `hook\obj\native\launch-test\`; **the install directory
was never written to and its `.exe` was never started.** The copy is byte-identical to the
install (`Get-FileHash` on both, `ddc65ad6…372188`). The copy holds the 7 files (the exe
plus six natives) and not the install's `Content\` asset directory; that is not implicated
here — the launch dies in SDL before any asset is opened — but a copy meant to *play* would
need it.

### N0.4.1 — the image loads Steam at runtime, not from the import table

`pe_probe.py` on the installed exe: **18 imported DLLs, and `steam_api64.dll` is not one
of them**; there is also **no delay-import directory** (data directory 13 is absent). So
hypothesis (a)'s "check the import table" has a precise negative answer: Steam is reached
through the AOT P/Invoke loader, not the PE loader.

```
$ python hook\tools\pe_probe.py "…\DarzasDominionGame.exe"
machine     : 0x8664
sections    : 6  ['.text', '.rdata', '.data', '.pdata', '.rsrc', '.reloc']
numdirs     : 16
import dir  : rva 0x554A598 size 380
COM dir (#14): rva 0x0 size 0 <-- native only

=== imported DLLs (18) ===
  ADVAPI32.dll                   37 funcs
  CRYPT32.dll                    21 funcs
  IPHLPAPI.DLL                   10 funcs
  KERNEL32.dll                  206 funcs
  OLEAUT32.dll                    3 funcs
  Secur32.dll                     1 funcs
  USER32.dll                      1 funcs
  WS2_32.dll                     29 funcs
  … 9 CRT stubs, bcrypt, ncrypt, ole32
=== interesting imports (process creation / runtime loading) ===
  KERNEL32.dll:
      CreateProcessW          <- what the launcher spawns stage 2 with
      GetProcAddress
      LoadLibraryExW          <- the AOT DllImport loader's route to steam_api64.dll
```

What replaces the import-table entry is a name table and a runtime load. Byte scan of the
image (offsets are file offsets):

| offset | what it is |
|---|---|
| `0x18FEE47` | `NativeLibraryName` |
| `0x18FEE56` | `steam_api64` — **no `.dll` extension**, i.e. a `NativeLibrary`/`DllImport` name, not a linker import |
| `0x18FEE67` | `sdkencryptedappticket64` |
| `0x18F2478` | the Steamworks flat-API name block: `SteamAPI_Init`, `SteamAPI_Shutdown`, `SteamAPI_RestartAppIfNecessary`, `SteamAPI_RunCallbacks`, `SteamAPI_IsSteamRunning`, … |
| `0x4854EB4` | the resolvable-name table (`SteamAPI_RestartAppIfNecessary` at `0x4855EB4`) |
| `0x4855C60` | the sibling native-library table: `libHarfBuzzSharp`, `libSkiaSharp`, `mgruntime`, `sdkencryptedappticket64` |

So `SteamAPI_RestartAppIfNecessary` *is* in the image (three occurrences), and
`steam_api64.dll` *is* loaded — at **0.76 s**, from the working directory — but neither is
visible to a PE import walk. `steam_api64.dll` itself carries the classic contract in its
own strings:

```
D found.\nEither launch the game from Steam, or put the file steam_appid.txt containing the correct appID in your game folder.
steam_appid.txt        steam://run/%u
```

### N0.4.2 — what a direct launch actually does

Three instruments, all in `hook/tools/native/`: `Test-DirectLaunch.ps1` (exit code, window,
leftovers), `Trace-LaunchModules.ps1` (module timeline), `Watch-GameLaunch.ps1` and
`Read-ErrorDialog.ps1` (which process survives, and what it is showing).

**The exit code, measured.** `Test-DirectLaunch.ps1` starts the copy, polls for 30 s, and
kills anything foreign:

```
$ pwsh -File hook\tools\native\Test-DirectLaunch.ps1
dir       : G:\coding\javamapp\drelay\hook\obj\native\launch-test
appid file: none
steam     : running
spawned   : pid 12644
--- result ---
exit code : 0
elapsed   : 0.85 s
window    : never
foreign   : []
stdout    : <empty>
stderr    : <empty>
leftovers : none
```

```
$ pwsh -File hook\tools\native\Test-DirectLaunch.ps1 -AppIdFile 1895130
appid file: …\launch-test\steam_appid.txt = '1895130'
spawned   : pid 13992
--- result ---
exit code : 0
elapsed   : 1.13 s
window    : never
foreign   : []
leftovers : killing 1: 40628        <- stage 2, still running
```

**The exact observed exit code, both ways: `0`.** 0.85 s without an appid, 1.13 s with
one, no window on the process that was started, empty stdout and stderr in the no-appid
case. That is the measurement the plan asked for (§9 item 3) and it is the same number
every run.

**The process tree.** Watching every `DarzasDominionGame` process, not just the one
started:

```
spawned pid 41072 at 02:40:25.197
  t=0,75s pid=41072 ppid=41796  cmd: "…\launch-test\DarzasDominionGame.exe"
SDL_Init failed: Haptic error CoCreateInstance
  t=1,11s pid=45360 ppid=41072  cmd: "…\launch-test\DarzasDominionGame.exe"
SDL_Init failed: Haptic error CoCreateInstance
primary exit: 0
  exe (both) : G:\coding\javamapp\drelay\hook\obj\native\launch-test\DarzasDominionGame.exe
```

Stage 2's parent is stage 1, its image is the same file, its command line is **identical**
(no arguments are passed — hypothesis (b) is refuted), and stage 1 exits 0 immediately
after. An identical command line also rules out argv as the "I am the relaunch" signal;
stage 2 stays stage 2 while stage 1 stays stage 1, so the distinction is carried by
something inside the process (a named object or an inherited environment value), which N1
can find if it ever matters. What matters for N0.4 is only that **both stages exist**.

**How far each variant gets.** Union module timeline across both stages
(`Trace-LaunchModules.ps1`, 40 ms sampling):

```
########## no appid ##########
exit code     : 0        lifetime : 1.56 s     max modules : 78
  d3d12.dll        0,63 s     mgruntime-dx12.dll   0,76 s     steam_api64.dll  0,76 s
  dxgi.dll         0,64 s     libSkiaSharp.dll     never      dinput8.dll      never
########## steam_appid.txt = 1895130 ##########
exit code     : 0        lifetime : 1.55 s     max modules : 94
  d3d12.dll        0,70 s     mgruntime-dx12.dll   0,83 s     steam_api64.dll  0,83 s
  dxgi.dll         0,71 s     dinput8.dll          0,96 s     libSkiaSharp.dll never
```

Read together with the process tree, the sequence is:

| | no appid | appid present |
|---|---|---|
| renderer + Steam DLLs loaded | yes, by 0.76 s | yes, by 0.83 s |
| SDL platform init attempted | **no** — no `SDL_Init failed` line, no dialog | yes → fails |
| second process spawned | **no** | yes, at 1.1 s, identical image/argv |
| visible result | nothing | `Darza's Dominion: Error` window, alive |
| exit code of the started process | **0** | **0** |

So the early `return 0` sits between "renderer loaded" and "`Game` constructed": the game
builds its graphics backend, asks Steam who it is, does not get an answer, and returns
from `Main` with 0 — silently, with no dialog and no log line. That is hypothesis (a)'s
mechanism, located in time, with the refinement in point 2 above.

**What stage 2 is showing.** `Read-ErrorDialog.ps1` dumps the window and every child
control of the surviving process:

```
--- windows of pid 43220 at t=1,94s ---
WINDOW hwnd=0x7A0F50 visible=True class='DarzaCrashWindow' text='Darza's Dominion: Error'
   child class='Edit' text='Version: 5.8.3
OS: Microsoft Windows 10.0.19045
Arch: X64
Time: 2026-10-25 00:44:10Z

Microsoft.Xna.Framework.Graphics.NoSuitableGraphicsDeviceException: Failed to initialize SDL platform!
   at Microsoft.Xna.Framework.NativeGamePlatform..ctor(Game) + 0x13f
   at Microsoft.Xna.Framework.Game..ctor() + 0x455
   at Windows.hwduc8..ctor() + 0x13
   at Windows.pb1nse.pbyfkc(String[]) + 0x26e
'
   child class='Static' text='What were you doing before the crash?'
   child class='Button' text='Report'
```

Note what that stack also gives N1 for free: `Windows.pb1nse.pbyfkc(String[])` is `Main`
(obfuscated name), `Windows.hwduc8..ctor()` is the derived game class, and the two
MonoGame frames sit below it — **RVA-level anchors for the game's own class**, from a
window title, with no disassembly. The exception class and message are also the cheapest
possible "is this the build we pinned" check.

**The hypotheses, settled.**

| hypothesis | verdict | evidence |
|---|---|---|
| (a) Steam check → early `return 0` | **confirmed, with a correction** | no-appid launch dies at 0.85 s with empty stderr; `steam_appid.txt`/`SteamAppId` changes the path; `SteamAPI_*` names and `NativeLibraryName`+`steam_api64` are in the image; **but** a bogus appid still proceeds, so the gate is the appid *lookup*, not `SteamAPI_Init`'s result |
| (a′) `steam_appid.txt` is the classic cause | **confirmed as the gate, and it is CWD-relative** | `-AppIdFile 1895130` → reaches SDL, spawns stage 2. Same file with `WorkingDirectory = C:\Windows` → behaves exactly like *no* appid: silent, no SDL line, no child |
| (b) needs an argument or a working directory | **refuted for the exe, half-true for the appid file** | stage 2 is spawned with a byte-identical command line; the exe runs identically from any cwd, but `steam_appid.txt` is only found in the *current directory* |
| (c) single-instance mutex / existing process | **refuted** | two copies started 3 s apart both reached stage 2 and both stayed alive with their own `Darza's Dominion: Error` window; no process refused to start |
| (d) needs Steam's `-applaunch` environment | **refuted as the gate** | launching with `SteamAppId`, `SteamGameId`, `SteamClientLaunch=1`, `SteamOverlayGameId`, `SteamPath`, `SteamAppUser` set (values from `HKCU\Software\Valve\Steam`) reproduces the appid-file path exactly — and no further: SDL still fails |

**Does Steam need to be running?** Steam was running for every test in this section
(`Get-Process steam` → present, `HKCU\Software\Valve\Steam\ActiveProcess\pid = 20768`), and
the user's Steam client was deliberately **not** stopped to test the negative. What the
measurements do establish is the shape of the dependency:

- the game never reads the appid from Steam unless Steam launches it: on a direct launch
  the only sources are `steam_appid.txt` and the environment, which is why the no-appid
  case dies silently;
- stage 1 proceeds even when `steam_api64` cannot establish an identity (bogus appid
  `999999`, no `Caching Steam ID` line), so a *reachable, consenting* Steam client is not
  required to get past the appid gate;
- therefore the injector does not care whether Steam is running — **only the launch does**,
  and the plan's answer stands: start it through Steam (`steam://rungameid/1895130`) or
  accept that the copy will fail with the SDL dialog.

The SDL failure is *not* explained by any of this and is left open, with the one fact that
constrains it: it happens in the copied directory with the appid present, and the
Steam-launched instance is reported to work. Its message (`Haptic error
CoCreateInstance`) points at controller/haptic COM, which Steam's launch path could
plausibly change (Steam Input, overlay injection), but nothing here proves that.

### N0.4.3 — the injector, proved offline

`hook/tools/native/NativeInject/` — `NativeInject.cpp` (the injector), `Host.cpp` (a
synthetic target), `probe.cpp` (a DLL whose `DllMain` writes a line), `build.ps1` (vswhere
→ `vcvars64.bat`, the same toolset discovery `hook/build.ps1` uses; measured toolset:
`C:\Program Files\Microsoft Visual Studio\2022\Community`). Output goes to
`hook\obj\native\bin\`.

```
NativeInject.exe (--name <exe> | --pid <n>) --dll <path>
                 [--timeout <sec>] [--thread-timeout <sec>] [--settle <ms>] [--keep]
```

The chain is the plan's: **no early injection, poll for the process, `CreateRemoteThread` +
`LoadLibraryW`**. `LoadLibraryW` is resolved *in the target* by walking kernel32's export
directory with `ReadProcessMemory`, rather than assuming our own `GetProcAddress` address
is valid there. Three witnesses are reported, and the third is outside the injector's
control:

1. the remote thread's exit code = `LoadLibraryW`'s return value (an `HMODULE`, truncated
   to 32 bits by the thread ABI);
2. the module's base appearing in the target's module list, whose low 32 bits must equal
   witness 1;
3. the file `probe.dll`'s `DllMain` appends to `%DRELAY_PROBE_LOG%` — read inside the
   target, so it can only exist if the loader ran there.

**Test 1 — inject while the target is already running** (`Host.exe` sleeping, `--keep`):

```
  target pid : 31216 (waited 0 ms)
  kernel32   : base 0x00007FF864E60000 (target)
  LoadLibraryW: 0x00007FF864E80220 (resolved from the target's export table)
  own LoadLibraryW: 0x00007FF864E80220  (same base in both processes)
  remote buf : 0x000001DE519F0000 (112 bytes)
  remote tid : 42216
--- evidence ---
  remote thread exit code : 0x0ED10000  (low 32 bits of LoadLibraryW's HMODULE)
  module in target        : YES  probe.dll base 0x00007FF80ED10000 size 159744
  base low 32 bits        : 0x0ED10000 == thread exit code (match)
result: PASS
--- DRELAY_PROBE_LOG after inject (--keep) ---
  probe.dll ATTACH pid=31216 self=0x00007FF80ED10000 tick=2284548125
Host.exe exit code: 42 (expect 42)
--- after Host exited ---
  probe.dll ATTACH pid=31216 self=0x00007FF80ED10000 tick=2284548125
  probe.dll DETACH pid=31216 self=0x00007FF80ED10000 tick=2284553656
```

**Test 2 — inject, then let the injector unload again** (default `FreeLibrary`, a second
remote thread so `DllMain(DLL_PROCESS_DETACH)` is exercised, and the host survives it):

```
  remote thread exit code : 0x0ED10000
  module in target        : YES  probe.dll base 0x00007FF80ED10000 size 159744
  base low 32 bits        : 0x0ED10000 == thread exit code (match)
  FreeLibrary thread exit : 1 (1 = unloaded)
result: PASS
  probe.dll ATTACH pid=31076 self=0x00007FF80ED10000 tick=2284687500
  probe.dll DETACH pid=31076 self=0x00007FF80ED10000 tick=2284687609
Host.exe exit code: 42 (expect 42 -- still healthy after unload)
```

**Test 3 — the target relaunches itself, i.e. the game's actual shape.** `Host.exe` with
`DRELAY_HOST_RELAUNCH=1` creates a named mutex, spawns an identical copy of itself with the
same command line, and exits 0 after 1.2 s — the same pattern as the game, without the
game. Two processes therefore answer to `--name Host.exe`.

*3a, the control (no `--settle`), which is the trap:*

```
  target pid : 40744 (waited 0 ms)          <- this is stage 1, the launcher
  remote thread exit code : 0x0ED10000
  module in target        : YES  probe.dll base 0x00007FF80ED10000
result: PASS
NativeInject exit code: 0  (a PASS here is the hazard: the module
  loaded into a process that exits ~1 s later, so the hook would silently vanish)
  probe.dll ATTACH pid=40744 … tick=2284729234
  probe.dll DETACH pid=40744 … tick=2284730000     <- the launcher exited
```

*3b, with `--settle 1500`:*

```
  candidate pid 40744 skipped: age 638 ms < settle 1500 ms (self-relaunching launcher?)
  candidate pid 24952 skipped: age 599 ms < settle 1500 ms (self-relaunching launcher?)
  … 14 more skips …
  candidate pid 24952 accepted: age 1578 ms >= settle 1500 ms
  target pid : 24952 (waited 984 ms)
  remote thread exit code : 0x41F70000
  module in target        : YES  probe.dll base 0x00007FF841F70000 size 159744
  base low 32 bits        : 0x41F70000 == thread exit code (match)
result: PASS
  probe.dll ATTACH pid=40744 … (stage 1, from the control run)
  probe.dll ATTACH pid=24952 … <- the surviving stage
```

The surviving pid in 3b is stage 2 (`Host.exe stage 1 pid=40744 -> spawned … child
pid=24952`), and it is the process the DLL ended up in. **For the game this means
`--settle` must exceed stage 1's lifetime, which is ~1.1 s measured; 2000 ms is the safe
value, and it costs two seconds of a 30 s budget.** The alternative — trust the window
title — is strictly worse, because the window is exactly what stage 2 has not created yet
while stage 1 is still alive.

**Test 4 — the failure paths, measured rather than documented.**

```
$ NativeInject.exe --name NoSuchProcess-xyz.exe --dll probe.dll --timeout 2
process 'NoSuchProcess-xyz.exe' never appeared within 2 s      -> 2
$ NativeInject.exe --name Host.exe --dll C:\does\not\exist.dll
DLL not found: C:\does\not\exist.dll                           -> 1
$ NativeInject.exe --pid <exited pid> --dll probe.dll --timeout 2
pid 45564 never became alive within 2 s                         -> 2
```

**What this does and does not prove.** It proves the Win32 chain, the address resolution,
the DllMain round trip, the unload path, and the launcher-handoff hazard, on a target we
are allowed to break. It does **not** prove that the 5.8.3 image accepts a late
`LoadLibraryW` — that is a live-game experiment, deliberately **not** run here (the game
behaviour belongs to the session that owns the live runs), and the plan's N0 exit
criterion ("the game accepting a late `LoadLibraryW` injection") stays open by exactly
that one step. The injector is ready to perform it: `--name DarzasDominionGame.exe
--settle 2000 --dll <probe.dll>`, with `steam://rungameid/1895130` as the launch.

### N0.4.4 — what changes in the plan because of this

- **Injection is "wait for the window", not "start it ourselves".** Stage 1 is a launcher
  that dies; there is no stable process to attach to until ~1.1 s after the launch, and no
  window until after that. A poller with `--settle` is the correct shape, which is what
  the plan already assumed.
- **The launch decision is settled: let Steam launch it.** A direct launch cannot be made
  to work by the appid file alone on this machine (SDL fails), so "start it ourselves" is
  not an option worth designing around; `steam://rungameid/1895130` remains the entry
  point, and the injector attaches afterwards.
- **A free anchor for N1's static work.** The crash dialog's stack names `Main` and the
  derived game class at `+0x13`, `+0x455`, `+0x13f`, `+0x26e` offsets — three MonoGame/AOT
  frames for the cost of reading a window's text.
- **`--settle` is a permanent requirement, not a test detail.** It belongs in whatever
  poller N1 ships, and the number to beat is the measured 1.1 s stage-1 lifetime.

### N0.4.5 — the artefacts

| path | what it is |
|---|---|
| [`hook/tools/native/NativeInject/`](../../../hook/tools/native/NativeInject) | `NativeInject.cpp`, `Host.cpp`, `probe.cpp`, `build.ps1` |
| [`hook/tools/native/Test-Injection.ps1`](../../../hook/tools/native/Test-Injection.ps1) | the four tests above, with cleanup |
| [`hook/tools/native/Test-DirectLaunch.ps1`](../../../hook/tools/native/Test-DirectLaunch.ps1) | exit code, window, foreign-process guard |
| [`hook/tools/native/Watch-GameLaunch.ps1`](../../../hook/tools/native/Watch-GameLaunch.ps1) | per-instance lifetime, module count, `-SteamEnv` variant |
| [`hook/tools/native/Trace-LaunchModules.ps1`](../../../hook/tools/native/Trace-LaunchModules.ps1) | module-load timeline (where the launch bails out) |
| [`hook/tools/native/Read-ErrorDialog.ps1`](../../../hook/tools/native/Read-ErrorDialog.ps1) | window + child-control text of the surviving instance |
| `hook/obj/native/` | build output, logs, `launch-test/` (the 7-file copy), `inject-test/transcript.txt` |

No file under `E:\SteamLibrary` was created, modified or deleted; the install's `.exe` was
never started; the copy at `hook\obj\native\launch-test\` is the only game image executed.

## N1 — the frame probe, built and self-tested

**Question:** can we run our own code at 50–60 Hz inside the game's process without the
collector killing it, and did we find the real frame loop?

**Status: the instrument exists and its mechanism is proved offline; the live run has
not happened.** That split is deliberate — the mechanism is checkable without the game,
and Gate 1 is not.

`hook/tools/native/N1Probe/` is a probe DLL (`DrelayNativeProbe.dll`, 18 944 bytes) and
a synthetic host:

- it **rewrites the main module's IAT entry** for the watched imports rather than
  patching a function body. One 8-byte store intercepts every caller of that import in
  that module, nothing else in the process is affected, and the intercepted point *is* a
  native transition — the thing §3.2 wants a foreign frame inside. The IAT is walked by
  hand at run time, so no RVA is pinned and a new build needs no rebuild;
- the watched set is `QueryPerformanceCounter`, `QueryPerformanceFrequency`, `Sleep`,
  `SleepEx`, `SwitchToThread`, `GetTickCount64`, `GetSystemTimeAsFileTime`, `WSASend`,
  `WSARecv`, `send`, `recv`, `select` — the frame candidates *and* the two anchors §3.2
  names, so one run answers "what is the frame" and "what are the wire bytes";
- the hot path is a counter and a fixed site table: no allocation, no locks, no file I/O,
  no calls into the game. The first few `WSASend`/`WSARecv` payloads are hex-dumped (32
  bytes) because §3.2 also wants the bytes the client sends;
- every address is logged as an **RVA** (return address minus the module base), so a line
  goes straight into `nmap.py at`;
- it restores every slot on unload and says so in the log.

`Test-Probe.ps1` runs it against `ProbeHost.exe`, a host that calls the same imports at a
known rate and nothing else: 12 checks, all passing. The measured shape of a snapshot:

```
== t=5.0s (interval 5.0s) ==
qpc      KERNEL32.dll!QueryPerformanceCounter hooked hits=6438882 rate=1284393.5/s sites=2 unrecorded=0
    site 0x12c0  hits=322            <- the frame call site, ~64/s, printed first
    site 0x12db  hits=6446795        <- the host's deliberate spin site, ~1.3M/s
wsasend  WS2_32.dll!WSASend                 hooked hits=322 rate=64.2/s sites=1 unrecorded=0
    payload wsasend len=25 hex=66 72 61 6d 65 20 31 ...   ("frame 1 at …")
```

The rate, not the total, is the point: a cumulative count cannot tell a frame loop from
a startup helper, and `rate=…/s` plus `sites=N` can. The *order* is the other half — the
host carries a hot site on purpose, so a probe that printed sites in registration order
would show the spin site and hide the frame (that is the defect the live runs found; see
"Four later runs" below).

### The live run — 2026-10-25, menu state

The probe was injected into the running game (60 s, 13 snapshots; raw log:
`hook/obj/native/n1-probe-live-menu.log`). Two facts about the run itself:

- **the injection works on the real image** — Steam launched it, `NativeInject --pid`
  resolved `LoadLibraryW` in the target and the module appeared in the target's list, so
  N0's open exit criterion ("the game accepting a late `LoadLibraryW` injection") is
  **closed**;
- **the game runs elevated** (Steam is started as administrator on this machine), so an
  injector at medium integrity gets `OpenProcess` error 5. Injection needed an elevated
  shell; the run above was done from one. **Corrected on 5.8.4/5.9.0: the game is medium
  integrity (RID 3) when launched directly, and injection works from the calling shell's own
  token** (`HANDOFF-AGENT-HOOK-DEV.md` §3.1, §2.1 item 2).

What the 60 s of menu-state play measured:

| anchor | rate | shape |
|---|---|---|
| `QueryPerformanceCounter` | **321 000 – 518 000 /s** | one site, `0x8ac186` (inside `0x8ac040`), carries **~391 000/s** of it — a spin/timing helper. **Seven other sites sit at 58.8/s** (`0x90476e`, `0x8677a7`, `0x867887`, `0x5f53a1`, `0x22ef85`, `0x8ac07e`, and `0xd69572` at 2× that) |
| `GetTickCount64` | 315 000 – 512 000 /s | same story: `0x15e4054` (a 4000 ms cached-tick helper) carries ~391 000/s; `0xd03d2f` is 200/s, `0xcfc7a9` 30/s, `0xd01c52` 20–27/s |
| `Sleep` | 394 – 556 /s | a single site, `0xcf9771` — a wait loop, not a tick |
| `SwitchToThread` | 227 – 520 /s | a single site, `0xcf8436` |
| `SleepEx`, `GetSystemTimeAsFileTime` | 0 | not used by this build in menu state |
| `WSASend`, `WSARecv` | **0** | the session never authenticated — the wire anchors are untested |

**The plan's assumption is now measured and it was wrong in an instructive way.**
§3.2 said "`QueryPerformanceCounter` (called by the tick loop)". It is called by *everything*:
half a million times a second, dominated by a spin-wait helper. A detour that treated
"a QPC call" as "a frame" would run its body 391 000 times a second. What the data does
give is exactly what the spike needs — **a frame cadence of 58.8 Hz visible on seven
independent sites**, which is the 5.8.2 numbers' shape (the old `frameTick` ran at
53.8–60 Hz), and a hot anchor to avoid.

The other measurement worth recording: **≈56 million intercepted calls in 60 s with no
fault** — `QueryPerformanceCounter` and `GetTickCount64` alone put ~28 M each through the
trampoline, from inside the AOT process, and the game neither crashed nor hung. That is
the first evidence for §3.2's foreign-frame hypothesis, and it is **not** Gate 1: the
collector was never forced to collect under the detour. Gate 1 remains N1's torture loop
(eight runs × 650 forced collections), which needs the game and a person.

**Still open in N1:** the derived `Update` (the seven 58.8 Hz sites have no common direct
caller, so the tick has to be found from the stacks, not from the QPC call graph), the GC
torture, and one run with a character in a world so the wire anchors produce anything at
all.

### Four later runs, and the instrument defect they exposed

Four run directories were created the same night
(`hook/obj/native/n1-20261025-023246`, `-023439`, `-023629`, `-023849`); `-023439` never
produced a log, and the other three ran 60–120 s each against a game that **was**
connected: `WSASend`/`WSARecv` were live (0.2–1.9/s) and the payload dumps are TLS
records — `16 03 03` ClientHello/ServerHello at handshake, then `17 03 03` application
data — so the client's own protocol is TLS and the wire anchor sees ciphertext, not
packets (the relay sees plaintext because it terminates the TLS session).

All three reports said **`FRAME none`**. That contradicted §N1's seven 58.8 Hz sites, and
the contradiction was the *probe*, not the game:

- the probe printed **slots 0–7 in registration order**, not the eight most active sites,
  and the report could only see what the log printed;
- the site table was **capped at 64 slots and dropped silently** once full — the first
  version counted the call in `g_hits` and threw its return address away;
- the three runs reached the cap (`qpc sites=64` in all three, `tick64` 33–42), while the
  02:11 menu run had only 44 sites in total and happened to register the seven frame
  sites *first*. That is the whole of the difference: in a busy process the first eight
  return addresses are initialisation code, and the 58.8 Hz sites were ranked 9th or
  later — or lost to the cap.

Fixed in `DrelayNativeProbe.cpp` and `probe_report.py`:

| defect | fix |
|---|---|
| printed slots in registration order | prints every site whose rate is in the 15–300/s band (one call a frame, or two or three), then the hottest of the rest, 16 lines maximum |
| 64-slot table, silent overflow | 512 slots behind an open-addressed index (1021 buckets), and an **`unrecorded=`** counter per anchor that names the calls whose return address got no slot |
| report could not tell "absent" from "unlisted" | the anchor table now prints **seen / listed / unrecorded**, and a `FRAME none` verdict says when the site list was a selection |

The self-test gained the case the live runs failed: `ProbeHost` now has a second `QPC`
call site inside a spin loop (~1.3 M/s) and one frame call site (~64/s), so
`Test-Probe.ps1` (12 checks) asserts that a hot site does not hide the frame site. The
old log can be re-read to see the defect in one line: `qpc … seen 64, listed 8`.

What the three runs *do* establish, in place of a frame verdict: the TLS payload shape
above, the wire-caller RVAs (`WSASend` 0xc639c6, `WSARecv` 0xc63844, one caller each), and
that a 120 s run in a busy state is now the format the probe can actually answer from. The
frame question is **re-opened, not answered** — nothing in these logs says the tick is
missing, and nothing says where it is.

### The re-run: the frame, recovered (2026-10-25 03:07, menu, 120 s)

`hook/obj/native/n1-20261025-030702` is the first run with the fixed probe (same binary,
same menu state, `Run-N1Probe.ps1 -Seconds 120`, injection `result: PASS`):

```
qpc      KERNEL32.dll!QueryPerformanceCounter   55920.8/s    seen 98  listed 16  unrecorded 0
FRAME    56.1 Hz (median of 18 frame-rate sites)
```

- **98 sites seen, 16 listed, 0 unrecorded** — the table no longer saturates, and nothing
  was dropped: every count below is a measurement, not a selection artefact.
- **The 02:11 sites are all back** — `0x90476e`, `0x8677a7`, `0x867887`, `0x5f53a1`,
  `0x22ef85`, `0x8ac07e` — at 56.1/s, plus `0x8ac186` now at 56.0/s (in the 02:11 run that
  address carried 391 000/s: the same function is a frame *pacer* that spins only when the
  frame has time to burn, which is why the two runs disagree about it).
- **The frame is 56.1 Hz, and nine sites agree to ±0.9** over 23 of 24 windows
  (`0x90476e`, `0x8677a7`, `0x867887`, `0x8678e7`, `0x5f53a1`, `0x22ef85`, `0x8ac07e`, and
  two `0x13fb2xx` sites at 56.2). The three other rates in the log are **different loops,
  not noise**: a steady `0x88d800` at 46.9/s (±0.14) with no direct caller, a
  three-times-a-frame `0x1419840` at 168.8/s (±2), and two transients (`0x13fa460` 58.6/s
  and `0x1447f40` 48.2/s, each listed in one window only) that a median silently averages
  away. The 71.3/s `0x26b9a0` is spiky (σ 51) and is not a frame.
- **The per-frame call tree is now visible** (all 56.1/s sites):

  ```
  0x90a420 -> 0x904700 -> 0x904d70 -> 0x22eed0 -> 0x867770
                                              \-> 0x867860, 0x8678c0
  0x8ac040 -> 0x22e860 -> 0x867770            (0x8ac040 has no direct caller)
  0x5f5370, 0x88d800, 0x92b560                (no direct caller: indirect/virtual)
  ```

  The plan expected "the seven 58.8 Hz sites have no common direct caller". Measured, they
  *do* share ancestors: `0x904700` is both a frame site and the root of the
  `0x904d70 -> 0x22eed0` subtree.
- **`0x8ac040` looks like the game's frame driver**, and its offsets are N2 material: it
  writes the QPC tick to `this+0xC8`, loads the current object from `this+0xB8`, computes
  elapsed seconds from a double constant and calls `0x22e860(this=[this+0xB8],
  seconds)`, which builds a `GameTime`-shaped value and dispatches. A per-frame driver that
  is entered indirectly, at 56 Hz, is exactly an anchor — and `+0xB8` is a live pointer to
  the object the frame is about, in the first three minutes of static reading.

**What is still missing for N1's exit criterion:** the probe logs only
`_ReturnAddress()`, so "the derived `Update`, by three independent witnesses" — cadence,
a stack that repeats once per frame, and the virtual-dispatch shape — has only two of the
three. A backtrace variant (capture `RtlCaptureStackBackTrace` at one chosen site, once
every N frames, on the writer's side of the hot path) is the next increment, and it is
small.

The same session also closed the operator-script question: `hook/obj/native/n1-selftest`
(8 s, synthetic host in `--inject-me` mode) has `transcript.txt` ending `result: PASS` and
a `report.txt` with `FRAME 64.5 Hz`, so `Run-N1Probe.ps1` → `NativeInject` → probe →
report is verified end to end, against the host and (above) against the game.

### The Gate 1 prerequisite, measured

[NATIVE-OPERATOR-RUNS.md](NATIVE-OPERATOR-RUNS.md) §C proposes resolving `System.GC.Collect`
from "the ReadyToRun method map — sections `id 301`–`336`". Listing the image's 33 RTR
sections (`hook/tools/native/rtrsections.py`, RTR v16.0) shows that premise does not hold
as written:

| id | blob | what it is |
|---|---|---|
| 301 | `TypeMap` | type handle → `MethodTable`; no methods |
| 306 | `InvokeMap` | 781 867 B — reflection invoke thunks: (type, method slot) → code |
| 309 | `FieldAccessMap` | 350 194 B — **(type, field) → offset** |
| 313 | `EmbeddedMetadata` | 3 579 656 B — the type graph `metablob.py` reads |
| 327 | `BlobIdStackTraceMethodRvaToTokenMapping` | 487 634 B — the only RVA → method-token table |

- **`System.GC` survives in the metadata without `Collect`.** `nmap.py aot-type System.GC`
  lists exactly two methods, `AllocateUninitializedArray` and its local function. `Collect`
  was trimmed, so there is no method record to resolve to an address — section 301 is the
  wrong blob *and* the method is not there.
- Section 327 is the right idea and the wrong shape: its bytes are not a plain array of
  `(token, rva)` pairs (the first 64 bytes decode as noise under that reading), so it needs
  the stack-trace encoding from the runtime before it can be searched; and even then it
  maps code → token, so finding a method by name still needs a token that this image no
  longer has.
- Two sections are more valuable to the rest of the plan than to Gate 1: **309
  (`FieldAccessMap`)** contradicts §2's "reflection field access is dead" for the
  *reflectable* field subset — a `(type, field) → offset` table is exactly the derivation
  N2/N6 need, for the fields that survived trimming — and **306 (`InvokeMap`)** is how a
  reflected call's code address is stored.

Consequence for Gate 1: forcing a collection needs an entry point that exists. The two
candidates are (a) a *config* route — a small gen0 budget in the process environment so
the real collector collects continuously, with GC activity observed rather than forced,
and (b) static resolution of the allocator's collection slow path from `.pdata` + xrefs.
Both need a decision before a torture run can be written; neither is a parse of 301.
---

## What this document does not establish

- anything about the **live** process: module load order, thread roles, whether QPC or
  the timing helper is called per frame (N1's live step);
- that a detour survives the AOT collector — that is Gate 1, and it is N1's live step;
- whether `LoadLibraryW` into the real game is accepted — **answered since** (§N1: the probe
  was injected into the live image, so this criterion is closed for the 5.8.3 run; the
  injector's own proof is still synthetic);
- any **offset** into any object. N0.3's type graph gives *shapes* (field counts and
  order), never an address; the type → `MethodTable` mapping is unparsed;
- that the 5.8.3 *game logic* matches the 5.8.2 documentation. The metadata says the type
  graph is present under obfuscated names and the settings surface is unchanged; it says
  nothing about which type is the player, which is N2's job.
