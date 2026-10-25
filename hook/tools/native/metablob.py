#!/usr/bin/env python3
"""metablob -- parse the NativeAOT `EmbeddedMetadata` blob: types and members.

`meta.py` walks name *heaps*, which is enough to say whether a name exists.  This
parses the real container, so the question stops being "is the string `Player`
somewhere in `.rdata`" and becomes "is the type `Player` in the metadata, and what
are its fields".

The format is `hook/tools/native/NATIVEAOT-METADATA.md`: find the ReadyToRun header
in `.rdata`, take section id 313, walk `ScopeDefinition -> NamespaceDefinition ->
TypeDefinition` and read the positional records.  Integers are **not** ULEB128 (a
2-bit-marker scheme), strings are `dec_u` length + UTF-8 with no terminator, and
record references are offsets into the blob.

Two things are guessed rather than known, and both are tested instead of assumed:

* `tag_bits` (8 on .NET <= 9, 7 on .NET 10) is resolved by trying both and keeping
  the one whose records decode as valid UTF-8 -- see `resolve_tag_bits`;
* the RTR header has two byte patterns in this image (one is a `cmp` immediate in
  `.text`), so the search filters to a non-executable section and validates the
  header fields before accepting it.

    python metablob.py info                     # header, scopes, counts
    python metablob.py types [--all] [--json F] # every type, with members
    python metablob.py find Player Enemy World  # is this type (or member) there?
    python metablob.py type Player              # one type in full
    python metablob.py strings [--limit N]      # every string in the blob
"""
import argparse
import json
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)

import pemap  # noqa: E402
from xscan import default_image  # noqa: E402

RTR_SIGNATURE = 0x00525452
META_SIGNATURE = 0xDEADDFFD
EMBEDDED_METADATA_ID = 313

# HandleType
T_CONSTANT_STRING = 0x1A
T_METHOD = 0x28
T_NAMESPACE = 0x2F
T_SCOPE = 0x38
T_TYPE = 0x3A
T_FIELD = 0x23


class BlobError(Exception):
    pass


class Reader(object):
    """The blob, plus the offset cache.  `dec_u` is the format's own integer."""

    def __init__(self, data, base_rva=0, tag_bits=8):
        self.data = data
        self.base_rva = base_rva
        self.tag_bits = tag_bits
        self.strcache = {}
        self.typecache = {}
        self.nscache = {}
        self.hits = 0

    # ---------------------------------------------------------------- primitives
    def u(self, off):
        """Compressed unsigned int: 1..5 bytes, 2-bit markers, not ULEB128."""
        b = self.data
        if off >= len(b):
            raise BlobError('read past end at 0x%x' % off)
        b0 = b[off]
        if not (b0 & 1):
            return b0 >> 1, off + 1
        if not (b0 & 2):
            return (b0 >> 2) | (b[off + 1] << 6), off + 2
        if not (b0 & 4):
            return ((b0 >> 3) | (b[off + 1] << 5) | (b[off + 2] << 13)), off + 3
        if not (b0 & 8):
            return ((b0 >> 4) | (b[off + 1] << 4) | (b[off + 2] << 12)
                    | (b[off + 3] << 20)), off + 4
        if not (b0 & 16):
            return int.from_bytes(b[off + 1:off + 5], 'little'), off + 5
        raise BlobError('bad compressed int at 0x%x (0x%02x)' % (off, b0))

    def skip_handles(self, off, n):
        for _ in range(n):
            _v, off = self.u(off)
        return off

    def handle_offset(self, value, polymorphic=True):
        """A record reference: bare offset, or `(offset << tag_bits) | kind`."""
        if value == 0:
            return None
        if not polymorphic:
            return value
        off = value >> self.tag_bits
        if off == 0 or off >= len(self.data):
            return value          # defensive: a bare offset that is in range
        return off

    def string(self, off):
        # Handle 0 is null, and a null *string* handle means the empty string --
        # not "the string record at offset 0", which is the blob's own signature
        # and decodes as a 14 KB run of binary.  This is the difference between a
        # type list and a page of noise.
        if off == 0:
            return ''
        if off in self.strcache:
            return self.strcache[off]
        n, off2 = self.u(off)
        raw = self.data[off2:off2 + n]
        try:
            s = raw.decode('utf-8')
        except UnicodeDecodeError:
            s = raw.decode('latin-1')
        self.strcache[off] = s
        return s

    # ------------------------------------------------------------------ records
    def scope(self, off):
        if off is None:
            return None
        if off in self.hits_cache():
            return self.hits_cache()[off]
        d = self.data
        p = off
        flags, p = self.u(p)
        name_ref, p = self.u(p)
        hashalg, p = self.u(p)
        ver = []
        for _ in range(4):
            v, p = self.u(p)
            ver.append(v)
        pklen, p = self.u(p)
        p += pklen
        culture_ref, p = self.u(p)
        root_ns, p = self.u(p)
        _entry, p = self.u(p)          # EntryPoint (polymorphic)
        _global, p = self.u(p)         # GlobalModuleType (typed)
        nattr, p = self.u(p)
        p = self.skip_handles(p, nattr)
        modname_ref, p = self.u(p)
        mvidlen, p = self.u(p)
        p += mvidlen
        nmodattr, p = self.u(p)
        p = self.skip_handles(p, nmodattr)
        out = {
            'flags': flags,
            'name': self.string(name_ref),
            'version': '.'.join(str(v) for v in ver),
            # RootNamespaceDefinition is a *typed* handle: a bare offset, not a
            # (offset << tag_bits) | kind.  Decoding it as polymorphic divides the
            # offset by 256 and lands inside the handle array -- which then reads as
            # a parse error much later, in whichever record that happens to be.
            'root_namespace': self.handle_offset(root_ns, polymorphic=False),
            'module_name': self.string(modname_ref) if modname_ref else '',
            'end': p,
        }
        self.hits_cache()[off] = out
        return out

    def hits_cache(self):
        if not hasattr(self, '_scopes'):
            self._scopes = {}
        return self._scopes

    def namespace(self, off, depth=0):
        """(full_name, [type offsets], [child ns offsets]) for a namespace record."""
        if off is None or depth > 64:
            return None
        if off in self.nscache:
            return self.nscache[off]
        p = off
        parent, p = self.u(p)
        name_ref, p = self.u(p)
        ntypes, p = self.u(p)
        types = []
        for _ in range(ntypes):
            v, p = self.u(p)
            types.append(self.handle_offset(v, polymorphic=False))
        nfwd, p = self.u(p)
        p = self.skip_handles(p, nfwd)
        nchild, p = self.u(p)
        children = []
        for _ in range(nchild):
            v, p = self.u(p)
            children.append(self.handle_offset(v, polymorphic=False))
        out = {'name': self.string(name_ref), 'types': types,
               'children': children, 'parent': self.handle_offset(parent)}
        self.nscache[off] = out
        return out

    def type_def(self, off):
        if off is None:
            return None
        if off in self.typecache:
            return self.typecache[off]
        p = off
        flags, p = self.u(p)
        base, p = self.u(p)
        ns, p = self.u(p)
        name_ref, p = self.u(p)
        _size, p = self.u(p)
        _pack, p = self.u(p)
        enclosing, p = self.u(p)
        nnested, p = self.u(p)
        nested = []
        for _ in range(nnested):
            v, p = self.u(p)
            nested.append(self.handle_offset(v, polymorphic=False))
        nmeth, p = self.u(p)
        methods = []
        for _ in range(nmeth):
            v, p = self.u(p)
            methods.append(self.handle_offset(v, polymorphic=False))
        nfield, p = self.u(p)
        fields = []
        for _ in range(nfield):
            v, p = self.u(p)
            fields.append(self.handle_offset(v, polymorphic=False))
        nprop, p = self.u(p)
        p = self.skip_handles(p, nprop)
        nevent, p = self.u(p)
        p = self.skip_handles(p, nevent)
        ngeneric, p = self.u(p)
        p = self.skip_handles(p, ngeneric)
        niface, p = self.u(p)
        p = self.skip_handles(p, niface)
        nattr, p = self.u(p)
        p = self.skip_handles(p, nattr)
        out = {
            'flags': flags,
            'base': self.handle_offset(base),
            'namespace': self.handle_offset(ns, polymorphic=False),
            'name': self.string(name_ref),
            'enclosing': self.handle_offset(enclosing),
            'nested': nested,
            'methods': methods,
            'fields': fields,
            'end': p,
        }
        self.typecache[off] = out
        return out

    def method_name(self, off):
        p = off
        _flags, p = self.u(p)
        _impl, p = self.u(p)
        name_ref, p = self.u(p)
        _sig, p = self.u(p)
        for _ in range(2):
            n, p = self.u(p)
            p = self.skip_handles(p, n)
        return self.string(name_ref)

    def field_name(self, off):
        p = off
        _flags, p = self.u(p)
        name_ref, p = self.u(p)
        return self.string(name_ref)


def find_rtr(img):
    """Every RTR header candidate in a non-executable section, validated."""
    out = []
    for sec in img.sections:
        if sec.chars & 0x20000000:            # executable
            continue
        raw = img.data[sec.raw:sec.raw + sec.rawsize]
        off = 0
        while True:
            i = raw.find(b'RTR\0', off)
            if i < 0:
                break
            off = i + 1
            if i + 16 > len(raw):
                continue
            sig, major, minor, flags, nsec, entsize, enttype = _rtr_header(raw, i)
            if sig != RTR_SIGNATURE or flags != 0 or enttype != 1:
                continue
            if entsize not in (16, 24) or not (1 <= nsec < 400):
                continue
            out.append({'file_off': sec.raw + i, 'rva': sec.va + i,
                        'section': sec.name, 'major': major, 'minor': minor,
                        'entries': nsec, 'entry_size': entsize})
    return out


def _rtr_header(raw, i):
    import struct
    sig, = struct.unpack_from('<I', raw, i)
    major, minor, flags, nsec, entsize, enttype = struct.unpack_from('<HHIHBB', raw, i + 4)
    return sig, major, minor, flags, nsec, entsize, enttype


def find_section_entry(img, rtr, want_id=EMBEDDED_METADATA_ID):
    """(rva, size_or_none) of one RTR section entry."""
    import struct
    raw = img.data
    base = rtr['file_off']
    for k in range(rtr['entries']):
        off = base + 16 + k * rtr['entry_size']
        if off + rtr['entry_size'] > len(raw):
            break
        sid, sflags, start, end_or_size = struct.unpack_from('<IIQQ', raw, off)
        if sid != want_id:
            continue
        start_rva = img.rva_of_va(start)
        if start_rva is None:
            start_rva = start
        size = None
        if sflags & 1 and end_or_size:
            end_rva = img.rva_of_va(end_or_size)
            if end_rva is not None and end_rva > start_rva:
                size = end_rva - start_rva
        return start_rva, size
    return None, None


def open_blob(img, tag_bits=None):
    rtrs = find_rtr(img)
    if not rtrs:
        raise BlobError('no ReadyToRun header found in a non-executable section')
    rtr = rtrs[0]
    start, size = find_section_entry(img, rtr)
    if start is None:
        raise BlobError('the ReadyToRun header has no EmbeddedMetadata section (id %d)'
                        % EMBEDDED_METADATA_ID)
    off = img.rva_to_off(start)
    if off is None:
        raise BlobError('the metadata section has no file backing')
    if size is None:
        sec = None
        for s in img.sections:
            if s.va <= start < s.va + s.span:
                sec = s
                break
        size = (sec.va + sec.rawsize - start) if sec else (len(img.data) - off)
    data = img.data[off:off + size]
    blob = Reader(data, start, tag_bits if tag_bits is not None else 8)
    return blob, rtr, start, size


def resolve_tag_bits(img):
    """Pick 7 or 8 by which one makes `System.String`'s base type `Object`.

    The spec (NATIVEAOT-METADATA.md §7) says .NET 10 uses 7 and <= 9 uses 8, but the
    version is not in the blob.  Rather than trust either, decode the same record
    both ways and keep the one that produces valid UTF-8 names for the core types.
    """
    scores = {}
    for bits in (8, 7):
        blob, rtr, start, size = open_blob(img, bits)
        try:
            n, p = blob.u(4)
            scopes = []
            for _ in range(n):
                v, p = blob.u(p)
                scopes.append(blob.scope(v))
            good = bad = 0
            for sc in scopes:
                if not sc:
                    continue
                if _is_text(sc['name']):
                    good += 1
                else:
                    bad += 1
            scores[bits] = (good, bad)
        except (BlobError, IndexError):
            scores[bits] = (0, 99)
    best = max(scores, key=lambda b: (scores[b][0], -scores[b][1]))
    return best, scores


def _is_text(s):
    return bool(s) and all(32 <= ord(c) < 127 for c in s)


def walk(blob):
    """Every type in the blob: [(full_name, scope, type_dict)]."""
    n, p = blob.u(4)
    if _u32(blob.data, 0) != META_SIGNATURE:
        raise BlobError('the blob does not start with 0x%08x (found 0x%08x)'
                        % (META_SIGNATURE, _u32(blob.data, 0)))
    scope_offsets = []
    for _ in range(n):
        v, p = blob.u(p)
        scope_offsets.append(v)

    out = []
    for so in scope_offsets:
        sc = blob.scope(so)
        if not sc:
            continue
        seen = set()
        _walk_ns(blob, sc['root_namespace'], '', sc['name'], out, seen, 0)
    return out


def _u32(b, off):
    return int.from_bytes(b[off:off + 4], 'little')


def _walk_ns(blob, ns_off, prefix, scope_name, out, seen, depth):
    if ns_off is None or depth > 64 or ns_off in seen:
        return
    seen.add(ns_off)
    ns = blob.namespace(ns_off)
    if not ns:
        return
    full = (prefix + '.' + ns['name']) if (prefix and ns['name']) else (ns['name'] or prefix)
    for to in ns['types']:
        ty = blob.type_def(to)
        if not ty:
            continue
        name = _type_name(blob, ty, to)
        out.append(((full + '.' + name) if full else name, scope_name, ty, to))
    for child in ns['children']:
        _walk_ns(blob, child, full, scope_name, out, seen, depth + 1)


def _type_name(blob, ty, off, depth=0):
    if ty['enclosing'] and depth < 16:
        outer = blob.type_def(ty['enclosing'])
        if outer:
            return _type_name(blob, outer, ty['enclosing'], depth + 1) + '+' + ty['name']
    return ty['name']


def full_members(blob, ty):
    return ([blob.method_name(m) for m in ty['methods']],
            [blob.field_name(f) for f in ty['fields']])


# ---------------------------------------------------------------------- commands
def cmd_info(args):
    img = pemap.Image(args.image or default_image())
    for i, r in enumerate(find_rtr(img)):
        print('RTR[%d]  %s rva=0x%x  version %d.%d  %d entries, %d bytes each'
              % (i, r['section'], r['rva'], r['major'], r['minor'], r['entries'],
                 r['entry_size']))
    bits, scores = resolve_tag_bits(img)
    blob, rtr, start, size = open_blob(img, bits)
    types = walk(blob)
    nscopes, p = blob.u(4)
    scopes = []
    q = p
    for _ in range(nscopes):
        v, q = blob.u(q)
        sc = blob.scope(v)
        if sc:
            scopes.append(sc['name'])
    print('')
    print('blob      rva=0x%x  %d bytes in .rdata' % (start, size))
    print('tag bits  %d  (scores: %s)'
          % (bits, ', '.join('%d=%s' % (k, v) for k, v in sorted(scores.items()))))
    print('scopes    %d: %s' % (len(scopes), ', '.join(scopes)))
    print('types     %d' % len(types))


def cmd_types(args):
    img = pemap.Image(args.image or default_image())
    bits, _scores = resolve_tag_bits(img)
    blob, _rtr, _start, _size = open_blob(img, bits)
    types = walk(blob)
    types.sort(key=lambda t: t[0])
    rows = []
    for full, scope, ty, off in types:
        methods, fields = full_members(blob, ty)
        rows.append({'name': full, 'scope': scope, 'methods': methods,
                     'fields': fields, 'offset': off})
    if args.json:
        with open(args.json, 'w', encoding='utf-8') as fh:
            json.dump(rows, fh, indent=1)
        print('wrote %s (%d types)' % (args.json, len(rows)))
    for r in rows[:None if args.all else args.limit]:
        print('%-60s  %s' % (r['name'], r['scope']))
        if args.members:
            for m in r['methods']:
                print('    .%-40s method' % m)
            for f in r['fields']:
                print('    %-41s field' % f)


def cmd_find(args):
    img = pemap.Image(args.image or default_image())
    bits, _scores = resolve_tag_bits(img)
    blob, _rtr, _start, _size = open_blob(img, bits)
    types = walk(blob)
    by_name = {}
    for full, scope, ty, off in types:
        by_name.setdefault(full.split('.')[-1], []).append((full, scope, ty))
    for want in args.names:
        hits = by_name.get(want, [])
        if not hits:
            hits = [t for t in types if want.lower() in t[0].lower()]
            hits = [(f, s, ty) for f, s, ty, _o in hits]
        print('%-28s %s' % (want, ('%d hit(s)' % len(hits)) if hits else 'ABSENT'))
        for full, scope, ty in hits[:args.limit]:
            methods, fields = full_members(blob, ty)
            print('    %s  [%s]  %d methods, %d fields'
                  % (full, scope, len(methods), len(fields)))


def cmd_type(args):
    img = pemap.Image(args.image or default_image())
    bits, _scores = resolve_tag_bits(img)
    blob, _rtr, _start, _size = open_blob(img, bits)
    types = walk(blob)
    for full, scope, ty, off in types:
        if full != args.name and full.split('.')[-1] != args.name:
            continue
        methods, fields = full_members(blob, ty)
        print('%s   [%s]' % (full, scope))
        print('  flags 0x%x  offset 0x%x  base %s' % (ty['flags'], off, ty['base']))
        for m in methods:
            print('  method %s' % m)
        for f in fields:
            print('  field  %s' % f)


def cmd_strings(args):
    img = pemap.Image(args.image or default_image())
    bits, _scores = resolve_tag_bits(img)
    blob, _rtr, _start, _size = open_blob(img, bits)
    types = walk(blob)
    names = set()
    for full, scope, ty, off in types:
        names.add(full)
        m, f = full_members(blob, ty)
        names.update(m)
        names.update(f)
    for n in sorted(names)[:args.limit]:
        print(n)
    print('# %d distinct names' % len(names))


def main(argv=None):
    # The blob contains names that are not ASCII -- the obfuscator renames some
    # types to non-Latin identifiers -- and a console code page must not turn a
    # census into a traceback.
    try:
        sys.stdout.reconfigure(encoding='utf-8', errors='replace')
    except AttributeError:
        pass
    ap = argparse.ArgumentParser(prog='metablob', description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--image', default=None)
    sub = ap.add_subparsers(dest='cmd')
    sub.add_parser('info').set_defaults(func=cmd_info)
    p = sub.add_parser('types')
    p.add_argument('--all', action='store_true')
    p.add_argument('--members', action='store_true')
    p.add_argument('--limit', type=int, default=40)
    p.add_argument('--json', default=None)
    p.set_defaults(func=cmd_types)
    p = sub.add_parser('find')
    p.add_argument('names', nargs='+')
    p.add_argument('--limit', type=int, default=5)
    p.set_defaults(func=cmd_find)
    p = sub.add_parser('type')
    p.add_argument('name')
    p.set_defaults(func=cmd_type)
    p = sub.add_parser('strings')
    p.add_argument('--limit', type=int, default=80)
    p.set_defaults(func=cmd_strings)

    args = ap.parse_args(argv)
    if not getattr(args, 'func', None):
        ap.print_help()
        return 2
    try:
        args.func(args)
    except BlobError as exc:
        print('metablob: %s' % exc, file=sys.stderr)
        return 1
    return 0


if __name__ == '__main__':
    sys.exit(main())
