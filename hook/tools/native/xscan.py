#!/usr/bin/env python3
"""xscan -- the cross-reference map for a stripped image.

Every question the native-hook plan asks about a captured return address has the
same shape: *what is this function, who calls it, what does it read*.  The answers
come from a scan, not from a decompiler, and the scan is expensive enough (24 MB
of `.text`, tens of millions of instructions) that it must be built once and then
queried instead of recomputed.

What is collected, and why each kind earns its place:

  0 mem     `[rip+disp]` operands.  AOT code reaches its own metadata, string
            literals and globals this way; this is the kind that turns a
            `Password: ` string into the function that formats it.
  1 imm64   a 64-bit immediate that lands inside the image.  Function pointers
            and vtable slots the AOT compiler materialises inline.
  2 call    direct `call`/`jmp rel32` into the image.  This *is* the call graph.
  3 rva32   a 32-bit immediate that lands inside the image.  Weaker: iced sees so
            many of these (array bounds, shifts, hash constants) that they are
            off by default and only useful on a specific function.
  4 ptr64   an 8-byte value in `.rdata`/`.data` that points into the image:
            vtables, `MethodTable`-like tables, function-pointer tables.
  5 ptr32   a 4-byte value in `.rdata`/`.data` that points into the image: the
            AOT compiler's own relocation format, and the tables it builds.

The cache is an `.npz` keyed by the image's SHA-256 prefix and size, so a new game
build cannot silently reuse an old map.

    python xscan.py build   [--image PATH]       # build/refresh the cache
    python xscan.py at      ADDR [--kind ...]    # who refers to ADDR
    python xscan.py callers ADDR                 # who calls the function at ADDR
    python xscan.py callees ADDR                 # what the function calls
    python xscan.py stats                        # what is in the cache

ADDR accepts `0x140...` (a VA), `0x...` below the image size (an RVA), or an
export name.
"""
import argparse
import hashlib
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)

import numpy as np  # noqa: E402  (a wheel the repo already uses for the solvers)

import pemap  # noqa: E402

KIND_NAMES = {0: 'mem', 1: 'imm64', 2: 'call', 3: 'rva32', 4: 'ptr64', 5: 'ptr32'}
KIND_IDS = {v: k for k, v in KIND_NAMES.items()}

CACHE_DIR = os.path.join(HERE, '..', '..', 'work', 'native')


def default_image():
    """The installed image, without hard-coding a machine-specific path."""
    cands = []
    env = os.environ.get('DRELAY_GAME')
    if env:
        cands.append(env)
    cands += [
        r"E:\SteamLibrary\steamapps\common\Darza's Dominion\DarzasDominionGame.exe",
        os.path.join(HERE, '..', '..', '..', 'DarzasDominionGame.exe'),
    ]
    for c in cands:
        if c and os.path.isfile(c):
            return os.path.abspath(c)
    raise SystemExit('no image given and none discovered: pass --image PATH '
                     'or set DRELAY_GAME')


def image_key(path):
    h = hashlib.sha256()
    with open(path, 'rb') as fh:
        for chunk in iter(lambda: fh.read(1 << 20), b''):
            h.update(chunk)
    size = os.path.getsize(path)
    return h.hexdigest()[:16], size


def cache_path(path):
    digest, size = image_key(path)
    os.makedirs(CACHE_DIR, exist_ok=True)
    return os.path.join(CACHE_DIR, 'xrefs-%s-%x.npz' % (digest, size))


def parse_addr(img, text):
    """Resolve an address argument to an RVA."""
    t = text.strip()
    if t in img.exports():
        return img.exports()[t]
    v = int(t, 0)
    if img.in_image(v) and v < img.base:
        return v                      # already an RVA
    r = img.rva_of_va(v)
    if r is not None:
        return r
    raise SystemExit('%s is neither an RVA nor a VA inside the image' % text)


# --------------------------------------------------------------------- building
def build(img, root_rva_scan=True):
    try:
        from iced_x86 import Decoder, FlowControl, OpKind
    except ImportError:
        raise SystemExit('iced-x86 is not installed: python -m pip install iced-x86')

    text = img.section('.text')
    if text is None:
        raise SystemExit('the image has no .text section')

    src = []
    dst = []
    kind = []

    data = img.data[text.raw:text.raw + text.rawsize]
    dec = Decoder(64, data, ip=img.base + text.va)
    insn = dec.decode()
    n = 0
    while insn.code != 0 or dec.can_decode:
        ip = insn.ip - img.base           # RVA of this instruction
        # 0: RIP-relative operand.
        if insn.is_ip_rel_memory_operand:
            t = img.rva_of_va(insn.ip_rel_memory_address)
            if t is not None:
                src.append(ip)
                dst.append(t)
                kind.append(0)
        # 2: direct branch inside the image.
        if insn.op_count and insn.op_kind(0) in (OpKind.NEAR_BRANCH64,
                                                OpKind.NEAR_BRANCH32):
            t = img.rva_of_va(insn.near_branch_target)
            if t is not None:
                src.append(ip)
                dst.append(t)
                kind.append(2)
        # 1 / 3: immediates that land inside the image.
        for i in range(insn.op_count):
            k = insn.op_kind(i)
            if k not in (OpKind.IMMEDIATE64, OpKind.IMMEDIATE32):
                continue
            v = insn.immediate(i)
            if k == OpKind.IMMEDIATE64:
                t = img.rva_of_va(v)          # a VA, materialised inline
                if t is not None:
                    src.append(ip)
                    dst.append(t)
                    kind.append(1)
            elif v < img.image_size:          # a bare RVA in a 32-bit immediate
                src.append(ip)
                dst.append(v)
                kind.append(3)
        n += 1
        if not dec.can_decode:
            break
        insn = dec.decode()

    # 4 / 5: pointers stored in the non-executable image.
    for s in img.sections:
        if s.chars & 0x20000000 or s.name in ('.pdata', '.reloc', '.rsrc'):
            continue
        raw = img.data[s.raw:s.raw + s.rawsize]
        if len(raw) < 8:
            continue
        q = np.frombuffer(raw[:len(raw) // 8 * 8], dtype='<u8')
        target = q - img.base
        m = (q >= img.base) & (target < img.image_size)
        for idx in np.nonzero(m)[0]:
            src.append(s.va + int(idx) * 8)
            dst.append(int(target[idx]))
            kind.append(4)
        d = np.frombuffer(raw[:len(raw) // 4 * 4], dtype='<u4')
        m = d < img.image_size
        # A 4-byte pointer that is also a valid u64 prefix above is a false
        # positive at 8-byte alignment; the query side filters by target.
        m &= d >= 0x1000
        for idx in np.nonzero(m)[0]:
            if int(idx) % 2 == 0 and int(idx) * 4 + 8 <= len(raw):
                hi = int(np.frombuffer(raw, dtype='<u4', count=2, offset=int(idx) * 4)[1])
                if hi != 0 and hi < img.image_size:
                    continue              # looks like the low half of a ptr64
            src.append(s.va + int(idx) * 4)
            dst.append(int(d[idx]))
            kind.append(5)

    a_src = np.asarray(src, dtype='<u4')
    a_dst = np.asarray(dst, dtype='<u4')
    a_kind = np.asarray(kind, dtype='<u1')
    order = np.argsort(a_dst, kind='stable')
    return a_src[order], a_dst[order], a_kind[order], n


def save(path, a_src, a_dst, a_kind, ninsn):
    np.savez_compressed(path, src=a_src, dst=a_dst, kind=a_kind,
                        ninsn=np.asarray([ninsn], dtype='<u8'))


def load(path):
    z = np.load(path)
    return z['src'], z['dst'], z['kind'], int(z['ninsn'][0])


def ensure(img, rebuild=False, quiet=False):
    path = cache_path(img.path)
    if rebuild or not os.path.isfile(path):
        if not quiet:
            sys.stderr.write('scanning %s ...\n' % img.path)
        a_src, a_dst, a_kind, n = build(img)
        save(path, a_src, a_dst, a_kind, n)
        if not quiet:
            sys.stderr.write('  %d instructions, %d refs -> %s\n'
                             % (n, len(a_src), path))
    return load(path)


# ---------------------------------------------------------------------- querying
def referrers(img, xr, target, kinds=None):
    src, dst, kind, _ = xr
    lo = np.searchsorted(dst, target, 'left')
    hi = np.searchsorted(dst, target, 'right')
    out = []
    for i in range(lo, hi):
        k = int(kind[i])
        if kinds is not None and k not in kinds:
            continue
        out.append((int(src[i]), k))
    return out


def _fmt_ref(img, rva, k):
    where = ''
    fn = img.function_at(rva)
    if fn:
        where = 'in func 0x%x' % fn[0]
    else:
        s = None
        for sec in img.sections:
            if sec.va <= rva < sec.va + sec.span:
                s = sec
                break
        where = 'in %s' % (s.name if s else '?')
    return '0x%x (%s %s)' % (rva, KIND_NAMES[k], where)


def cmd_at(args):
    img = pemap.Image(args.image or default_image())
    xr = ensure(img, args.rebuild)
    t = parse_addr(img, args.addr)
    kinds = {KIND_IDS[k] for k in args.kind.split(',')} if args.kind else None
    rows = referrers(img, xr, t, kinds)
    print('target 0x%x%s' % (t, ('  ' + img.cstring_note(t)) if hasattr(img, 'cstring_note') else ''))
    fn = img.function_at(t)
    if fn:
        print('  inside function 0x%x..0x%x (%d bytes)' % (fn[0], fn[1], fn[1] - fn[0]))
    print('  %d reference(s)' % len(rows))
    for rva, k in rows[:args.limit]:
        print('   ', _fmt_ref(img, rva, k))
    if len(rows) > args.limit:
        print('    ... %d more (--limit)' % (len(rows) - args.limit))


def cmd_callers(args):
    img = pemap.Image(args.image or default_image())
    xr = ensure(img, args.rebuild)
    t = parse_addr(img, args.addr)
    rows = [r for r in referrers(img, xr, t, {2})]
    print('%d direct caller(s) of 0x%x' % (len(rows), t))
    seen = set()
    for rva, _k in rows:
        fn = img.function_at(rva)
        key = fn[0] if fn else rva
        if key in seen:
            continue
        seen.add(key)
        print('    0x%x  (from 0x%x)' % (key, rva))


def cmd_callees(args):
    img = pemap.Image(args.image or default_image())
    xr = ensure(img, args.rebuild)
    t = parse_addr(img, args.addr)
    fn = img.function_at(t)
    lo_rva, hi_rva = (fn if fn else (t, t + 1))
    src, dst, kind, _ = xr
    sel = (src >= lo_rva) & (src < hi_rva) & (kind == 2)
    rows = sorted(set(int(d) for d in dst[sel]))
    print('0x%x..0x%x calls %d distinct target(s)' % (lo_rva, hi_rva, len(rows)))
    for d in rows:
        e = [n for n, r in img.exports().items() if r == d]
        print('    0x%x%s' % (d, ('  ' + ','.join(e)) if e else ''))


def cmd_stats(args):
    img = pemap.Image(args.image or default_image())
    xr = ensure(img, args.rebuild)
    src, dst, kind, n = xr
    print('image   %s' % img.path)
    print('cache   %s' % cache_path(img.path))
    print('insns   %d' % n)
    print('refs    %d' % len(src))
    for k, name in sorted(KIND_NAMES.items()):
        print('  %-6s %d' % (name, int((kind == k).sum())))


def _fn_range(img, addr):
    t = parse_addr(img, addr)
    fn = img.function_at(t)
    if fn is None:
        raise SystemExit('0x%x is not inside a .pdata function' % t)
    return fn


def cmd_blocks(args):
    """Basic blocks of one function: the split points a hook has to care about.

    A block starts at the function entry, at every branch target inside the
    function, and after every instruction that cannot fall through (an
    unconditional branch or a return).  What the plan needs from this is the set
    of instructions *before* a call -- an anchor's return address lands on the
    instruction after a `call`, and its block is where a detour would resume.
    """
    from iced_x86 import Decoder, Formatter, FormatterSyntax, FlowControl
    img = pemap.Image(args.image or default_image())
    begin, end = _fn_range(img, args.addr)
    raw = img.read(begin, end - begin)
    dec = Decoder(64, raw, ip=img.base + begin)
    fmt = Formatter(FormatterSyntax.MASM)
    insns = []
    starts = {begin}
    while dec.can_decode and dec.ip - img.base < end:
        insn = dec.decode()
        rva = insn.ip - img.base
        insns.append((rva, insn))
        fc = insn.flow_control
        if fc in (FlowControl.UNCONDITIONAL_BRANCH, FlowControl.CONDITIONAL_BRANCH,
                  FlowControl.CALL, FlowControl.INDIRECT_BRANCH):
            pass
        if insn.op_count and insn.op_kind(0) == 3:  # OpKind.NEAR_BRANCH64
            t = img.rva_of_va(insn.near_branch_target)
            if t is not None and begin <= t < end:
                starts.add(t)
        if fc in (FlowControl.UNCONDITIONAL_BRANCH, FlowControl.RETURN,
                  FlowControl.EXCEPTION):
            nxt = rva + insn.len
            if nxt < end:
                starts.add(nxt)
    starts = sorted(starts)
    print('; function 0x%x..0x%x  %d bytes, %d instructions, %d basic block(s)'
          % (begin, end, end - begin, len(insns), len(starts)))
    idx = {s: i for i, s in enumerate(starts)}
    blocks = [[] for _ in starts]
    for rva, insn in insns:
        i = 0
        for j in range(len(starts)):
            if starts[j] <= rva:
                i = j
            else:
                break
        blocks[i].append((rva, insn))
    for i, blk in enumerate(blocks):
        if not blk:
            continue
        term = blk[-1][1]
        print('\n  block %d 0x%x..0x%x  (%d insns)  -> %s'
              % (i, blk[0][0], blk[-1][0] + term.len,
                 len(blk), fmt.format(term)))
        for rva, insn in blk:
            print('    %08x  %s' % (rva, fmt.format(insn)))


def cmd_disasm(args):
    """A linear disassembly with every cross-reference annotated.

    Three annotations matter for a spike: a RIP-relative operand that lands on a
    *string* (so a function's job is readable from its literals), one that lands on
    an *import slot* (the call the anchor hooks), and a direct branch target that is
    an *export* or another function (so a call graph is readable by eye).
    """
    from iced_x86 import Decoder, Formatter, FormatterSyntax
    img = pemap.Image(args.image or default_image())
    start = parse_addr(img, args.addr) if args.addr else None
    if start is None:
        raise SystemExit("disasm needs an address")
    if args.stop is None:
        fn = img.function_at(start)
        stop = fn[1] if fn else start + 256
    else:
        stop = int(args.stop, 0)
        if stop > img.image_size:
            stop = img.rva_of_va(stop)
    raw = img.read(start, stop - start)
    fmt = Formatter(FormatterSyntax.MASM)
    fmt.digit_separator = ''
    dec = Decoder(64, raw, ip=img.base + start)
    exports = {r: n for n, r in img.exports().items()}
    imports = {}
    for dll, tab in img.imports().items():
        for nm, r in tab.items():
            imports[r] = "%s!%s" % (dll.split(".")[0], nm)

    def note_for(t):
        if t in exports:
            return "  ; export %s" % exports[t]
        if t in imports:
            return "  ; import %s" % imports[t]
        fn = img.function_at(t)
        if fn:
            return "  ; func 0x%x" % fn[0]
        s = img.cstr(t, 64)
        if len(s) >= 4 and all(32 <= ord(c) < 127 for c in s):
            return "  ; \"%s\"" % s
        return ""

    print("; 0x%x..0x%x  %s" % (start, stop, img.path))
    n = 0
    while dec.can_decode and dec.ip - img.base < stop:
        insn = dec.decode()
        rva = insn.ip - img.base
        tag = ""
        if insn.is_ip_rel_memory_operand:
            t = img.rva_of_va(insn.ip_rel_memory_address)
            if t is not None:
                tag = "  ; -> 0x%x%s" % (t, note_for(t))
        if insn.op_count and insn.op_kind(0) in (4, 5):   # NEAR_BRANCH32 / 64
            t = img.rva_of_va(insn.near_branch_target)
            if t is not None:
                tag = "  ; -> 0x%x%s" % (t, note_for(t))
        print("%08x  %-44s%s" % (rva, fmt.format(insn), tag))
        n += 1
    print("; %d instructions" % n)


def cmd_qpc_wrapper(args):
    """Find the P/Invoke wrapper of an import slot, and its return address.

    This is the derivation the N1 probe and Gate 1's `callbackrva` both describe:
    a tiny function that loads the import slot, calls it, moves the out-parameter
    into `rax` and returns.  It is *derived* rather than pinned because it moves on
    every game update, and a stale copy in a run script is a hook on a wrong address.

    A candidate is a function that references the slot with a RIP-relative `call`,
    calls nothing inside the image itself, and is short.  The wrapper is the
    shortest candidate; the *return address* printed beside it is the instruction
    after the import call -- exactly the value a detour on that slot observes.
    """
    from iced_x86 import Decoder, Formatter, FormatterSyntax
    img = pemap.Image(args.image or default_image())
    slot_name = args.import_name
    slot = None
    for dll, tab in img.imports().items():
        if slot_name in tab:
            slot = tab[slot_name]
            slot_dll = dll
            break
    if slot is None:
        raise SystemExit('%s is not imported by this image' % slot_name)
    xr = ensure(img, args.rebuild)
    fn_starts = []
    for rva, _k in referrers(img, xr, slot, {0}):
        fn = img.function_at(rva)
        if fn and fn[0] not in fn_starts:
            fn_starts.append(fn[0])
    print('qpc slot 0x%x (%s!%s)' % (slot, slot_dll.split('.')[0], slot_name))
    print('  %d reference(s) in %d function(s)' % (
        len(referrers(img, xr, slot, {0})), len(fn_starts)))
    fmt = Formatter(FormatterSyntax.MASM)
    fmt.digit_separator = ''
    src, dst, kind, _ = xr
    found = []
    for begin in fn_starts:
        fn = img.function_at(begin)
        end = fn[1]
        raw = img.read(begin, end - begin)
        dec = Decoder(64, raw, ip=img.base + begin)
        calls_slot = False
        calls_other = int(((src >= begin) & (src < end) & (kind == 2)).sum())
        n = 0
        return_rva = None
        while dec.can_decode and dec.ip - img.base < end:
            insn = dec.decode()
            rva = insn.ip - img.base
            n += 1
            if insn.is_ip_rel_memory_operand:
                t = img.rva_of_va(insn.ip_rel_memory_address)
                if t == slot:
                    calls_slot = True
                    return_rva = rva + insn.len
        found.append((n, begin, calls_slot, calls_other, return_rva))
    wrappers = sorted([f for f in found if f[2] and f[3] == 0])
    winner = wrappers[0][1] if wrappers else None
    for n, begin, calls_slot, calls_other, return_rva in sorted(found):
        if begin == winner:
            print('  wrapper   0x%-9x %2d instructions' % (begin, n))
        else:
            why = ('calls QPC but also %d in-image function(s)' % calls_other
                   if calls_other else 'does not reach the slot')
            print('  candidate 0x%-9x %2d instructions  (%s)' % (begin, n, why))
    if winner is not None:
        win = [f for f in found if f[1] == winner][0]
        print('  return    0x%x  (the instruction after the import call)' % win[4])
        print('')
        print('  disassembly')
        fn = img.function_at(winner)
        stop = min(fn[1], winner + 64)
        raw2 = img.read(winner, stop - winner)
        dec2 = Decoder(64, raw2, ip=img.base + winner)
        while dec2.can_decode and dec2.ip - img.base < stop:
            i2 = dec2.decode()
            print('    %08x  %s' % (i2.ip - img.base, fmt.format(i2)))
    if not wrappers:
        raise SystemExit('no %s P/Invoke wrapper found (a slot reference exists in '
                         '%d function(s), none is call-only)' % (slot_name, len(fn_starts)))
    return 0


def main(argv=None):
    ap = argparse.ArgumentParser(prog='xscan', description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--image', default=None)
    sub = ap.add_subparsers(dest='cmd')

    p = sub.add_parser('build'); p.add_argument('--rebuild', action='store_true')
    p.set_defaults(func=lambda a: cmd_stats(a))
    p = sub.add_parser('stats'); p.set_defaults(func=cmd_stats)
    p = sub.add_parser('at')
    p.add_argument('addr'); p.add_argument('--kind', default=None)
    p.add_argument('--limit', type=int, default=40)
    p.add_argument('--rebuild', action='store_true')
    p.set_defaults(func=cmd_at)
    p = sub.add_parser('callers')
    p.add_argument('addr'); p.add_argument('--rebuild', action='store_true')
    p.set_defaults(func=cmd_callers)
    p = sub.add_parser('callees')
    p.add_argument('addr'); p.add_argument('--rebuild', action='store_true')
    p.set_defaults(func=cmd_callees)
    p = sub.add_parser('blocks')
    p.add_argument('addr'); p.add_argument('--rebuild', action='store_true')
    p.set_defaults(func=cmd_blocks)
    p = sub.add_parser('disasm')
    p.add_argument('addr', nargs='?', default=None)
    p.add_argument('--stop', default=None)
    p.set_defaults(func=cmd_disasm)
    p = sub.add_parser('qpc-wrapper')
    p.add_argument('--import-name', default='QueryPerformanceCounter')
    p.add_argument('--rebuild', action='store_true')
    p.set_defaults(func=cmd_qpc_wrapper)

    args = ap.parse_args(argv)
    if not getattr(args, 'func', None):
        ap.print_help()
        return 2
    args.func(args)
    return 0


if __name__ == '__main__':
    sys.exit(main())
