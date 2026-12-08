# `hook/tools/native/` — the workbench for the AOT image

The 5.8.3 client is one 94 MB **NativeAOT** image with no symbols, no IL and no CLR
header ([PLAN-NATIVE-HOOK.md §1](../../../docs/hook/aot/PLAN-NATIVE-HOOK.md)). This is
the tool set that makes it answerable: what function is this address in, who calls it,
what does it read, which types did the metadata keep — and, in `N1Probe/`, what is
called per frame.

Most of the directory is **static**: it never starts the game, never attaches to it and
never writes to the image. The exceptions are named as such below: `N1Probe/` is the N1
instrument (a DLL injected into a process) and `NativeInject/` is the injector N0.4
needs. Nothing here modifies a game file.

## The instruments

| file | answers | needs |
|---|---|---|
| `pemap.py` | sections, data directories, imports, exports, the `.pdata` **function inventory** | nothing (struct only) |
| `xscan.py` | **cross-references**: `[rip+x]`, direct calls, in-image immediates, and pointers stored in `.rdata`/`.data`; plus disassembly and basic blocks | `iced-x86` |
| `census.py` | string/identifier census, exact-name search with context, dense-string-cluster detection | nothing |
| `meta.py` | **name heaps**: which strings form dense length-prefixed tables (the settings list, the obfuscator's pool, Steam's enums) | nothing |
| `metablob.py` | the AOT **metadata container**: every surviving type with its methods and fields, per assembly | nothing |
| `rtrsections.py` | every **ReadyToRun section** with its real name, size and RVA — `TypeMap` (301), `InvokeMap` (306), `FieldAccessMap` (309), `EmbeddedMetadata` (313), and the only RVA→method-token map (327). Answers "is there a method map in this image?" from the artifact instead of from memory | nothing |

`nmap.py` is the front door. One command per question, so a run's evidence is
reproducible:

```powershell
python hook\tools\native\nmap.py info            # the plan's §1 table, one command
python hook\tools\native\nmap.py size-hist       # the function-size distribution
python hook\tools\native\nmap.py imports --dll KERNEL32
python hook\tools\native\nmap.py at       0x16e2608          # who reads this slot
python hook\tools\native\nmap.py callers  0x15eaaa0
python hook\tools\native\nmap.py callees  0x15eaaa0
python hook\tools\native\nmap.py blocks   0x15eaaa0          # basic blocks, verbatim
python hook\tools\native\nmap.py disasm   0x15eaaa0          # annotated lines
python hook\tools\native\nmap.py strings  --section .rdata
python hook\tools\native\nmap.py find     EnableAimbot
python hook\tools\native\nmap.py meta-scan
python hook\tools\native\nmap.py meta-heap --at 0x188e85e
python hook\tools\native\nmap.py meta-lookup Prefs Player ProjectileCount
python hook\tools\native\nmap.py aot-info                    # the metadata blob: scopes, count
python hook\tools\native\nmap.py aot-types --all --members    # every type and its members
python hook\tools\native\nmap.py aot-find World Player Prefs
python hook\tools\native\nmap.py aot-type DarzaCore.pkhc3s
python hook\tools\native\rtrsections.py --image <exe>         # all 33 header sections, named
```

The sibling directories, which are *not* static and say so in their own READMEs:

| path | what it is |
|---|---|
| `Run-N1Probe.ps1` | **the operator run**: launch, wait past the launcher, inject elevated, record 60 s, report, close. One command; the guide is [NATIVE-OPERATOR-RUNS.md](../../../docs/hook/aot/NATIVE-OPERATOR-RUNS.md) |
| `Run-Gate1Probe.ps1` | **the Gate 1 operator run**: writes the harness ini, launches via Steam, injects elevated, records 120 s, parses `summary.txt`, closes; `-Runs 8` for the torture series, `-Variant alloc|callback` for the two plan-mandated variants. Takes `-FrameRva` from a `Run-N1Probe.ps1` report (required: the 5.8.4 update moved it). Same guide, §C |
| `probe_report.py` | reads a probe log and sorts every site into `FRAME` / `MULTIPLE` / `NOISE` / `PAYLOADS` — the part that is easy to get wrong by eye |
| `N1Probe/` | the N1 probe DLL and its synthetic host: which native API is called per frame, from where, at what rate (`Test-Probe.ps1`, 12 checks, no game needed) |
| `Gate1Probe/` | **the Gate 1 torture harness**: a second probe DLL that runs our code once per frame inside the QPC native transition, with `callsWithCollectionInFlight` per window, max-gap reporting, the collector's own gen0 counter read from memory (`collectioncount`, 5.8.4 `countrva 0x5821a58` — no call into the GC), the suspension triple, a `call` predicate kept as history, and opt-in alloc/callback variants (`Test-Gate1.ps1`, 42 checks, no game needed; flown live on 5.8.4 — GATE1 §F12–F14). Design: [GATE1-GC-ROUTE.md](../../../docs/hook/aot/GATE1-GC-ROUTE.md) |
| `Test-RunN1Probe.ps1` | the N1 operator script's own test, against the synthetic host in `--inject-me` mode (20 checks) |
| `Test-RunGate1Probe.ps1` | the Gate 1 operator script's own test, end to end against `Gate1Host.exe --inject-me` (43 checks) |
| `NativeInject/` | `NativeInject.exe --settle 2000 --name DarzasDominionGame.exe --dll <path>`: wait for the process, then `CreateRemoteThread` + `LoadLibraryW` resolved in the target |
| `Test-DirectLaunch.ps1`, `Watch-GameLaunch.ps1`, `Trace-LaunchModules.ps1`, `Read-ErrorDialog.ps1` | the N0.4 launch instruments — why a direct launch returns 0, and what the surviving instance does |

The image is discovered from `$env:DRELAY_GAME`, then the Steam install path, then
the repository root. `--image PATH` overrides all three.

**Addresses** may be an RVA (`0x15eaaa0`), a preferred-base VA (`0x14015eaaa0`), or
an export name. A return address captured from a *live* process is a runtime VA: the
image is ASLR-relocated, so subtract the process's module base first and pass the RVA.
`nmap at` will tell you which function it lands in.

## Requirements

```powershell
python -m pip install iced-x86        # only for xscan / nmap disasm / nmap at
```

`pemap.py`, `census.py`, `meta.py`, `metablob.py` and `rtrsections.py` are standard-library
only — deliberately, so the fact-checking half of the workbench never depends on a wheel being
present. Ghidra is **not** required for anything here (a decompiler is for the handful of
functions a spike chooses to read; see `N0.1` in the plan).

## The cross-reference cache

The first `xscan`/`nmap at` call on an image decodes all 24 MB of `.text` and scans
the data sections, and writes `hook/work/native/xrefs-<sha256-prefix>-<size>.npz`
(about 17 s and ~4.2 M references for the 5.8.3 image). Every later query reads the
cache. The key includes the image hash, so a game update cannot silently reuse an old
map. `--rebuild` forces a fresh scan.

Kinds, as `--kind` accepts them: `mem` (RIP-relative operand), `imm64` (a VA
materialised inline), `call` (a direct branch into the image), `rva32` (a 32-bit
immediate that lands in the image), `ptr64`/`ptr32` (a pointer stored in `.rdata` or
`.data`). The last two are noisy on purpose: they are what finds vtables and the AOT
type/method tables, and a query filters them by target.

## Two worked examples

**The frame anchor is real, and it has a wrapper.** `QueryPerformanceCounter` is
imported at IAT slot `0x16e2608`. Exactly five instructions in the image read that
slot, and one of them is a six-instruction P/Invoke wrapper:

```
015eaaa0  sub rsp,28h
015eaaa4  lea rcx,[rsp+30h]
015eaaa9  call qword ptr [1416E2608h]      ; import KERNEL32!QueryPerformanceCounter
015eaaaf  mov rax,[rsp+30h]                ; <- a detour's return address lands here
015eaab4  add rsp,28h
015eaab8  ret
```

That shape is what Spike N1 hooks: a native transition the collector already has stack
maps for. `nmap at 0x16e2608` lists every other reader of the slot, and
`nmap disasm` on each says what it is.

**But the slot is not obviously the frame.** All five readers are runtime
infrastructure — the wrapper above, a timing/spin helper at `0x16589b2`, `Thread.Sleep`
at `0x1658970`, `__security_init_cookie` at `0x16b8490`, and one shadow thunk — and only
the first two could plausibly be per-frame. So N1's probe watches QPC **and** `Sleep`,
`SleepEx`, `GetTickCount64` and the send path at once and lets the 60 Hz cadence say
which one is the tick, instead of assuming the call rate of one API is the frame rate.
That is `N1Probe/`, and its offline self-test is `N1Probe\Test-Probe.ps1`.

**The metadata is a type graph, not a name heap.** Two instruments, and the second
one is the answer. `nmap meta-scan` finds 16 dense length-prefixed string chains in
`.rdata`: fifteen are obfuscated six-character identifiers or Steam's enums, and one is
the 275-name settings list at `0x188e85e..0x188fa58` (`DrawTileBlend` … `EnableAimbot` …
`Language`). But a name chain is only what a *string* census can see, and the type names
were renamed. `nmap aot-info` parses the real container — the ReadyToRun header in
`.rdata`, section `id 313` — and gets **76 assemblies, 7 388 types**, of which
**2 298 are the game's own** (`DarzasDominion` 1 173, `DarzaCore` 644, `DarzaGameNet`
481), each with its method and field lists in serialization order:

```
$ python hook/tools/native/nmap.py aot-types --limit 3 --members
DarzaCore.pkhc3s    [DarzaCore]   168 methods, 694 fields
```

The names are obfuscated (`DarzaCore.pkhc3s`), so `World`, `Prefs`, `Projectile` and
`Enemy` are **absent** as names — but the *shapes* are all there, and a shape is what a
memory search needs: a candidate object can be matched to a metadata type by field count
and order instead of being guessed. N0.3's verdict, with the evidence and the correction
that produced it: [NATIVE-MAP.md §N0.3](../../../docs/hook/aot/NATIVE-MAP.md).

The byte format is specified in
[`NATIVEAOT-METADATA.md`](NATIVEAOT-METADATA.md) and implemented in `metablob.py`; it is
worth knowing that the integers are **not** ULEB128 and that record handles carry a type
tag in their low bits, because both mistakes fail silently (a wrong tag width yields
plausible-looking garbage strings, not an error).

## Checking the instrument

```powershell
.\hook\tools\Test-NativeTools.ps1        # 39 checks against the installed image
```

It pins the plan's §1 facts and the two worked examples above. On a **different**
image it reports `NOT the pinned one` and *skips* the pinned numbers rather than
failing them — the workbench is meant to survive a game update, and the thing that
must fail on a new build is a derivation, not a measurement. The build the numbers
were measured on is `hook/known-build-aot.json`.

Not covered here, by design: decompilation (use Ghidra headless if a spike needs it)
and the collector (that is N1's live run). The two directories that do touch a process —
`N1Probe/` and `NativeInject/` — are listed above and each has its own README and
self-test.
