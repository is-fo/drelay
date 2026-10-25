#!/usr/bin/env python3
"""census -- what words survive in a stripped NativeAOT image, and where.

The plan's §1 table was built with an ad-hoc scan; this is the reproducible one.
Three questions, in the order they get asked:

  1. **How much text is there?**  Identifier-like runs, distinct identifiers,
     dotted (namespace-qualified) names, and JSON-looking keys.  A trimmed AOT
     image keeps only the metadata reflection or serialisation actually needs, so
     the *census* is a map of what the runtime can still be asked about.
  2. **Is a name present, and in what kind of blob?**  `find` prints the bytes
     around every exact occurrence, which is how `Prefs`/`EnableAimbot` were
     shown to sit in a dense table rather than scattered in code.
  3. **Where does a run sit relative to the others?**  `blob` scans for the dense
     clusters that a metadata or string table produces: consecutive
     NUL-terminated runs with no alignment padding, which code references rarely
     produce by accident.

    python census.py strings  [--section .rdata] [--min 4] [--json OUT]
    python census.py find NAME [NAME ...] [--context 160]
    python census.py blob     [--section .rdata] [--min-density 0.9] [--limit N]

`--image PATH` or `$env:DRELAY_GAME` names the file; otherwise the installed game
is discovered, the same way `xscan.py` does it.
"""
import argparse
import json
import os
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)

import pemap  # noqa: E402
from xscan import default_image  # noqa: E402

PRINTABLE = set(range(0x20, 0x7F))
DOTTED = re.compile(r'^[A-Za-z_][A-Za-z0-9_]*(\.[A-Za-z_][A-Za-z0-9_]*)+$')
IDENT = re.compile(r'^[A-Za-z_][A-Za-z0-9_`<>.]*$')


def runs(raw, minlen):
    """Yield (offset_in_raw, bytes) for printable runs of >= minlen."""
    out = []
    start = None
    for i, c in enumerate(raw):
        if c in PRINTABLE:
            if start is None:
                start = i
        else:
            if start is not None and i - start >= minlen:
                out.append((start, raw[start:i]))
            start = None
    if start is not None and len(raw) - start >= minlen:
        out.append((start, raw[start:]))
    return out


def utf16_runs(raw, minlen):
    out = []
    i = 0
    n = len(raw)
    while i + 1 < n:
        if raw[i] in PRINTABLE and raw[i + 1] == 0:
            start = i
            i += 2
            while i + 1 < n and raw[i] in PRINTABLE and raw[i + 1] == 0:
                i += 2
            if (i - start) // 2 >= minlen:
                out.append((start, bytes(raw[k] for k in range(start, i, 2))))
        else:
            i += 2
    return out


def cmd_strings(args):
    img = pemap.Image(args.image or default_image())
    secs = [img.section(args.section)] if args.section else img.sections
    secs = [s for s in secs if s is not None]
    total = 0
    distinct = set()
    dotted = set()
    ids = set()
    per = {}
    utf16 = 0
    for s in secs:
        raw = img.data[s.raw:s.raw + s.rawsize]
        rs = runs(raw, args.minlen)
        ur = utf16_runs(raw, args.minlen)
        per[s.name] = len(rs)
        total += len(rs)
        utf16 += len(ur)
        for _o, b in rs:
            t = b.decode('ascii', 'replace')
            distinct.add(t)
            if DOTTED.match(t):
                dotted.add(t)
            elif IDENT.match(t):
                ids.add(t)
    print('image        %s' % img.path)
    print('sections     %s' % ','.join(s.name for s in secs))
    print('ascii runs   %d  (%d distinct)  min length %d'
          % (total, len(distinct), args.minlen))
    print('per section  %s' % ', '.join('%s=%d' % (k, v) for k, v in per.items()))
    print('utf16 runs   %d' % utf16)
    print('identifier-like   %d distinct' % len(ids))
    print('dotted names      %d distinct' % len(dotted))
    if args.json:
        with open(args.json, 'w', encoding='utf-8') as fh:
            json.dump({'image': img.path, 'runs': total,
                       'distinct': len(distinct), 'distinct_list': sorted(distinct)},
                      fh, indent=1)
        print('wrote %s' % args.json)
    if args.show:
        for t in sorted(dotted)[:args.show]:
            print('  %s' % t)


def _ctx(raw, off, span):
    lo = max(0, off - span)
    hi = min(len(raw), off + span)
    out = []
    for c in raw[lo:hi]:
        out.append(chr(c) if c in PRINTABLE else ('.' if c == 0 else '?'))
    return ''.join(out)


def cmd_find(args):
    img = pemap.Image(args.image or default_image())
    for name in args.names:
        pats = [(name.encode('ascii'), 'ascii'), (name.encode('utf-16-le'), 'utf16')]
        print('== %s ==' % name)
        for pat, kind in pats:
            off = 0
            hits = 0
            while True:
                i = img.data.find(pat, off)
                if i < 0:
                    break
                hits += 1
                rva = img.off_to_rva(i)
                sec = '?'
                for s in img.sections:
                    if s.raw <= i < s.raw + s.rawsize:
                        sec = s.name
                if hits <= args.limit:
                    print('  %s rva=0x%x off=0x%x %s' % (kind, rva or 0, i, sec))
                    if args.context:
                        raw = img.data[max(0, i - args.context):
                                       i + args.context + len(pat)]
                        print('    %s' % _ctx(raw, min(args.context, i), args.context))
                off = i + 1
            print('  %s: %d hit(s)' % (kind, hits))


def cmd_blob(args):
    """Dense string clusters -- a metadata table, not a code reference."""
    img = pemap.Image(args.image or default_image())
    sec = img.section(args.section or '.rdata')
    raw = img.data[sec.raw:sec.raw + sec.rawsize]
    rs = runs(raw, args.minlen)
    # A run is "dense" when the NUL terminator is immediately followed by the
    # next run: a packed string heap has no alignment padding between names.
    clusters = []
    cur = []
    for o, b in rs:
        end = o + len(b)
        if raw[end:end + 1] != b'\0':
            continue
        if cur and o - cur[-1][1] <= 1 + 8:     # one NUL, at most 8 pad bytes
            cur.append((o, end))
        else:
            if len(cur) >= args.min_run:
                clusters.append((cur[0][0], cur[-1][1], cur))
            cur = [(o, end)]
    if len(cur) >= args.min_run:
        clusters.append((cur[0][0], cur[-1][1], cur))
    clusters.sort(key=lambda c: -(c[1] - c[0]))
    print('%d cluster(s) of >= %d adjacent runs in %s' % (len(clusters), args.min_run,
                                                          sec.name))
    for start, end, items in clusters[:args.limit]:
        rva = sec.va + start
        text = raw[start:end]
        printable = sum(1 for c in text if c in PRINTABLE or c == 0)
        density = printable / float(max(1, len(text)))
        print('\n  0x%x..0x%x  %d bytes, %d runs, density %.3f'
              % (rva, sec.va + end, end - start, len(items), density))
        for o, _e in items[:args.peek]:
            s = raw[o:raw.find(b'\0', o)]
            print('    0x%x  %s' % (sec.va + o, s.decode('ascii', 'replace')[:90]))
        if len(items) > args.peek:
            print('    ... %d more' % (len(items) - args.peek))


def main(argv=None):
    ap = argparse.ArgumentParser(prog='census', description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--image', default=None)
    sub = ap.add_subparsers(dest='cmd')

    p = sub.add_parser('strings')
    p.add_argument('--section', default=None)
    p.add_argument('--min', dest='minlen', type=int, default=4)
    p.add_argument('--json', default=None)
    p.add_argument('--show', type=int, default=0)
    p.set_defaults(func=cmd_strings)

    p = sub.add_parser('find')
    p.add_argument('names', nargs='+')
    p.add_argument('--context', type=int, default=120)
    p.add_argument('--limit', type=int, default=4)
    p.set_defaults(func=cmd_find)

    p = sub.add_parser('blob')
    p.add_argument('--section', default='.rdata')
    p.add_argument('--min', dest='minlen', type=int, default=3)
    p.add_argument('--min-run', dest='min_run', type=int, default=8)
    p.add_argument('--limit', type=int, default=8)
    p.add_argument('--peek', type=int, default=12)
    p.set_defaults(func=cmd_blob)

    args = ap.parse_args(argv)
    if not getattr(args, 'func', None):
        ap.print_help()
        return 2
    args.func(args)
    return 0


if __name__ == '__main__':
    sys.exit(main())
