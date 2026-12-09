#!/usr/bin/env python3
"""Summarise a DodgeHost log: what it decided, what it hit, and what it believed.

Why this exists: the operator's verdict on the first live dodge was *"it does dodge
but does not correctly determine where the projectiles actually are."*  A decision
log answers the first half (how often it moved, and why it stood), but the second
half needs the two newer lines:

    hit ...     the wire said a projectile hit us; the host printed its predicted
                position at that instant against the player's actual position
                (`pred`, `player`, `gap`) and the family (`type`, `age`).
    threat ...  `--dump-threats` writes one line per threat per decision: where the
                host believed the bullet was (`live`), how close it came
                (`toPlayer`, `min`), and which spawn produced it (`owner`, `type`,
                `start`, `bullet`).

This tool bins those lines, so a run becomes a distribution instead of a memory:

    python dodge_report.py hook\\obj\\native\\dodge-...\\dodge.log
    python dodge_report.py --dump-threats dodge.log --json report.json

What it cannot do: tell you whether the host *should* have moved (that is the
solver's judgement, and `--dump-threats` exists so a human can check a window), or
recover threats that were filtered before the cap.  It reports only what the host
logged.
"""

from __future__ import annotations

import argparse
import json
import re
import statistics
import sys
from collections import Counter, defaultdict
from pathlib import Path

KV = re.compile(r'(\w+)=([^\s]+)')
HIT_FAR = re.compile(r'\bfar=1\b')


def fields(line: str) -> dict[str, str]:
    return dict(KV.findall(line))


def number(d: dict, key: str, default: float = 0.0) -> float:
    try:
        return float(d[key])
    except (KeyError, ValueError):
        return default


def integer(d: dict, key: str, default: int = 0) -> int:
    try:
        return int(d[key])
    except (KeyError, ValueError):
        return default


def quantiles(values: list[float]) -> dict[str, float]:
    if not values:
        return {'n': 0}
    v = sorted(values)
    return {
        'n': len(v),
        'min': v[0],
        'p50': statistics.median(v),
        'p90': v[min(len(v) - 1, int(len(v) * 0.9))],
        'max': v[-1],
    }


def fmt_q(q: dict[str, float], unit: str = '') -> str:
    if not q.get('n'):
        return 'n=0'
    return (f"n={q['n']:3d}  min={q['min']:.3f}{unit}  p50={q['p50']:.3f}{unit}  "
            f"p90={q['p90']:.3f}{unit}  max={q['max']:.3f}{unit}")


def age_bin(age: float) -> str:
    for edge in (0.0, 0.25, 0.5, 1.0, 1.5, 2.0):
        if age <= edge:
            return f'<={edge:g}s'
    return '>2s'


def distance_bin(distance: float) -> str:
    for edge in (0.5, 1.0, 2.0, 5.0, 10.0, 20.0, 40.0):
        if distance <= edge:
            return f'<={edge:g}u'
    return '>40u'


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('logs', type=Path, nargs='+', help='DodgeHost dodge.log (one or more)')
    ap.add_argument('--json', type=Path, default=None, help='write the summary as JSON')
    args = ap.parse_args()

    decisions: list[dict] = []
    hits: list[dict] = []
    threats: list[dict] = []
    for path in args.logs:
        if not path.exists():
            print(f'no such log: {path}', file=sys.stderr)
            return 2
        for line in path.open(encoding='utf-8', errors='replace'):
            if line.startswith('dodge '):
                decisions.append(fields(line))
            elif line.startswith('hit '):
                hits.append(fields(line))
            elif line.startswith('threat '):
                threats.append(fields(line))

    report: dict = {'logs': [str(p) for p in args.logs], 'decisions': len(decisions),
                    'hits': len(hits), 'threatLines': len(threats)}

    print(f"dodge report -- {', '.join(str(p) for p in args.logs)}")
    print()

    if decisions:
        actions = Counter(d.get('action', '?') for d in decisions)
        reasons = Counter(d.get('reason', '?') for d in decisions)
        start = number(decisions[0], 't')
        end = number(decisions[-1], 't')
        steer = sum(1 for d in decisions if d.get('steer') == '1')
        stale = sum(1 for d in decisions if d.get('stale') == '1')
        raw_hp = [number(d, 'hp') for d in decisions]
        # Older logs printed the wire's negative health as uint (4294967285 = -11); count
        # those as unknown rather than letting them dominate the range.
        unknown_hp = sum(1 for h in raw_hp if h < 0 or h > 1e6)
        hps = [h for h in raw_hp if 0 <= h <= 1e6] or [0.0]
        dur_threats = [number(d, 'threats') for d in decisions]
        print('run')
        print(f"  frames={len(decisions)}  t={start:.1f}..{end:.1f}s  "
              f"steer={steer}  stale={stale}")
        print(f"  hp min={min(hps):.0f} max={max(hps):.0f}"
              + (f"  unknown-health frames={unknown_hp}" if unknown_hp else "")
              + f"  threats per frame max={max(dur_threats):.0f}")
        print('  actions: ' + '  '.join(f'{k}={v}' for k, v in actions.most_common()))
        print('  reasons: ' + '  '.join(f'{k}={v}' for k, v in reasons.most_common(8)))
        report['actions'] = dict(actions)
        report['reasons'] = dict(reasons)
        report['steerFrames'] = steer
        report['staleFrames'] = stale
        print()

    if hits:
        # `playerproj=1` is the local player's own projectile.  Older logs wrote it as
        # `matched=0`; either way it has no enemy spawn and is not a model measurement.
        own = [h for h in hits if h.get('playerproj') == '1' or h.get('own') == '1']
        enemy = [h for h in hits if h.get('playerproj') != '1' and h.get('own') != '1']
        matched = [h for h in enemy if h.get('matched') == '1']
        unmatched = [h for h in enemy if h.get('matched') != '1']
        gaps = [number(h, 'gap') for h in matched]
        far = sum(1 for g in gaps if g > 1.0)
        print('hits (the model measured against the client\'s own hit reports)')
        print(f"  n={len(hits)}  enemy={len(enemy)}  own={len(own)}  "
              f"matched={len(matched)}  unmatched={len(unmatched)}  gap>1u={far}"
              + ('' if not gaps else f" ({100.0 * far / len(gaps):.0f}%)"))
        if own:
            print("  own-projectile hits are the local player's shots and have no enemy spawn; "
                  'they are removed from the book, not measured')
        if gaps:
            print(f"  gap: {fmt_q(quantiles(gaps), 'u')}")
        by_type: dict[int, list[dict]] = defaultdict(list)
        for h in matched:
            by_type[integer(h, 'type', -1)].append(h)
        if by_type:
            print('  by owner type:')
            for otype, rows in sorted(by_type.items(), key=lambda kv: -len(kv[1])):
                tgaps = [number(r, 'gap') for r in rows]
                tag = [number(r, 'age') for r in rows]
                spd = [number(r, 'speed') for r in rows]
                print(f"    type={otype:6d} n={len(rows):2d}  gap p50={statistics.median(tgaps):.3f}u"
                      f"  age p50={statistics.median(tag):.2f}s"
                      f"  model speed p50={statistics.median(spd):.1f}u/s")
        unmatched_pids = [h.get('pid') for h in unmatched]
        if unmatched:
            print(f"  unmatched pids (no spawn in the book: expired, or spawned before "
                  f"the capture): {unmatched_pids[:8]}"
                  + (' ...' if len(unmatched_pids) > 8 else ''))
        report['hitsMatched'] = len(matched)
        report['hitsUnmatched'] = len(unmatched)
        report['hitsOwn'] = len(own)
        report['hitGap'] = quantiles(gaps)
        report['hitsFar'] = far
        print()

    if threats:
        frames = {t.get('frame') for t in threats}
        keys = {t.get('key') for t in threats}
        live_d = [number(t, 'toPlayer') for t in threats]
        min_d = [number(t, 'min') for t in threats]
        ages = [number(t, 'age') for t in threats]
        print('threats (--dump-threats: what the host believed, per decision)')
        print(f"  lines={len(threats)}  dumped frames={len(frames)}  unique spawns={len(keys)}")
        print(f"  live distance: {fmt_q(quantiles(live_d), 'u')}")
        print(f"  closest sample: {fmt_q(quantiles(min_d), 'u')}")
        print(f"  age: {fmt_q(quantiles(ages), 's')}")
        print('  by age:')
        by_age: Counter = Counter(age_bin(a) for a in ages)
        for name, n in sorted(by_age.items()):
            print(f"    {name:6s} {n:6d}  ({100.0 * n / len(threats):4.1f}%)")
        print('  by live distance:')
        by_dist: Counter = Counter(distance_bin(d) for d in live_d)
        order = [f'<={e:g}u' for e in (0.5, 1.0, 2.0, 5.0, 10.0, 20.0, 40.0)] + ['>40u']
        for name in order:
            n = by_dist.get(name, 0)
            if n:
                print(f"    {name:6s} {n:6d}  ({100.0 * n / len(threats):4.1f}%)")
        near = sum(1 for d in min_d if d <= 0.5)
        near1 = sum(1 for d in min_d if d <= 1.0)
        print(f"  entries whose closest sample is within 0.5u: {near}  within 1.0u: {near1}")
        per_key: dict[str, int] = Counter(t.get('key', '?') for t in threats)
        print('  most persistent spawns (frames present):')
        sample: dict[str, dict] = {}
        for t in threats:
            sample.setdefault(t.get('key', '?'), t)
        for key, n in per_key.most_common(5):
            t = sample[key]
            print(f"    key={key}  frames={n:4d}  owner={t.get('owner')} type={t.get('type')}"
                  f"  start={t.get('start')}  last live={t.get('live')}")
        report['threatLines'] = len(threats)
        report['threatFramesDumped'] = len(frames)
        report['threatUniqueSpawns'] = len(keys)
        report['threatLiveDistance'] = quantiles(live_d)
        report['threatMinDistance'] = quantiles(min_d)
        report['threatAge'] = quantiles(ages)
        report['threatWithin05'] = near
        report['threatWithin10'] = near1
        print()

    if not (decisions or hits or threats):
        print('no dodge/hit/threat lines: is this a DodgeHost log?', file=sys.stderr)
        return 1

    if args.json:
        with args.json.open('w', encoding='utf-8') as f:
            json.dump(report, f, indent=2)
        print(f'wrote {args.json}')
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
