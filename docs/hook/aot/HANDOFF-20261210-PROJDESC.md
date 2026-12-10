# HANDOFF 2026-12-10 — the live bullets' descriptor: collision disc and damage

**Branch:** `feat/autododge`. **Supersedes** the `Damage = 0` / `HitsPlayer = true` /
`--bullet-radius` paragraphs of
[`HANDOFF-20261209-PROJMEM-CONSUMER.md`](HANDOFF-20261209-PROJMEM-CONSUMER.md) §2.2 and the
`ProjDesc` row of [`HANDOFF-20261209-DODGE-ALGORITHM-PORT.md`](HANDOFF-20261209-DODGE-ALGORITHM-PORT.md)
§3. The reader/identity rules there are unchanged.

**Where this stands.** `drelayProjMem` is version 2: each record now carries the client's own
`Projectile.Radius`, the node's rolled `Damage`, the four ownership booleans, and — when the
cluster validates — `Desc.Speed`/`Desc.Lifetime`. The host consumes them: the collision disc
replaces `--bullet-radius` in `CouldReach` and the solver, `Damage` is the escape gate's input,
and `HitsPlayer == false` / `LocalSeedDerived` now drop the player's own shots the way
`TrajectorySampler.CannotHitPlayer` did. **Offline: 70 probe checks, 44 host selftest, 50 host
checks — 0 failed.** Not yet proven live: no run has adopted the real 5.9.0 offsets yet. That
is the next run, and §4 is the command.

---

## 1. What the decomp says, and which part is measured

| quantity | 5.8.2 evidence | how the walk gets it |
|---|---|---|
| `Projectile.Damage` | `int`, `Projectile.cs:113`, set from the spawn packet's `ushort` damage in `ProcessProjectileData` (`:908`); it is the rolled shot damage, not the desc's `MinDamage/MaxDamage` | node field, validated against the wire spawn's damage |
| collision disc | `Projectile.UpdateRadius` (`:1854-1873`): `Radius = (float)Desc.Size * 0.2 * Affix.ProjectileSize * QualitySize`; the client's hit test uses `entity.Radius + projectile.Radius` (`:1597`) | `radius = Desc.Size * 0.2` (config `projradiusk`) |
| `Projectile.Desc` | `ProjDesc` pointer, `Projectile.cs:129` | node field, 8 bytes before the ownership run |
| `HitsPlayer`/`PlayerOwned`/`IsAbility`/`LocalSeedDerived` | four consecutive booleans, `Projectile.cs:131-137` | node fields, anchored by `HitsPlayer XOR PlayerOwned` |
| `Desc.Size`, `Desc.Speed`, `Desc.Lifetime` | `double`s at the 5.8.2 offsets `0xD8`, `0x140`, `0x78` (declaration order, fields from `+8`; `Speed - Size = 104`, `Lifetime - Size = -96`) | Size is discovered; Speed/Lifetime derive from it |

**The constant that CLIENT-MAP.md §10.7 left open.** `hehe(1)` in `UpdateRadius` is the
*float* constant-pool entry = **0.2** (the *double* entry at the same index is 1.0, which is why
the resolved decomp looks like `* 1`). So the collision radius is a fifth of `Desc.Size`, not
equal to it. `--bullet-radius`'s 0.16 was therefore wrong for every bullet whose Size is not
0.8 — the collision disc the client actually uses is now read, not assumed.

**Why the offsets cannot simply be computed.** The 5.8.2 declaration order is reliable, but the
live base classes have moved: `Node.Position` is measured at `+0x148`, and `Projectile`'s own
start follows `GameObject`'s size, which the 5.8.2 arithmetic does not reproduce exactly. The
walk therefore discovers the anchor from the object itself (§2).

## 2. How the walk finds the anchor, without a name or a guessed offset

The NativeAOT image has no type names and no field metadata (`PROJECTILE-MEMORY.md` §1), so the
anchor has to be self-validating. Three properties do it:

1. **A byte run with the client's invariant.** `HitsPlayer`, `lockRotation`, `PlayerOwned`,
   `IsAbility` are four consecutive bytes; the client never sets `HitsPlayer` and `PlayerOwned`
   together, and always sets exactly one (`Hit()` dispatches on `HitsPlayer`, `HitCharacter`
   is the player branch). So the run is `b0,b1,b2,b3 ∈ {0,1}` with `b0 + b2 == 1`. A run of
   zeros — the 2026-12-09 zero-filled-offset bug — fails on purpose.
2. **Its neighbours.** `Desc` is an 8-byte-aligned pointer 8 bytes before the run; `Damage` is
   an `int` 40 bytes before it (`Projectile.cs:111-137`, declaration order). Candidate runs
   therefore step in 8-byte strides and must have `PmObjectMt(desc)` and a `0 < damage ≤ 65535`
   on either side.
3. **The wire validates it.** The node's damage must equal the damage of the young (≤0.35 s)
   spawn announcement it materialised at, within the same 1.5 u + 8 u/s tolerance the vote gate
   uses. Two agreeing bullets adopt the anchor:

   ```
   projdesc adopted hits=+0x160 desc=+0x158 damage=+0x138 (wire damage=45 dist=0.00 ...)
   ```

`Desc.Size` is then discovered from the object: `GameObject.SetSize` copies the size into
`Size.X`, `Size.Y` and `ObjSize` (`GameObject.cs:1610/1627`), so the descriptor's `Size` is the
double whose `(float)` value appears **at least twice** in the node. That match is voted across
bullets, and the derived `Speed` (`Size + 104`) is then compared with the bullet's **measured
velocity** — a wrong Size offset cannot survive that test:

```
projdesc size=+0xd8 (6 node copies, 2 bullets, 4 walks)
projdesc cluster ok size=5.000 speed=8.50 lifetime=2.50 measured=8.80 desc=0x...
```

`speed`/`lifetime` are published only after that check (`sizeOff` alone publishes `radius`).
Both offsets can be pinned once a run has reported them (`projhits`, `projdescsize`), so later
runs read them in the first armed frame.

## 3. The consumer (`ProjMemThreats`)

- `into.Radius = record.radius > 0 ? record.radius : --bullet-radius` — the client's disc when
  the read fired, the option otherwise.
- `into.Damage = record.damage` — **this arms the escape gate.** `DodgeSolver` sums
  `threat.Damage` over the unavoidable set and fires `Escape` only when the total exceeds
  `health * LethalFraction` (`DodgeSolver.cs:1493, 4078`). With `Damage = 0` a memory-sourced
  threat set could never trigger it.
- `if (ownerKnown && (!HitsPlayer || LocalSeedDerived)) continue;` — the client's own
  exclusion, in the same place `TrajectorySampler.CannotHitPlayer` applied it. Unknown owner
  (version 1, or no adopted layout) keeps the conservative `HitsPlayer = true`.
- sampling horizon: `min(--lifetime, Desc.Lifetime)` when the lifetime is known; the option is
  still the floor, so a longer descriptor value cannot manufacture danger.
- `DodgeHost read` prints `descriptor version 2 hits … desc … damage … size …` and
  `coverage N bullets radius N damage N own-shots N`; the per-threat decision line carries
  `radius=` and `dmg=`; `projread` prints the record's radius/size/damage/speed/life/owner.

## 4. The next run — the exact command

One `pwsh.exe` (PowerShell 7+) command: it rebuilds the probe, runs both offline suites, starts
the live capture and then the dodge host on the memory sensor. Play a dungeon while it runs;
the host exits when the client does.

```powershell
pwsh.exe -NoProfile -Command "Set-Location 'G:\coding\javamapp\drelay'; .\hook\tools\native\StateProbe\build.ps1; if ($LASTEXITCODE) { exit 1 }; .\hook\tools\native\StateProbe\Test-StateProbe.ps1 -NoBuild; if ($LASTEXITCODE) { exit 1 }; .\hook\tools\DodgeHost\Test-DodgeHost.ps1; if ($LASTEXITCODE) { exit 1 }; .\hook\tools\agent\Start-LiveRun.ps1 -Tag projdesc1 -Seconds 1200 -NoWait; .\hook\tools\DodgeHost\bin\Release\DodgeHost.exe live --dry-run --source mem --log hook\obj\native\dodge-projdesc1.log"
```

`Start-LiveRun` writes `hook\tools\native\StateProbe\bin\drelay-state.ini` with `projmem=1`,
`projfind=1`, `projdump=1`, launches/injects, and prints the probe log path
(`hook\obj\native\projdesc1-<stamp>\state.log`). The dodge host needs no game input.

**What to read afterwards, in order:**

```
projdesc adopted hits=+0xHHH desc=+0xHHH damage=+0xHHH (wire damage=N dist=…)
projdesc size=+0xHHH (K node copies, …)
projdesc cluster ok size=… speed=… lifetime=… measured=…          # the cluster is trusted
projmem state=2 … rad=N dmg=N desc=0xHHH size=0xHHH ok           # per-walk coverage
projmem bullets … ser=…                                            # identity, unchanged
dodge … src=mem … escape=… radius=… dmg=…                          # host consumed it
DodgeHost read → descriptor version 2 hits … / coverage N bullets radius N damage N
```

**Success:** `rad` and `dmg` track `count` (both equal to it, less any bullet whose desc is
null), `projdesc adopted` appears once per process, `projdesc cluster ok` prints a Speed within
~25 % of the measured velocity, and the decision log lines carry a real `radius=`/`dmg=` (a
memory-sourced threat set can now produce `Escape`).

**Failure branches, in the order they appear:**

1. `count>0` but **no `projdesc adopted` line** in a whole fight → the ownership run was not
   found. The `objdump bullet-first` block (the full `0x5a8` node) is the evidence; the two
   movable facts are the run's offset and the `Damage` delta. Re-run with `projhits=<off>` and
   `projdescsize=<off>` once read off the dump.
2. `adopted` printed but **no `projdesc size=`** → the Size double does not match the node's
   copies (an affix/quality factor, or a different `SetSize`), and radius stays 0 while damage
   still works. Pin `projdescsize` from the `bullet-desc` dump (`projdump=1` prints it).
3. `projdesc speed mismatch …` repeatedly → the Size offset is wrong (Speed is not the bullet's
   speed); radius would be wrong too, so it is not published as trusted.
4. `rad=0 dmg=0 desc=0x0` on every walk with bullets → `projmem` read is off, or the class
   learned is not the projectile class (the old failure, `projmem state=2 count=0`); check the
   `projfind`/`projgate` lines first.
5. A player's own shots are still dodged after adoption → the owner bits are read but the
   `owner` field is 0; `projread` prints `owner 0x..` per record, and `own-shots` in `read`
   must be non-zero in a fight where the player fires.
6. The collision disc looks too small/large → `projradiusk` (default 0.2) is the one constant;
   `read` prints `radius=` and `size=`, so the ratio is measurable from one run.

## 5. The code, in one paragraph

`hook/tools/native/StateProbe/StateProbe.cpp`: `PmRec`/`PmShared` v2 (48-byte records, the
discovered offsets at header 112/116/120/124), the "Projectile descriptor read" block
(`PmDescFill`, `PmSizeFind`, `PmDescFor`, `PmDumpBuffer`), the `0x5a8` node dump, the
`rad=`/`dmg=`/`desc=`/`size=` state line and `spawns` read while the descriptor search is open.
`StateHost.c`: `FakeNode` grew to `0x5a8` with the ownership run at `+0x160`, a fabricated
`ProjDesc` (`Size 0xD8`, `Speed 0x140`, `Lifetime 0x78`), `SH_NODESC` as the version-1 control.
`hook/tools/DodgeHost/ProbeMemory.cs`: version-aware record stride and the new fields;
`ProjMemThreats.cs`: radius/damage/owner/lifetime wiring; `ProjRead.cs` and `DodgeLoop.cs`: the
`descriptor`/`coverage` report and `radius=`/`dmg=` on the threat line. Tests:
`Test-StateProbe.ps1` (5 new checks + the `SH_NODESC` control), `Selftest.cs` (4 new),
`Test-DodgeHost.ps1` (the version-2 `projread` block).

## 6. Evidence

| path | what |
|---|---|
| `hook/obj/native/state-selftest/world.log` | offline: `projdesc adopted hits=+0x160 … (wire damage=45 dist=0.00)`, `size=+0xd8 (6 node copies)`, `cluster ok size=5.000 speed=8.50 lifetime=2.50 measured=8.80`, `rad=8 dmg=8` |
| `hook/obj/native/state-selftest/world-nodesc.log` | offline: no adoption, bullets still published, `rad=0 dmg=0 desc=0x0` |
| `hook/obj/DodgeHost/test-*/projread-v2.txt` | offline: version 2 decoded (`descriptor hits 0x160 …`, `radius 1.250 … dmg 40 … owner 0x11`) |
| `hook/obj/DodgeHost/test-*/read-live.txt` | offline: version 1 still reads (back-compat), memory source, key `0x300001457` |
