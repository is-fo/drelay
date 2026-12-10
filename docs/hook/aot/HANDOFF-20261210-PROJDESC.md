# HANDOFF 2026-12-10 — the live bullets' disc, damage and ownership: read where they live

**Branch:** `feat/autododge`. **Supersedes** the `Descriptor read` block of
`HANDOFF-20261209-PROJMEM-CONSUMER.md` §2.2, the `ProjDesc` row of
[`HANDOFF-20261209-DODGE-ALGORITHM-PORT.md`](HANDOFF-20261209-DODGE-ALGORITHM-PORT.md) §3,
and the previous revision of this file (the "four consecutive booleans + `Desc` 8 before +
`Damage` 40 before" anchor). That anchor **never worked live**, and the two runs of
2026-12-10 02:55/02:59 are the acceptance failure that this revision answers.

**Where this stands.** `drelayProjMem` is still block version 2 (48-byte records), but the
walk no longer reads a `ProjDesc`: it reads `Projectile.Radius`, `Projectile.Damage` and the
`HitsPlayer`/`PlayerOwned` pair **directly from the projectile node**, each at an offset it
discovers and re-validates on its own evidence. Offline: **83 probe checks, 45 host selftest
checks, 39 host script checks — 0 failed.** Not yet proven live: the next run is §5.

> **ACCEPTED LIVE 2026-12-10 11:41** (`dodgerun-projfields-20261210-114144`, tag `projfields`):
> all three `projfield` lines appeared and the `projmem state=` line carries
> `hits=0x55e own=0x561 dmgoff=0x510 radiusoff=0x328` on every armed walk, with `rad == count`
> on 241 of 314 walks (the rest are each bullet's first walk, which carries no velocity either).
> The remaining problem is in the decision, not the read: see
> [`HANDOFF-20261210-DISC-MARGIN.md`](HANDOFF-20261210-DISC-MARGIN.md), which measures 35 enemy
> hits against a chosen clearance of p50 0.046 u, and the 51 % of threat-carrying frames the
> solver never evaluated.

---

## 1. What the two 2026-12-10 runs actually showed

| run | tag / dir | what it played | verdict |
|---|---|---|---|
| radius | `projdesc1-20261210-025534` | dungeon, ~170 s | works a little, but **the disc was never read** |
| filter | `projfilter-20261210-025933` (+ probe log `dodgerun-projfilter-20261210-025834`) | dungeon, ~168 s | **still dodges its own shots** |

Both probe logs contain **zero `projdesc adopted` lines**, and every published bullet reads

```
projmem state=2 … rad=0 dmg=0 owner=0 ownknown=0 desc=0x0 size=0x0
```

on thousands of bullets (`spawns=` in the tens of thousands). So the anchor was never
adopted, and the host therefore:

* fell back to `--bullet-radius 0.16` for every disc (the real discs in those runs are
  `0.18`/`0.22`/`0.25` — see §2), which is why the radius run is only "a bit better";
* published `Damage = 0`, so the solver's escape gate could never fire;
* published `HitsPlayer = true` for every record (no owner bits), so **the player's own
  shots were dodged**. That is exactly the filter run's complaint.

The two runs also prove the player's own shots are **not on the wire** as spawns: the node
labelled `bullet-nowire` (never explained by a young 0x56 announcement) carries the player's
high rolled damage (358) and no `spawn` line at all. That fact is what the ownership
discovery now uses.

## 2. The measured layout (the dumps are the evidence)

Six distinct enemy bullets plus two independent dumps of a recycled node holding the local
player's own shot (the pooling client reused the address, so the same pointer changes class
mid-run — the dumps are labelled by content):

| node offset | type | field | evidence |
|---|---|---|---|
| `+0x314` | float | `ObjSize` | equals `Size.X`, a third `SetSize` copy |
| `+0x328` | float | **`Projectile.Radius`** | `0.180` / `0.220` / `0.250` for the size `0.9` / `1.1` / `1.25` types; always `0.2 * Size.X` |
| `+0x510` | int | **`Projectile.Damage`** | equals the young spawn's `dmg` (28/45/55/60/72/358 across dumps) |
| `+0x55C` | bool | `LocalSeedDerived` | `1` only on the client's own predicted shot |
| `+0x55E` | bool | **`HitsPlayer`** | `1` on all 10 wire-announced enemy bullets, `0` on both own-shot dumps |
| `+0x55F` | bool | `lockRotation` | always 0 in the dumps |
| `+0x560` | bool | `CriticalHit` | varies per shot — not an owner signal |
| `+0x561` | bool | **`PlayerOwned`** | `1` only on the two own-shot dumps; `HitsPlayer XOR PlayerOwned == 1` |
| `+0x562` | bool | `IsAbility` | always 0 |

**Why the old anchor could not work.** `Projectile.cs:111-139` declares
`… CriticalHit; ProjDesc Desc; bool HitsPlayer; bool lockRotation; bool PlayerOwned;
bool IsAbility;` — but the live NativeAOT image does **not** reproduce that order. It packs
the class's booleans into a hole near the end of the object (0x5c0 bytes) and reorders them,
and the 8-byte pointers live elsewhere. So `Desc` is not 8 bytes before `HitsPlayer`, and
`Damage` is not 40 bytes before it: there is no 8-aligned offset in the whole object where a
valid `Desc` pointer is immediately followed by a four-byte boolean run. Both runs dying on
that test is the proof.

`Radius` is also why the "disc" question is settled without the descriptor at all: the client
already stores the final disc on the object (`UpdateRadius`), including the affix and quality
factors, so `Desc.Size` is not needed.

## 3. How each field is discovered, and why a wrong pin cannot hide a threat

* **Radius** — a 4-aligned float `r` with `r == 0.2 * size`, where `size` is a float the SAME
  object repeats (`SetSize` writes `Size.X`, `Size.Y`, `ObjSize`). A candidate is adopted only
  after **two bullets with different sizes** agree on the offset. The live node also carries
  a repeated `0.5` next to a `0.1` (also a fifth!), so a rule that accepted one size would
  adopt the wrong offset; the offline fake reproduces that trap and the suite pins its
  rejection.
* **Damage** — an `int` equal to a young 0x56 spawn's `dmg`, at the same offset for **two
  bullets with different damages**. A constant field that happens to equal one shot's damage
  can never confirm.
* **Owner** — a byte pair `(h, h+d)`, `d ∈ 1..4`, where `b[h] ^ b[h+d] == 1` for every
  bullet, `b[h] == 1` for every bullet a young wire announcement explains (an enemy shot),
  and `(b[h], b[h+d]) == (0, 1)` for a NEW bullet **no** announcement explains — the local
  player's own client-predicted shot. The negative vote is only cast while the spawn ring is
  **not saturated** (fewer than 8 young records), so a dropped announcement cannot be mistaken
  for an own shot. The measured answer is `h = +0x55E`, `d = 3`.

Every read is then re-validated: radius in`(0.01, 5.0)`, damage in `(0, 65535)`, and the owner
pair must satisfy `HitsPlayer XOR PlayerOwned`. A stale pin — the 2026-12-09 outage — reads
`(0,0)` or `(1,1)`, publishes **no** owner bit, and the host keeps its conservative
`HitsPlayer = true`. The suite pins that exact case (`DRELAY_STATE_PROJHITS=0x160` against the
zero-filled fake).

All four offsets can be pinned so a later run reads them in its first armed frame:

```
projhits=0x55e   projown=0x561   projdmg=0x510   projradius=0x328
```

A pin is still validated per read, so pinning cannot resurrect the 2026-12-09 failure mode.
`projradiusk` (default `0.2`) remains the one numeric factor, and it is only used for the
discovery relation and the published `size = radius / k`.

## 4. The consumer (`ProjMemThreats`) — unchanged in behaviour, now fed

* `into.Radius = record.radius > 0 ? record.radius : --bullet-radius` — the client's own disc.
* `into.Damage = record.damage` — **arms the escape gate** (`DodgeSolver` sums
  `threat.Damage`; with `Damage = 0` a memory-sourced set could never fire `Escape`).
* `if (ownerKnown && !HitsPlayer) continue;` — the client's own exclusion (`Hit()` sends
  `HitsPlayer == false` to `HitEnemy()`, never to `HitCharacter()`), with the conservative
  reading when the pair is unknown.
* `speed`/`lifetime` in the record are now **reserved zeros**: the `ProjDesc` is not
  locatable, and `--lifetime` already covers the freeze horizon.

## 5. The next run

One `pwsh.exe` (PowerShell 7+) command: build the probe, run both offline suites, then start
the live capture and the dodge host on the memory sensor. Play a dungeon and **fire at the
enemies** — the player's own shots are the evidence the ownership discovery needs.

```powershell
pwsh.exe -NoProfile -Command "Set-Location 'G:\coding\javamapp\drelay'; .\hook\tools\native\StateProbe\build.ps1; if ($LASTEXITCODE) { exit 1 }; .\hook\tools\native\StateProbe\Test-StateProbe.ps1 -NoBuild; if ($LASTEXITCODE) { exit 1 }; .\hook\tools\DodgeHost\Test-DodgeHost.ps1; if ($LASTEXITCODE) { exit 1 }; .\hook\tools\agent\Start-LiveRun.ps1 -Tag projfields1 -Seconds 1200 -NoWait; .\hook\tools\DodgeHost\bin\Release\DodgeHost.exe live --dry-run --source mem --log hook\obj\native\dodge-projfields1.log"
```

**What to read afterwards, in order** (probe log `hook\obj\native\projfields1-<stamp>\state.log`):

```
projfield radius=+0x328 (0.180 = 0.2 * size 0.900, N sizes)      # disc adopted
projfield damage=+0x510 (wire damage 72, N distinct)             # damage adopted
projfield owner hits=+0x55e owned=+0x561 (N announced, M own)    # pair adopted
projmem state=2 … rad=K dmg=K owner=O ownknown=K hits=0x55e own=0x561 dmgoff=0x510 radiusoff=0x328
dodge … src=mem … radius=0.180 dmg=72                            # the host consumed it
DodgeHost read → fields version 2 hits … owned … damage … radius … / coverage … own-shots N
```

**Success:** the three `projfield` lines appear once each per process; `rad` and `dmg` track
`count`; `ownknown` equals `count`; `owner` is non-zero once the player fires; and the
decision log's `radius=`/`dmg=` carry real values (the disc replaces 0.16, and `Escape` is
now reachable).

**Failure branches, in the order they appear:**

1. `count>0` but no `projfield radius` → the repeated-size relation did not confirm on two
   different sizes (a zone with one projectile type only). Pin `projradius` from the
   `objdump bullet-*` dumps (`projdump=1` prints the whole 0x5c0 object).
2. `projfield radius` appears but the value looks wrong → check `projradiusk`; the log prints
   the size the disc came from, so `radius / size` is one division.
3. No `projfield damage` → the node's damage no longer equals the wire spawn's (a different
   roll placed elsewhere). Pin `projdmg` from a dump, or read the candidate offsets the
   `projfield` family does not print; the dump's `dmg` column is the ground truth.
4. No `projfield owner` → the negative class never appeared. The player's own shots are the
   only local predictions; if the run never fired, this stays undiscovered and the host keeps
   dodging its own shots. Pin `projhits=0x55e projown=0x561` once a dump has confirmed them.
5. Own shots still dodged with `ownknown=count` → the owner bits are read but the client's
   rule differs; `projread` prints `owner 0x..` per record, and `coverage … own-shots N` in
   the host's `read` output must be non-zero in a fight where the player fires.
6. The disc looks too big/small → `radius` is what the client's own hit test adds to the
   player's, so the correct comparison is `playerRadius + radius`; `--player-radius` is the
   other half.

## 6. The code, in one paragraph

`hook/tools/native/StateProbe/StateProbe.cpp`: the "Projectile field read" block (replaces the
descriptor block) — `PmFieldFill`, `PmVoteRadius`, `PmVoteDamage`, `PmVoteOwner`,
`PmSpawnForNode`, `PmFloatCopies`, and the four header offsets `hitsOff`(112)/`ownOff`(116)/
`damageOff`(120)/`radiusOff`(124); the state line publishes `rad dmg owner ownknown hits own
dmgoff radiusoff`; pins `projhits`/`projown`/`projdmg`/`projradius`. `StateHost.c`: `FakeNode`
rebuilt to the MEASURED layout (0x5c0, disc 0x328, damage 0x510, owner bytes 0x55C-0x562, plus
the repeated-0.5 trap), the spawn packet's position/damage patched per frame so the wire
announces what the node carries, `SH_OWNPROJ` now makes **every third** shot the player's own
and never announces it, and `SH_NOFIELDS` replaces `SH_NODESC` as the fail-open control.
`hook/tools/DodgeHost/ProbeMemory.cs`: `OwnOff`/`RadiusOff` read from 116/124,
`OwnerKnown = bit5`, `FieldValid = bit4`. `ProjMemThreats.cs`, `ProjRead.cs`, `DodgeLoop.cs`:
wording and the `fields` report line. Tests: `Test-StateProbe.ps1` (the three discoveries, the
own-shot contrast, the zero-filled owner control, the wrong pin, the no-fields fail-open),
`Selftest.cs` (unchanged behaviour, retitled checks), `Test-DodgeHost.ps1` (the version-2
`projread` fixture now uses the measured offsets).

## 7. Evidence

| path | what |
|---|---|
| `hook/obj/native/dodgerun-projfilter-20261210-025834/state.log` | the failing filter run: 18 full-class dumps, zero `projdesc adopted`, `rad=0 dmg=0 ownknown=0` |
| `hook/obj/native/projdesc1-20261210-025534/state.log` | the failing radius run: same, and the first `bullet-nowire` (own-shot) dump |
| `hook/obj/native/state-selftest/world.log` | offline: `projfield radius=+0x328 … 2 sizes`, `projfield damage=+0x510 … 2 distinct`, `rad=22 dmg=22` |
| `hook/obj/native/state-selftest/world-ownprojectile.log` | offline: `projfield owner hits=+0x55e owned=+0x561`, `owner=8 ownknown=22` |
| `hook/obj/native/state-selftest/world-pinhits-zero.log` | offline: a wrong `projhits` pin reads `(0,0)` and `ownknown=0` |
| `hook/obj/native/state-selftest/world-nofields.log` | offline: `rad=0 dmg=0 … radiusoff=0x0`, bullets still published |
| `hook/obj/DodgeHost/test-*/projread-v2.txt` | offline: `fields hits 0x55E owned 0x561 damage 0x510 radius 0x328` |
