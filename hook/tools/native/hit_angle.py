#!/usr/bin/env python3
"""Check the straight-line projectile model against the client's own hit reports.

Why this exists: the dodge host has no live projectile positions.  It reconstructs a path
from a spawn record -- `position(t) = spawn + speed * t * (cos angle, sin angle)`, with the
per-bullet angle `angle + radians(gap) * (i - (amount-1)/2)` -- and the operator's first live
verdict was *"it does dodge but does not correctly determine where the projectiles actually
are."*  This tool is the falsification test for that model: `ProjHit` (0x66) says the client
resolved a hit at time T for projectile id `StartId + bulletIndex`, so the client's own Move
stream gives the player's position at T, and the spawn ray either passes through it or not.

Two numbers per joined hit:

    angle error      degrees between the spawn's per-bullet angle and the bearing
                     spawn -> player-at-hit.  A wrong angle convention shows here.
    perpendicular    distance from player-at-hit to the spawn ray.  A correct straight-line
                     model and a correct angle put this at the collision disc (~0.4), and the
                     spawn->hit distance / flight gives the average speed for that family.

Run it on a capture that has both a probe `state.log` (spawnlog=1) and a relay log with Move
and ProjHit lines; the relay `events-*.jsonl` is not enough (the hex is in `relay-*.log`):

    python hit_angle.py --probe hook\\obj\\native\\hits-20261209-003744\\state.log ^
                        --relay proxy\\work\\logs\\relay-20261208-022116-600.log

With `hitlog=1` the probe also writes its own `hit` line carrying the player position at the
hit, so the same test runs from the probe log alone:

    python hit_angle.py --probe hook\\obj\\native\\dodgerun-...\\state.log

`--speeds-out speeds.json` writes the per-owner-type median speed in the exact shape
`DodgeHost --speed-table` reads, so a capture turns into a calibrated run in one step.

What it cannot see: a projectile that never hit the player, any curved family whose path is
not the straight ray, and a hit whose Move sample is more than 250 ms away.  It also cannot
tell a dead projectile from a live one -- that is the ghost problem, not a model error.
"""

from __future__ import annotations

import argparse
import bisect
import json
import math
import re
import statistics
import struct
import sys
from collections import defaultdict
from pathlib import Path

SPAWN = re.compile(
    r'^spawn t=(\d\d):(\d\d):(\d\d)\.(\d\d\d) owner=(-?\d+) start=(-?\d+) idx=(\d+) '
    r'slot=(\d+) type=(-?\d+) pos=\(([-0-9.]+),([-0-9.]+)\) angle=([-0-9.]+) '
    r'gap=([-0-9.]+) amount=(\d+) dmg=(-?\d+) flags=(\d+) player=\(([-0-9.]+),([-0-9.]+)\)')

HIT = re.compile(
    r'\[(?P<sess>[\w-]+#\d+) C->S\] (?P<time>\d\d:\d\d:\d\d\.\d+) len=\d+ '
    r'id=0x66 ProjHit\s+(?P<hex>[0-9A-Fa-f]+)')

MOVE = re.compile(
    r'\[(?P<sess>[\w-]+#\d+) C->S\] (?P<time>\d\d:\d\d:\d\d\.\d+) len=\d+ '
    r'id=0x4[aA] Move\s+(?P<hex>[0-9A-Fa-f]+)')

# The probe's own durable hit line (StateProbe.cpp, hitlog=1), player position included.
PROBE_HIT = re.compile(
    r'^hit t=(\d\d):(\d\d):(\d\d)\.(\d\d\d) pid=(-?\d+) oid=(-?\d+) playerproj=(\d) '
    r'player=\(([-0-9.]+),([-0-9.]+)\)')


def secs(t: str) -> float:
    h, m, s = t.split(':')
    return int(h) * 3600 + int(m) * 60 + float(s)


def varint(b: bytes, i: int):
    x = b[i]
    i += 1
    res = x & 0x3F
    neg = bool(x & 0x40)
    shift = 6
    while x & 0x80:
        x = b[i]
        i += 1
        res |= (x & 0x7F) << shift
        shift += 7
    return (-res if neg else res), i


def parse_spawns(path: Path) -> list[dict]:
    out = []
    for line in path.open(encoding='utf-8', errors='replace'):
        m = SPAWN.match(line)
        if not m:
            continue
        g = m.groups()
        out.append(dict(
            t=f'{g[0]}:{g[1]}:{g[2]}.{g[3]}', tsec=secs(f'{g[0]}:{g[1]}:{g[2]}.{g[3]}'),
            owner=int(g[4]), start=int(g[5]), idx=int(g[6]), slot=int(g[7]),
            otype=int(g[8]), x=float(g[9]), y=float(g[10]), angle=float(g[11]),
            gap=float(g[12]), amount=int(g[13]), dmg=int(g[14]), flags=int(g[15]),
            px=float(g[16]), py=float(g[17])))
    return out


def parse_relay(path: Path):
    moves: dict[str, list[tuple[float, float, float]]] = defaultdict(list)
    hits = []
    for line in path.open(encoding='utf-8', errors='replace'):
        m = MOVE.search(line)
        if m:
            b = bytes.fromhex(m.group('hex'))
            if len(b) >= 10 and b[0] == 0x4A:
                x, y = struct.unpack('<ff', b[2:10])
                moves[m.group('sess')].append((secs(m.group('time')), x, y))
                continue
        m = HIT.search(line)
        if not m:
            continue
        b = bytes.fromhex(m.group('hex'))
        if len(b) < 4 or b[0] != 0x66:
            continue
        try:
            _client_time, i = varint(b, 2)
            pid, i = varint(b, i)
            _oid, i = varint(b, i)
            playerproj = (b[i] == 1) if i < len(b) else None
        except Exception:
            continue
        hits.append(dict(sess=m.group('sess'), tsec=secs(m.group('time')), pid=pid,
                         playerproj=playerproj))
    for arr in moves.values():
        arr.sort()
    return moves, hits


def parse_probe_hits(path: Path) -> list[dict]:
    out = []
    for line in path.open(encoding='utf-8', errors='replace'):
        m = PROBE_HIT.match(line)
        if not m:
            continue
        t = f'{m.group(1)}:{m.group(2)}:{m.group(3)}.{m.group(4)}'
        out.append(dict(sess='probe', t=t, tsec=secs(t), pid=int(m.group(5)),
                        oid=int(m.group(6)), playerproj=m.group(7) == '1',
                        px=float(m.group(8)), py=float(m.group(9))))
    return out


def player_at(moves, sess: str, t: float, tolerance: float = 0.25):
    arr = moves.get(sess)
    if not arr:
        return None
    i = bisect.bisect_left(arr, (t,))
    best = None
    best_dt = 1e9
    for j in (i - 1, i, i + 1):
        if 0 <= j < len(arr):
            dt = abs(arr[j][0] - t)
            if dt < best_dt:
                best_dt, best = dt, arr[j]
    return best if best_dt <= tolerance else None


def join(spawns, moves, hits, max_flight: float):
    by_start: dict[int, list[dict]] = defaultdict(list)
    for s in spawns:
        by_start[s['start']].append(s)
    rows = []
    for h in hits:
        if h['playerproj'] is not False:
            continue
        # A projectile id can be reused; the spawn that produced this hit is the newest one
        # whose range contains the id *and* which existed before the hit.  Taking the first
        # match (or a later spawn) mis-joins reused ids and shows up as an impossible speed.
        cand = by_start.get(h['pid'], [])
        if not cand:
            cand = [sp for sp in spawns
                    if sp['start'] <= h['pid'] < sp['start'] + sp['amount']]
        cand = [sp for sp in cand if sp['tsec'] <= h['tsec']]
        if not cand:
            continue
        s = max(cand, key=lambda c: c['tsec'])
        bullet = h['pid'] - s['start']
        dt = h['tsec'] - s['tsec']
        if dt <= 0.02 or dt > max_flight:
            continue
        if h.get('px') is not None:
            hx, hy = h['px'], h['py']
        else:
            p = player_at(moves, h['sess'], h['tsec'])
            if not p:
                continue
            _, hx, hy = p
        # The model under test: straight line, gap in degrees, fan centred on `angle`.
        angle = s['angle'] + math.radians(s['gap']) * (bullet - (s['amount'] - 1) / 2.0)
        bearing = math.atan2(hy - s['y'], hx - s['x'])
        err = (angle - bearing + math.pi) % (2 * math.pi) - math.pi
        dx, dy = math.cos(angle), math.sin(angle)
        vx, vy = hx - s['x'], hy - s['y']
        perp = abs(vx * dy - vy * dx)
        dist = math.hypot(vx, vy)
        rows.append(dict(
            spawn=s, hit=h, bullet=bullet, dt=dt, dist=dist,
            speed=dist / dt if dt > 0 else 0.0,
            angle_deg=math.degrees(angle), hit_deg=math.degrees(bearing),
            err_deg=math.degrees(err), perp=perp))
    return rows


def stats(values):
    v = sorted(values)
    if not v:
        return (0.0, 0.0, 0.0)
    return (v[0], v[len(v) // 2], v[-1])


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--probe', type=Path, required=True, help='probe state.log with spawn lines')
    ap.add_argument('--relay', type=Path, default=None,
                    help='relay-*.log with Move and ProjHit hex; omit to use the probe log\'s hits')
    ap.add_argument('--max-flight', type=float, default=3.0)
    ap.add_argument('--json', type=Path, default=None)
    ap.add_argument('--speeds-out', type=Path, default=None,
                    help='write the per-owner-type median speed as a --speed-table JSON')
    args = ap.parse_args()

    spawns = parse_spawns(args.probe)
    if not spawns:
        print('no spawn lines: was the probe run with spawnlog=1?', file=sys.stderr)
        return 2
    if args.relay:
        moves, hits = parse_relay(args.relay)
    else:
        moves, hits = {}, parse_probe_hits(args.probe)
        if not hits:
            print('no ProjHit lines: pass --relay, or run the probe with hitlog=1', file=sys.stderr)
            return 2
    if not hits:
        print('no ProjHit lines in the relay log', file=sys.stderr)
        return 2

    rows = join(spawns, moves, hits, args.max_flight)
    enemy_hits = sum(1 for h in hits if h['playerproj'] is False)
    print(f'spawns={len(spawns)}  ProjHits={len(hits)}  enemy-hits={enemy_hits}  '
          f'joined-with-position={len(rows)}')
    if not rows:
        print('nothing joined: the hits must fall inside the spawn window '
              '(and a relay run needs its Move lines)', file=sys.stderr)
        return 1

    for label, subset in (('all', rows),
                          ('single', [r for r in rows if r['spawn']['amount'] == 1]),
                          ('fan', [r for r in rows if r['spawn']['amount'] > 1])):
        if not subset:
            continue
        e_min, e_p50, e_max = stats([abs(r['err_deg']) for r in subset])
        p_min, p_p50, p_max = stats([r['perp'] for r in subset])
        s_min, s_p50, s_max = stats([r['speed'] for r in subset])
        print(f'  {label:6s} n={len(subset):3d}  |angle err| p50={e_p50:6.2f} deg '
              f'max={e_max:6.1f}  perp p50={p_p50:5.3f} max={p_max:5.2f} u  '
              f'speed p50={s_p50:5.1f} [{s_min:.1f}..{s_max:.1f}]')

    by_type: dict[int, list[dict]] = defaultdict(list)
    for r in rows:
        by_type[r['spawn']['otype']].append(r)
    print('  by owner type:')
    for otype, rs in sorted(by_type.items(), key=lambda kv: -len(kv[1])):
        speeds = stats([r['speed'] for r in rs])
        errs = stats([abs(r['err_deg']) for r in rs])
        perps = stats([r['perp'] for r in rs])
        amounts = sorted({r['spawn']['amount'] for r in rs})
        gaps = sorted({round(r['spawn']['gap'], 1) for r in rs})
        print(f'    type={otype:6d} n={len(rs):2d} amount={amounts} gap={gaps} '
              f'speed p50={speeds[1]:5.1f} |angle| p50={errs[1]:5.2f} perp p50={perps[1]:5.2f}')

    if args.speeds_out:
        # Exactly the shape DodgeHost's --speed-table reads: owner type -> u/s.
        table = {str(otype): round(statistics.median([r['speed'] for r in rs]), 2)
                 for otype, rs in by_type.items()}
        args.speeds_out.write_text(json.dumps(table, indent=2, sort_keys=True) + '\n',
                                   encoding='utf-8')
        print(f'  wrote {args.speeds_out} ({len(table)} owner types)')

    if args.json:
        with args.json.open('w', encoding='utf-8') as f:
            for r in rows:
                f.write(json.dumps({
                    'spawn': {k: r['spawn'][k] for k in
                              ('t', 'owner', 'start', 'idx', 'otype', 'x', 'y', 'angle',
                               'gap', 'amount', 'flags', 'px', 'py')},
                    'hit_time': r['hit']['t'], 'pid': r['hit']['pid'], 'bullet': r['bullet'],
                    'flight_s': round(r['dt'], 4), 'distance': round(r['dist'], 3),
                    'speed': round(r['speed'], 3), 'angle_deg': round(r['angle_deg'], 3),
                    'hit_bearing_deg': round(r['hit_deg'], 3), 'err_deg': round(r['err_deg'], 3),
                    'perp': round(r['perp'], 4),
                }) + '\n')
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
