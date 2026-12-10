# HANDOFF 2026-12-10 — the disc read was not broken, the search was starved

**Branch:** `feat/autododge`. **Follows**
[`HANDOFF-20261210-DISC-MARGIN.md`](HANDOFF-20261210-DISC-MARGIN.md) and
[`HANDOFF-20261210-STEER-FRAME.md`](HANDOFF-20261210-STEER-FRAME.md), and answers the
operator's verdict on `dodgerun-lean20-20261210-200646`:

> "Dodges small projectiles very well but gets hit by almost all large projectiles (unless
> manually dodged). I am pretty sure the disc size detection doesn't work and is always
> defaulting to fallback."

**It was defaulting to the fallback — for the whole run — and the reason was accounting, not
the offsets.** `radiusoff=0x0` on all 242 walks: the probe never adopted a disc, so every
bullet was published with `radius = 0` and the host used `--bullet-radius 0.16` for a 0.45 u
boss shot. That is exactly the reported symptom (small shots 0.18 ≈ 0.16, large ones 3x too
small). The one-size-only failure mode was already known and documented ("two bullets with
different sizes must agree"); what was not known is that the search could **run out of
budget before it ever saw the second size**.

Offline after the fix: **probe 0 failed** (including a new starvation control), host suite
unchanged.

---

## 1. The evidence in the run

```
projmem state=2 … rad=0 dmg=19 … dmgoff=0x510 radiusoff=0x0     (242 of 242 walks, t=1 … 228 s)
projfield damage=+0x510 (wire damage 70, 2 distinct)            (t≈30 s)
projfield owner  hits=+0x55e owned=+0x561 …                     (t≈30 s)
projfield radius=…                                              (absent, for the whole run)
```

The timing is the whole story: the memory walk published its **first bullet at t=28 s** (the
character had just entered the dungeon; `count=19` that second, 51 the next, 73 the next), and
`Damage`/ownership adopted at **t≈30 s**. `PM_RADIUS_SCANS_MAX` = 600 reads at 4 per walk is
~150 walks ≈ **2.5 s**, so the disc window opened at t=28 and closed at t≈30 — while the fight
the operator judged (large boss shots, t=140 … 210) was still two minutes away.

`Damage` and the ownership pair adopted; the disc did not. So the node, the class, the
MethodTable and the read path were all fine — only the radius search came up empty, and it
came up empty *silently* (the absence of a log line was the only evidence, which is why the
operator's reading was "it doesn't work").

Why 600 reads is not 600 witnesses:

* the walk examines at most `PM_FIELD_BUL_LIMIT` = **4 bullets per walk**, in list order —
  the same first four nodes on every walk until they die;
* **one bullet is evidence for one size only** (its own), so a re-read of a node that has
  already voted cannot raise `g_pmVoteRadius[off]` again;
* the budget was incremented **per read**, so 600 reads at 4 per walk ≈ **150 walks ≈ 2.6 s**
  of live play, spent on a handful of nodes of the opening volley;
* if that handful were all one projectile type (the small shots that dominate early), the
  two-size rule could never confirm, and the window closed for the rest of the session.

Corroboration: **every successful adoption logged today says "2 sizes" — the minimum** —
including the six that "worked". The search was always a lottery on what the first few
bullets happened to be, and **four of the ten runs that reached a dungeon lost it**
(`projfields1` 04:38, `projmargin` 13:33, `projmargin` 16:19, `lean20` 20:06).

## 2. What changed

`hook/tools/native/StateProbe/StateProbe.cpp`:

* **the budget is per DISTINCT bullet.** A `PM_RADIUS_SEEN` open-addressed node set
  (2048 entries, 8-probe) makes each node vote once; `PM_RADIUS_SCANS_MAX` rose 600 → 20 000
  *distinct* bullets. At 4 new bullets per walk that is ~1.5 min of live play, and the
  per-walk cost is unchanged because the limit is still 4 reads.
* **the per-walk limit is billed only when a node is actually read**, so a list whose head is
  already known no longer blocks the search for the nodes behind it.
* **the relation is tolerant**: `|r - k*size| <= 1e-4 * max(1, k*size)` instead of float
  equality. The measured build computes `Size * 0.2f` exactly, but any affix/quality factor
  that is not `1.0f` would change the low bit and silently zero the search.
* **it says why.** `projdisc …` lines name the top three candidate offsets with their size
  counts when the budget is spent; the periodic line gained `disc=<best>/<scanned>`, so
  `disc=1/n` ("one size only") and `disc=0/n` ("no repeated float") are readable at a glance.
* **a zone change reopens the window** (votes kept), because the next dungeon is where the
  missing second size may live.

`hook/tools/native/StateProbe/StateHost.c`: `SH_SAMESIZEHEAD=1`, the starvation fixture — the
first ten bullets share one size, only the later ones differ.

`hook/tools/agent/Start-DodgeRun.ps1`: `-ProjFields` pins the measured layout
(`projhits=0x55e projown=0x561 projdmg=0x510 projradius=0x328`). OFF by default: discovery is
the safer path and pins are re-validated per read, so this is the deterministic escape hatch,
not the fix.

## 3. Offline

```
state probe suite          0 failed   (2 new checks: `SH_SAMESIZEHEAD` adopts; `disc=` reported)
  world-samesizehead.log   projfield radius=+0x328 (1.200 = 0.2 * size 6.000, 2 sizes)
                           projmem … radiusoff=0x328 disc=2/11      <- 10 head bullets, then the second size
  world-nofields.log       projmem … radiusoff=0x0 disc=1/16        <- only the 0.5/0.1 trap, rejected
```

`disc=2/11` is the shape of the fix: ten same-size bullets cost ten scans and added nothing;
the eleventh (first bullet of the second type) confirmed the offset. Under the old
accounting those ten bullets alone would have consumed ~40 reads per walk-order repeat and
the window would have closed long before the second type spawned.

## 4. The next run

```
pwsh.exe -NoProfile -Command "Set-Location 'G:\coding\javamapp\drelay'; .\hook\tools\native\StateProbe\build.ps1; if ($LASTEXITCODE) { exit 1 }; .\hook\tools\native\StateProbe\Test-StateProbe.ps1 -NoBuild; if ($LASTEXITCODE) { exit 1 }; .\hook\tools\DodgeHost\Test-DodgeHost.ps1; if ($LASTEXITCODE) { exit 1 }; .\hook\tools\agent\Start-DodgeRun.ps1 -Seconds 900 -Tag disc20 -DirectionLean 2.0 -DiscMargin 0.1"
```

The probe is rebuilt by `Start-DodgeRun.ps1` automatically when its source is newer than the
DLL, but rebuild explicitly so the suite runs before the session is spent.

Read, in this order:

1. `projfield radius=+0x328 (…, N sizes)` in `state.log` — the disc was adopted, and `N` is how
   much size variety it saw.
2. `disc=` on the periodic line — `2/n` means adopted; `1/n` means this dungeon really only
   ever showed one projectile size (then use `-ProjFields`), `0/n` means no float repeated
   (then the layout moved: `projdump=1` and read the dump).
3. `rad=` vs `count=` — equal on every walk past a bullet's first means every published bullet
   carries its measured disc.
4. `python hook\tools\native\dodge_report.py <dodge.log>` — hits against the clearance the
   solver believed it had.

## 5. Failure branches

1. **`radiusoff=0x328` but the large shots are still missed.** The disc is now the client's
   own (0.45 for the boss shot) — so the cause has moved. Check the `hit` join's threat radius
   for that bullet in the decision dump; a bullet whose first walk publishes no disc takes the
   snapshot median, which for a mixed volley under-sizes a lone large shot. That is the next
   known weakness and it is in `ProjMemThreats.MedianRadius`, not in the read.
2. **`disc=1/n` for a whole run, `rad=0`.** This dungeon only ever showed one projectile size
   in the bullets the walk reached. `-ProjFields` is the deterministic answer (the offsets are
   measured and stable on this build); do not weaken the two-size rule for it.
3. **`disc=0/n`.** No float repeats in the object, or `projradiusk` is wrong for this build.
   `-ProjDump` writes the whole class; the relation can be re-measured from it.
4. **`projdisc budget spent …`** with candidates listed. The offsets in the candidates are the
   evidence: take the one whose sizes vary across bullets, and pin it with `projradius`.

## 6. Also visible in that log, and NOT fixed here

The same run's `SteerFrame` estimate wandered badly: `rot` sat at ≈0 for the first ~140 s and
then swung through −2.23, −1.39, −0.46, −1.55, −1.09 rad while `steer=1` — i.e. commands up to
120° off — and HP fell from 698 to 552/584 in exactly those windows. So the 20:06 run had two
independent problems: the disc was 0.16 for everything, **and** the input frame estimate was
sometimes a third of a turn wrong. The mechanism is the steered path's own feedback
(`R = Offset + heading − course`): a knockback or a wall-slide is a course the command did not
produce, and in a bullet-hell frame the dodge is never idle long enough for the exact
(`inputAngle − course`) path to outvote it. The fix is not in this change — it needs the
`ProjHit`/knockback gate and a `Confidence` threshold before an adoption — and it should be
judged on a run where the disc is known good, which is what §4 produces.
