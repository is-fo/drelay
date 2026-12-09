#!/usr/bin/env python3
"""Join projectile spawns to the client's own hit reports, and measure flight.

Why this exists: a spawn record says where a projectile started; `ProjHit`
(0x66, client->server) says when the client decided a projectile hit the local
player.  `ProjectileId` in that packet is the spawn's `StartId + bullet index`,
so the two streams join exactly, with no trajectory model in between.  The
flight time and spawn->player distance then give the projectile's average speed
for that family — the first calibrated input to the dodge that the wire can
supply.

`ProjHit` field order (GmHit.Read, derived from the decomp and confirmed by
joining 34 live hits against a dungeon capture):

    Time varint -> ProjectileId varint -> ObjectId varint -> PlayerProj bool

`PlayerProj == false` is an enemy projectile hitting the local player; that is
the only class this tool keeps.

Two sources of hits:

    --relay <relay-*.log>   the relay's C->S hex lines (id=0x66 ProjHit), parsed here
    (no --relay)            the probe's own `hit` lines, written when the probe runs
                            with hitlog=1.  They carry pid/oid/playerproj already,
                            so the join needs no relay at all.

Usage:
    python hit_join.py --probe <state.log> --relay <relay-*.log> [--json out.jsonl]
    python hit_join.py --probe <state.log> [--json out.jsonl]     # hitlog=1 logs
"""

from __future__ import annotations

import argparse
import json
import math
import re
import sys
from pathlib import Path

SPAWN = re.compile(
    r'^spawn t=(\d\d):(\d\d):(\d\d)\.(\d\d\d) owner=(-?\d+) start=(-?\d+) idx=(\d+) '
    r'slot=(\d+) type=(-?\d+) pos=\(([-0-9.]+),([-0-9.]+)\) angle=([-0-9.]+) '
    r'gap=([-0-9.]+) amount=(\d+) dmg=(-?\d+) flags=(\d+) player=\(([-0-9.]+),([-0-9.]+)\)')

HIT = re.compile(
    r'\[(?P<sess>[\w-]+#\d+) C->S\] (?P<time>\d\d:\d\d:\d\d\.\d+) len=\d+ '
    r'id=0x66 ProjHit\s+(?P<hex>[0-9A-Fa-f]+)')

# The probe's own durable line (StateProbe.cpp, hitlog=1).  Its `player=` is the
# client's last Move at the hit instant, so a probe-only run can also measure the
# model's angle (hit_angle.py does exactly that).
PROBE_HIT = re.compile(
    r'^hit t=(\d\d):(\d\d):(\d\d)\.(\d\d\d) pid=(-?\d+) oid=(-?\d+) playerproj=(\d) '
    r'player=\(([-0-9.]+),([-0-9.]+)\)')


class Overrun(Exception):
    pass


def varint(b: bytes, i: int) -> tuple[int, int]:
    if i >= len(b):
        raise Overrun("varint at end")
    x = b[i]
    i += 1
    res = x & 0x3F
    neg = bool(x & 0x40)
    shift = 6
    while x & 0x80:
        if i >= len(b):
            raise Overrun("varint truncated")
        x = b[i]
        i += 1
        res |= (x & 0x7F) << shift
        shift += 7
    return (-res if neg else res), i


def secs(t: str) -> float:
    h, m, s = t.split(':')
    return int(h) * 3600 + int(m) * 60 + float(s)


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


def parse_hits(path: Path, min_tsec: float) -> list[dict]:
    out = []
    for line in path.open(encoding='utf-8', errors='replace'):
        m = HIT.search(line)
        if not m:
            continue
        t = m.group('time')
        tsec = secs(t)
        if tsec < min_tsec:
            continue
        b = bytes.fromhex(m.group('hex'))
        if len(b) < 2 or b[0] != 0x66 or b[1] != 0x00:
            continue
        i = 2
        try:
            client_time, i = varint(b, i)
            pid, i = varint(b, i)
            oid, i = varint(b, i)
            playerproj = (b[i] == 1) if i < len(b) else None
        except Overrun:
            continue
        out.append(dict(sess=m.group('sess'), t=t, tsec=tsec, client_time=client_time,
                        pid=pid, oid=oid, playerproj=playerproj))
    return out


def parse_probe_hits(path: Path) -> list[dict]:
    """The probe's own hit lines: already decoded, no relay and no varint walk needed."""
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


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--probe', type=Path, required=True, help='probe state.log with spawn lines')
    ap.add_argument('--relay', type=Path, default=None,
                    help='relay-*.log with ProjHit lines; omit to use the probe log\'s own hit lines')
    ap.add_argument('--max-flight', type=float, default=5.0, help='longest plausible flight, seconds')
    ap.add_argument('--json', type=Path, default=None, help='write each matched hit as JSONL')
    args = ap.parse_args()

    spawns = parse_spawns(args.probe)
    if not spawns:
        print('no spawn lines: was the probe built with spawnlog=1?', file=sys.stderr)
        return 2
    if args.relay:
        hits = parse_hits(args.relay, spawns[0]['tsec'] - 5.0)
    else:
        hits = parse_probe_hits(args.probe)
        if not hits:
            print('no ProjHit lines: pass --relay, or run the probe with hitlog=1', file=sys.stderr)
            return 2
    if not hits:
        print('no ProjHit lines in the probe window', file=sys.stderr)
        return 2

    by_start: dict[int, list[dict]] = {}
    for s in spawns:
        by_start.setdefault(s['start'], []).append(s)

    rows = []
    for h in hits:
        if h['playerproj'] is not False:
            continue
        # A projectile id can be reused; the spawn that produced this hit is the newest one
        # whose range contains the id and which existed before the hit.
        cand = by_start.get(h['pid'], [])
        if not cand:
            cand = [s for s in spawns
                    if s['start'] <= h['pid'] < s['start'] + s['amount']]
        cand = [s for s in cand if s['tsec'] <= h['tsec']]
        if not cand:
            continue
        s = max(cand, key=lambda c: c['tsec'])
        dt = h['tsec'] - s['tsec']
        if dt <= 0.02 or dt > args.max_flight:
            continue
        dist = math.hypot(s['px'] - s['x'], s['py'] - s['y'])
        rows.append(dict(spawn=s, hit=h, dt=dt, dist=dist, speed=dist / dt))

    enemy_hits = sum(1 for h in hits if h['playerproj'] is False)
    print(f'spawns={len(spawns)}  ProjHits={len(hits)}  enemy-hits={enemy_hits}  '
          f'matched={len(rows)}')
    if not rows:
        return 1

    def quant(vals):
        v = sorted(vals)
        return f'min {v[0]:.2f}  p50 {v[len(v)//2]:.2f}  max {v[-1]:.2f}'

    print('flight s :', quant([r['dt'] for r in rows]))
    print('distance :', quant([r['dist'] for r in rows]))
    print('speed u/s:', quant([r['speed'] for r in rows]))
    by_type: dict[int, list[float]] = {}
    for r in rows:
        by_type.setdefault(r['spawn']['otype'], []).append(r['speed'])
    print('by owner type:',
          {k: (len(v), round(sorted(v)[len(v) // 2], 1)) for k, v in sorted(by_type.items())})

    if args.json:
        with args.json.open('w', encoding='utf-8') as f:
            for r in rows:
                f.write(json.dumps({
                    'spawn_time': r['spawn']['t'], 'spawn': {k: r['spawn'][k] for k in
                        ('owner', 'start', 'idx', 'otype', 'x', 'y', 'angle', 'gap',
                         'amount', 'dmg', 'flags', 'px', 'py')},
                    'hit_time': r['hit']['t'], 'pid': r['hit']['pid'],
                    'flight_s': round(r['dt'], 4), 'distance': round(r['dist'], 3),
                    'speed': round(r['speed'], 3),
                }) + '\n')
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
