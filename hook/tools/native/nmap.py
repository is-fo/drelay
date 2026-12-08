#!/usr/bin/env python3
"""nmap -- one entry point for the NativeAOT image, so a fact has one command.

The five instruments behind it are separate files on purpose (`pemap.py` parses,
`xscan.py` scans, `census.py` counts words, `meta.py` walks name heaps and
`metablob.py` parses the AOT metadata container), but a
spike should not have to remember which one answers which question.  This is the
front door, and `nmap info` reproduces the plan's §1 table in one command.

    python nmap info                      # the §1 facts: sections, exports, imports, functions
    python nmap size-hist                 # the function-size distribution (median 73 bytes)
    python nmap exports                   # the 39 export names
    python nmap imports [--dll KERNEL32]  # imported functions, and the IAT slot of each
    python nmap at ADDR [--kind mem]      # who refers to an address
    python nmap callers ADDR              # direct callers, by containing function
    python nmap callees ADDR              # what the function at ADDR calls
    python nmap blocks ADDR               # its basic blocks, verbatim
    python nmap disasm ADDR [--stop RVA]  # a linear disassembly, annotated
    python nmap qpc-wrapper               # the QPC P/Invoke wrapper, derived
    python nmap strings [--section .rdata]
    python nmap find NAME
    python nmap blob
    python nmap meta-scan                 # dense length-prefixed name heaps
    python nmap meta-heap --at RVA
    python nmap meta-lookup NAME
    python nmap aot-info                  # the EmbeddedMetadata blob: scopes, type count
    python nmap aot-types [--all]         # every type the metadata kept, with members
    python nmap aot-find Player World     # is this type in the metadata
    python nmap aot-type NAME             # one type in full

`--image PATH` or `$env:DRELAY_GAME` names the file.  Every address argument takes
an RVA (`0x15eaaa0`), a preferred-base VA (`0x14015eaaa0`), or an export name.

The one subtraction the tools cannot do for you: a *captured* return address comes
from a live process, where the image may be loaded somewhere other than its
preferred base.  Subtract the runtime module base to get an RVA, then pass the RVA.
"""
import argparse
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)

import pemap  # noqa: E402
import xscan  # noqa: E402
import census  # noqa: E402
import meta  # noqa: E402
import metablob  # noqa: E402

# The instruments keep their own argument parsers, so `nmap at` is exactly
# `xscan at` and there is only one implementation of each fact.  argparse cannot
# hand a subparser's raw argv to another parser, so a delegated command is
# declared here with a REMAINDER that is forwarded verbatim.
DELEGATED = {
    "at": (xscan.main, "at"),
    "callers": (xscan.main, "callers"),
    "callees": (xscan.main, "callees"),
    "blocks": (xscan.main, "blocks"),
    "disasm": (xscan.main, "disasm"),
    "qpc-wrapper": (xscan.main, "qpc-wrapper"),
    "strings": (census.main, "strings"),
    "find": (census.main, "find"),
    "blob": (census.main, "blob"),
    "meta-scan": (meta.main, "scan"),
    "meta-heap": (meta.main, "heap"),
    "meta-lookup": (meta.main, "lookup"),
    "aot-info": (metablob.main, "info"),
    "aot-types": (metablob.main, "types"),
    "aot-find": (metablob.main, "find"),
    "aot-type": (metablob.main, "type"),
}


def _image(args):
    return pemap.Image(args.image or xscan.default_image())


def cmd_info(args):
    img = _image(args)
    info = pemap.as_dict(img)
    print('image           %s' % info['path'])
    print('file size       %d bytes' % info['size'])
    print('preferred base  0x%x   image size 0x%x' % (info['base'], info['image_size']))
    print('machine         0x%x%s' % (info['machine'],
                                      '  (PE32+ / x64)' if info['pe32plus'] else ''))
    print('entry rva       0x%x' % info['entry_rva'])
    print('')
    print('sections')
    for s in info['sections']:
        print('  %-8s va=0x%-9x vsize=%-10d rawsize=%-10d'
              % (s['name'], s['va'], s['vsize'], s['rawsize']))
    print('')
    print('data directories (non-empty)')
    for d in info['dirs']:
        if d['size']:
            print('  [%2d] rva=0x%-9x size=%d' % (d['index'], d['rva'], d['size']))
    print('')
    print('functions (RUNTIME_FUNCTION in .pdata)  %d' % info['functions'])
    print('exports                                 %d' % len(info['exports']))
    print('imports')
    for dll, n in info['imports'].items():
        print('  %-32s %d' % (dll, n))
    lc = info['load_config']
    if lc.get('_present'):
        print('')
        print('load config   guard_flags=0x%x cf_table=0x%x cf_count=%d'
              % (lc['guard_flags'], lc['guard_cf_function_table'],
                 lc['guard_cf_function_count']))
    if args.json:
        import json
        with open(args.json, 'w', encoding='utf-8') as fh:
            json.dump(info, fh, indent=1)
        print('\nwrote %s' % args.json)


def cmd_size_hist(args):
    img = _image(args)
    sizes = sorted(e - b for b, e, _u in img.functions())
    n = len(sizes)
    print('functions %d' % n)
    print('min       %d' % sizes[0])
    print('median    %d' % sizes[n // 2])
    print('p90       %d' % sizes[int(n * 0.90)])
    print('p99       %d' % sizes[int(n * 0.99)])
    print('max       %d' % sizes[-1])
    print('total     %d bytes of code' % sum(sizes))
    print('')
    edges = [16, 32, 64, 96, 128, 192, 256, 512, 1024, 4096, 65536]
    lo = 0
    for e in edges:
        c = sum(1 for s in sizes if lo <= s < e)
        print('  %6d..%-6d %7d  %s' % (lo, e, c, '#' * int(60.0 * c / n)))
        lo = e
    c = sum(1 for s in sizes if s >= lo)
    print('  %6d..       %7d  %s' % (lo, c, '#' * int(60.0 * c / n)))


def cmd_exports(args):
    img = _image(args)
    for name, rva in sorted(img.exports().items()):
        print('0x%-9x %s' % (rva, name))


def cmd_imports(args):
    img = _image(args)
    for dll, tab in sorted(img.imports().items()):
        if args.dll and args.dll.lower() not in dll.lower():
            continue
        print('%s  (%d)' % (dll, len(tab)))
        for name, rva in sorted(tab.items(), key=lambda kv: kv[1]):
            print('  0x%-9x %s' % (rva, name))


def main(argv=None):
    """Split the command line by hand, then hand each half to its own parser.

    argparse cannot forward raw argv to another parser: `REMAINDER` looks like it
    should, but the *parent* parser still tries to consume optionals, so
    `nmap aot-types --limit 2` reaches `metablob.py` as `types --limit` and the
    value is silently dropped.  The split is therefore done here: the first
    non-`--image` token names the command, everything after it is that command's
    argv, verbatim.
    """
    raw = list(sys.argv[1:] if argv is None else argv)
    image = None
    rest = []
    i = 0
    while i < len(raw):
        a = raw[i]
        if a == "--image" and i + 1 < len(raw):
            image = raw[i + 1]
            i += 2
            continue
        if a.startswith("--image="):
            image = a.split("=", 1)[1]
            i += 1
            continue
        rest.append(a)
        i += 1

    if not rest:
        print(__doc__)
        return 2
    cmd, tail = rest[0], rest[1:]

    if cmd in DELEGATED:
        func, subcmd = DELEGATED[cmd]
        argv = [subcmd] + tail
        if image:
            argv = ["--image", image] + argv
        return func(argv)

    ap = argparse.ArgumentParser(prog="nmap")
    ap.add_argument("--image", default=None)
    sub = ap.add_subparsers(dest="cmd")
    p = sub.add_parser("info")
    p.add_argument("--json", default=None)
    p.set_defaults(func=cmd_info)
    sub.add_parser("size-hist").set_defaults(func=cmd_size_hist)
    sub.add_parser("exports").set_defaults(func=cmd_exports)
    p = sub.add_parser("imports")
    p.add_argument("--dll", default=None)
    p.set_defaults(func=cmd_imports)

    args = ap.parse_args([cmd] + tail)
    args.image = image
    if not getattr(args, "func", None):
        print(__doc__)
        return 2
    args.func(args)
    return 0


if __name__ == "__main__":
    sys.exit(main())
