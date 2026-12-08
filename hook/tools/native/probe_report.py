#!/usr/bin/env python3
"""probe_report -- read an N1 probe log and say what the frame rate was.

The probe writes snapshots; the hard part is reading them.  A quarter of a million
`QueryPerformanceCounter` calls a second looks like a frame loop and is not one, so
the report sorts every return address into the three questions a spike actually has:

  * **the frame** -- a site whose rate is 40-80/s (or a clean multiple, for a site
    that runs twice a frame).  This is what N1 is looking for;
  * **the noise** -- a site above 1 000/s.  Worth knowing by name, because it is what
    a naive detour would have run on every call;
  * **the rest** -- everything else, listed but not interpreted.

    python probe_report.py <log> [--image PATH] [--json OUT] [-q]

`--image` names the exe so site RVAs can be resolved to `.pdata` functions and their
sizes; without it the report still works, it just prints bare addresses.

Exit codes: 0 the log parsed (whatever it says), 2 the log is missing or unreadable.
"""
import argparse
import json
import os
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)

SNAP = re.compile(r'^== t=([0-9.]+)s \(interval ([0-9.]+)s\) ==')
ANCHOR = re.compile(r'^(\S+)\s+(\S+)\s+(hooked|seen)\s+hits=(-?\d+) rate=([0-9.]+)/s '
                    r'sites=(\d+)(?:\s+unrecorded=(-?\d+))?')
SITE = re.compile(r'^\s+site 0x([0-9a-f]+)\s+hits=(-?\d+)')
PAYLOAD = re.compile(r'^\s+payload (\w+) len=(\d+) hex=([0-9a-f ]+)')


def parse(path):
    """(header lines, per-snapshot [{elapsed, interval, anchors{name: {rate, sites}}}])."""
    if not os.path.isfile(path):
        raise SystemExit('no such log: %s' % path)
    with open(path, 'r', encoding='utf-8', errors='replace') as fh:
        lines = fh.read().splitlines()

    header = []
    snaps = []
    cur = None
    anchor = None
    for line in lines:
        m = SNAP.match(line)
        if m:
            cur = {'elapsed': float(m.group(1)), 'interval': float(m.group(2)),
                   'anchors': {}}
            snaps.append(cur)
            anchor = None
            continue
        m = ANCHOR.match(line)
        if m and cur is not None:
            anchor = m.group(1)
            cur['anchors'][anchor] = {
                'symbol': m.group(2),
                'hooked': m.group(3) == 'hooked',
                'hits': int(m.group(4)),
                'rate': float(m.group(5)),
                'declared_sites': int(m.group(6)),
                'unrecorded': int(m.group(7) or 0),
                'sites': [],
            }
            continue
        m = SITE.match(line)
        if m and cur is not None and anchor is not None:
            cur['anchors'][anchor]['sites'].append(
                {'rva': int(m.group(1), 16), 'hits': int(m.group(2))})
            continue
        if not snaps and not line.strip().startswith(('==', 'site', 'payload')):
            header.append(line)
    return header, snaps


def classify(rate):
    """'frame', 'multiple' (runs more than once a frame), 'hot', 'slow'."""
    if 40.0 <= rate <= 80.0:
        return 'frame'
    if 80.0 < rate <= 260.0:
        return 'multiple'
    if rate > 1000.0:
        return 'hot'
    if rate > 0.0:
        return 'slow'
    return 'idle'


_IMAGES = {}


def resolve(image, rva):
    """(function_start, function_size) for a site RVA, or (None, None)."""
    try:
        import pemap
        img = _IMAGES.get(image)
        if img is None:
            img = pemap.Image(image)
            _IMAGES[image] = img
    except Exception:
        return None, None
    fn = img.function_at_lenient(rva)
    if not fn:
        return None, None
    return fn[0], fn[1] - fn[0]


def analyse(snaps, image=None):
    """Merge every snapshot into one per-site table over the whole log.

    Two numbers qualify the per-site table, and both matter when reading a FRAME
    verdict:

      * ``seen_sites`` -- how many distinct return addresses the probe had a slot
        for.  The log prints only the *selection* described in ProbeSnapshot
        (frame-band sites, then the hottest), so a site that is absent from the
        log may still have been seen and simply ranked below the cut;
      * ``unrecorded`` -- calls whose return address never got a slot because the
        table was full.  Non-zero means "no site for this caller", not "no caller".
    """
    totals = {}
    windows = 0
    for s in snaps:
        windows += 1
        interval = s['interval'] or 5.0
        for name, a in s['anchors'].items():
            t = totals.setdefault(name, {'symbol': a['symbol'], 'hooked': a['hooked'],
                                         'wins': 0, 'rate_sum': 0.0, 'rate_max': 0.0,
                                         'seen_sites': 0, 'printed_sites': 0,
                                         'unrecorded': 0, 'sites': {}})
            t['wins'] += 1
            t['rate_sum'] += a['rate']
            t['rate_max'] = max(t['rate_max'], a['rate'])
            t['seen_sites'] = max(t['seen_sites'], a['declared_sites'])
            t['unrecorded'] = max(t['unrecorded'], a.get('unrecorded', 0))
            t['printed_sites'] = max(t['printed_sites'], len(a['sites']))
            for site in a['sites']:
                # A rate must divide by the window it was measured in: the last
                # snapshot of a short run covers less than 5 s, and dividing every
                # window by 5 would under-report it.
                st = t['sites'].setdefault(site['rva'],
                                           {'hits': 0, 'windows': 0, 'secs': 0.0})
                st['hits'] += site['hits']
                st['windows'] += 1
                st['secs'] += interval

    out = {'windows': windows, 'anchors': {}}
    for name, t in totals.items():
        per_win = t['rate_sum'] / t['wins'] if t['wins'] else 0.0
        sites = []
        for rva, st in sorted(t['sites'].items()):
            rate = st['hits'] / st['secs'] if st['secs'] else 0.0
            entry = {'rva': rva, 'hits': st['hits'], 'windows': st['windows'],
                     'rate': round(rate, 2), 'class': classify(rate)}
            if image:
                start, size = resolve(image, rva)
                if start is not None:
                    entry['function'] = start
                    entry['function_size'] = size
            sites.append(entry)
        sites.sort(key=lambda e: -e['rate'])
        out['anchors'][name] = {'symbol': t['symbol'], 'hooked': t['hooked'],
                                'windows': t['wins'], 'rate_mean': round(per_win, 1),
                                'rate_max': round(t['rate_max'], 1),
                                'seen_sites': t['seen_sites'],
                                'printed_sites': t['printed_sites'],
                                'unrecorded': t['unrecorded'],
                                'sites': sites}
    return out


def report(path, image=None, quiet=False):
    header, snaps = parse(path)
    if not snaps:
        print('%s: no snapshots -- the probe wrote a header and nothing else' % path)
        return 1
    data = analyse(snaps, image)
    data['log'] = path
    data['seconds'] = snaps[-1]['elapsed']

    if not quiet:
        print('probe log   %s' % path)
        for line in header:
            if line.strip():
                print('            %s' % line.strip())
        print('snapshots   %d over %.0f s' % (len(snaps), data['seconds']))
        print('')
        print('%-10s %-38s %12s %6s %7s %11s'
              % ('anchor', 'symbol', 'rate/s', 'seen', 'listed', 'unrecorded'))
        for name, a in sorted(data['anchors'].items()):
            print('%-10s %-38s %12.1f %6d %7d %11d'
                  % (name, a['symbol'], a['rate_mean'], a['seen_sites'],
                     a['printed_sites'], a['unrecorded']))
        if any(a['unrecorded'] for a in data['anchors'].values()):
            print('')
            print('UNRECORDED  some calls had no slot for their return address: the site '
                  'table')
            print('            overflowed, so those callers are missing from the site '
                  'table,')
            print('            not absent from the process.')

    frames = []
    multiples = []
    hot = []
    for name, a in data['anchors'].items():
        for s in a['sites']:
            if s['class'] == 'frame':
                frames.append((name, s))
            elif s['class'] == 'multiple':
                multiples.append((name, s))
            elif s['class'] == 'hot':
                hot.append((name, s))

    if not quiet:
        print('')
    if frames:
        frames.sort(key=lambda x: -x[1]['rate'])
        # The frame is the median of the frame-rate sites: a single outlier cannot
        # move it, and the ones at 2x are visible next to it.
        rates = sorted(s['rate'] for _n, s in frames)
        median = rates[len(rates) // 2]
        data['frame_hz'] = median
        data['frame_sites'] = [{'anchor': n, 'rva': s['rva'], 'rate': s['rate'],
                                'function': s.get('function')} for n, s in frames]
        if not quiet:
            print('FRAME       %.1f Hz (median of %d frame-rate sites)' % (median, len(frames)))
            for name, s in frames:
                fn = (' in func 0x%x (%d bytes)' % (s['function'], s['function_size'])
                      if s.get('function') else '')
                print('            %-8s 0x%-8x %8.1f/s%s'
                      % (name, s['rva'], s['rate'], fn))
    else:
        data['frame_hz'] = None
        if not quiet:
            print('FRAME       none -- no listed site ran at 40-80/s in this log')
            listed = sum(a['printed_sites'] for a in data['anchors'].values())
            seen = sum(a['seen_sites'] for a in data['anchors'].values())
            if seen > listed:
                print('            (%d distinct sites were seen and %d listed: the probe '
                      'prints' % (seen, listed))
                print('            the frame band and the hottest, so a quiet site can be '
                      'unlisted)')

    if multiples:
        multiples.sort(key=lambda x: -x[1]['rate'])
        data['multiple_sites'] = [{'anchor': n, 'rva': s['rva'], 'rate': s['rate']}
                                  for n, s in multiples]
        if not quiet:
            base = data.get('frame_hz')
            print('')
            print('MULTIPLE    %d site(s) above one call per frame' % len(multiples))
            for name, s in multiples:
                ratio = (' = %.1fx the frame' % (s['rate'] / base)) if base else ''
                fn = (' in func 0x%x' % s['function']) if s.get('function') else ''
                print('            %-8s 0x%-8x %8.1f/s%s%s'
                      % (name, s['rva'], s['rate'], ratio, fn))

    if hot:
        hot.sort(key=lambda x: -x[1]['rate'])
        data['hot_sites'] = [{'anchor': n, 'rva': s['rva'], 'rate': s['rate']}
                             for n, s in hot[:8]]
        if not quiet:
            print('')
            print('NOISE       %d site(s) above 1 000/s -- a detour on one of these runs '
                  'per call, not per frame' % len(hot))
            for name, s in hot[:8]:
                fn = (' in func 0x%x' % s['function']) if s.get('function') else ''
                print('            %-8s 0x%-8x %10.0f/s%s'
                      % (name, s['rva'], s['rate'], fn))

    # Payloads are evidence of the wire, not of the frame; count them so an empty
    # wire is stated rather than inferred from the absence of a line.
    payloads = 0
    with open(path, 'r', encoding='utf-8', errors='replace') as fh:
        for line in fh:
            if PAYLOAD.match(line):
                payloads += 1
    data['payload_dumps'] = payloads
    if not quiet:
        print('')
        if payloads:
            print('PAYLOADS    %d dumped (the first bytes of each send)' % payloads)
        else:
            print('PAYLOADS    none -- nothing was sent through WSASend/send, so the wire '
                  'anchors are untested by this run')
    return 0


def main(argv=None):
    ap = argparse.ArgumentParser(prog='probe_report', description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('log')
    ap.add_argument('--image', default=None, help='the exe, to resolve site RVAs')
    ap.add_argument('--json', default=None)
    ap.add_argument('-q', '--quiet', action='store_true')
    args = ap.parse_args(argv)

    try:
        sys.stdout.reconfigure(encoding='utf-8', errors='replace')
    except AttributeError:
        pass

    code = report(args.log, args.image, args.quiet)
    if args.json:
        header, snaps = parse(args.log)
        data = analyse(snaps, args.image) if snaps else {}
        data['log'] = args.log
        with open(args.json, 'w', encoding='utf-8') as fh:
            json.dump(data, fh, indent=1)
        if not args.quiet:
            print('\nwrote %s' % args.json)
    return code


if __name__ == '__main__':
    sys.exit(main())
