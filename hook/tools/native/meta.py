#!/usr/bin/env python3
"""meta -- the AOT metadata that survived trimming, and what is in it.

NativeAOT trims reflection metadata to what the program can actually reflect over.
The plan's §1 found the surviving surface by accident (`Prefs`, `EnableAimbot`,
`EnemyData` are in the image; `AimbotSystem`, `DarzaWindow`, `Player` are not), and
N0.3 asks the operational question: **is there anything in that surface we can use
as an anchor?**

Two instruments, because the answer has two halves:

  `heap`   walks a length-prefixed *name heap*.  The encoding in this image is one
           byte of length followed by that many ASCII bytes, where the byte is
           **twice** the string length -- the writer measured the wide form.  A
           walk that stays self-consistent for hundreds of names is not a
           coincidence; it is a table, and every table edge is where a type's
           member list ends.
  `scan`   finds every such chain in `.rdata` and reports its extent, so the
           census is reproducible instead of anecdotal.

    python meta.py scan   [--min-run 40] [--limit 20]
    python meta.py heap   --at 0x188f500 [--count 200] [--back]
    python meta.py lookup EnableAimbot Player Prefs

`--image PATH` or `$env:DRELAY_GAME` names the file.
"""
import argparse
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)

import pemap  # noqa: E402
from xscan import default_image  # noqa: E402

PRINTABLE = set(range(0x20, 0x7F))
MAXLEN = 240


def _entry(raw, p):
    """(text, next_pos) when a length-prefixed name starts at p, else None."""
    if p >= len(raw):
        return None
    b = raw[p]
    if b < 2 or b % 2:
        return None
    n = b // 2
    if n > MAXLEN:
        return None
    s = raw[p + 1:p + 1 + n]
    if len(s) < n:
        return None
    for c in s:
        if c not in PRINTABLE:
            return None
    t = s.decode('ascii')
    if t.strip() != t or '  ' in t:
        return None
    return t, p + 1 + n


def walk(raw, start, limit=None):
    """(names, end) from `start` forward, until the chain breaks."""
    out = []
    p = start
    while True:
        e = _entry(raw, p)
        if e is None:
            break
        out.append((p, e[0]))
        p = e[1]
        if limit and len(out) >= limit:
            break
    return out, p


def walk_back(raw, end, limit=10000):
    """Names before `end`, walking backwards through the same encoding.

    Backwards is not symmetric under a length prefix, so this tries every start
    in the previous MAXLEN+3 bytes and keeps the longest chain that ends at `end`.
    """
    best = []
    for back in range(1, MAXLEN + 3):
        p = end - back
        if p < 0:
            break
        chain, stop = walk(raw, p)
        if chain and stop == end and len(chain) > len(best):
            best = chain
            if len(best) > limit:
                break
    return best


def chains(raw, min_run):
    """Every maximal self-consistent name chain of at least `min_run` names."""
    out = []
    p = 0
    n = len(raw)
    while p < n:
        if _entry(raw, p) is not None:
            ch, end = walk(raw, p)
            if len(ch) >= min_run:
                out.append((p, end, ch))
                p = end
                continue
        p += 1
    return out


def cmd_scan(args):
    img = pemap.Image(args.image or default_image())
    sec = img.section(args.section or '.rdata')
    raw = img.data[sec.raw:sec.raw + sec.rawsize]
    found = chains(raw, args.min_run)
    print('image   %s' % img.path)
    print('%d name chain(s) of >= %d entries in %s' % (len(found), args.min_run, sec.name))
    total = 0
    for start, end, ch in found:
        total += len(ch)
        print('\n  0x%x..0x%x  %d bytes, %d names'
              % (sec.va + start, sec.va + end, end - start, len(ch)))
        print('    first: %s' % ', '.join(t for _p, t in ch[:6]))
        print('    last : %s' % ', '.join(t for _p, t in ch[-4:]))
    print('\n%d names in chains' % total)


def cmd_heap(args):
    img = pemap.Image(args.image or default_image())
    rva = args.at
    if rva > img.image_size:
        rva = img.rva_of_va(rva)
    off = img.rva_to_off(rva)
    raw = img.data
    back = walk_back(raw, off, args.count) if args.back else []
    fwd, _end = walk(raw, off, args.count)
    if back:
        print('# %d name(s) before 0x%x' % (len(back), rva))
        for p, t in back:
            print('  0x%x  %s' % (img.off_to_rva(p), t))
    print('# %d name(s) from 0x%x' % (len(fwd), rva))
    for p, t in fwd:
        print('  0x%x  %s' % (img.off_to_rva(p), t))


def cmd_lookup(args):
    img = pemap.Image(args.image or default_image())
    sec = img.section('.rdata')
    raw = img.data[sec.raw:sec.raw + sec.rawsize]
    found = chains(raw, args.min_run)
    index = {}
    for start, end, ch in found:
        for p, t in ch:
            index.setdefault(t, []).append(sec.va + p)
    for name in args.names:
        hits = index.get(name, [])
        where = [h for h in hits]
        # A name can also appear outside a chain (a lone literal); say so.
        direct = []
        needle = name.encode('ascii')
        q = 0
        while True:
            i = raw.find(needle, q)
            if i < 0:
                break
            direct.append(sec.va + i)
            q = i + 1
        print('%-24s chain: %d  anywhere-in-.rdata: %d  %s'
              % (name, len(where), len(direct),
                 ' -> ' + ','.join('0x%x' % h for h in where[:4]) if where else ''))


def main(argv=None):
    ap = argparse.ArgumentParser(prog='meta', description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--image', default=None)
    sub = ap.add_subparsers(dest='cmd')

    p = sub.add_parser('scan')
    p.add_argument('--section', default='.rdata')
    p.add_argument('--min-run', dest='min_run', type=int, default=40)
    p.set_defaults(func=cmd_scan)

    p = sub.add_parser('heap')
    p.add_argument('--at', required=True, type=lambda s: int(s, 0))
    p.add_argument('--count', type=int, default=200)
    p.add_argument('--back', action='store_true')
    p.set_defaults(func=cmd_heap)

    p = sub.add_parser('lookup')
    p.add_argument('names', nargs='+')
    p.add_argument('--min-run', dest='min_run', type=int, default=8)
    p.set_defaults(func=cmd_lookup)

    args = ap.parse_args(argv)
    if not getattr(args, 'func', None):
        ap.print_help()
        return 2
    args.func(args)
    return 0


if __name__ == '__main__':
    sys.exit(main())
