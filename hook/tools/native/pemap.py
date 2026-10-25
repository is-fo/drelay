#!/usr/bin/env python3
"""pemap -- a PE map for a stripped native image, dependency-free.

Why this exists
---------------
The 5.8.3 client is a NativeAOT image: no CLR header, no symbols on disk, 131 765
`RUNTIME_FUNCTION` entries in `.pdata`.  Everything the native-hook plan needs to
know about it starts here, with the bytes: which sections exist, where the import
and export tables are, and -- the important one -- the function inventory that
`.pdata` gives us for free, because the AOT compiler emits an unwind record for
every function it produces, including the ones whose names were trimmed away.

This module is deliberately `struct`-only, the same discipline as
`hook/tools/pe_probe.py`: it has to run on the stock interpreter with no wheel
install, because a tool that cannot run is not evidence.  The disassembler
(`nmap.py disasm`, `nmap.py xrefs`) is the one place that needs `iced-x86`, and
it says so when the import fails.

Nothing here writes to the image.  Every function takes the file bytes and
returns plain Python values.

Layout of the returned data, so callers do not guess::

    Image.base          int   preferred image base (0x140000000 for x64 exes)
    Image.size          int   SizeOfImage
    Image.sections      [Section]  in file order; .va/.vsize/.raw/.rawsize
    Image.dirs          [(rva, size)] * 16   data directories
    Image.funcs         [(begin, end, unwind)] sorted by begin, RVAs
    Image.exports       {name: rva}
    Image.imports       {dll: {name: iat_rva}}
"""
import bisect
import struct


def _u16(b, o):
    return struct.unpack_from('<H', b, o)[0]


def _u32(b, o):
    return struct.unpack_from('<I', b, o)[0]


def _u64(b, o):
    return struct.unpack_from('<Q', b, o)[0]


class Section(object):
    __slots__ = ('name', 'va', 'vsize', 'raw', 'rawsize', 'chars')

    def __init__(self, name, va, vsize, raw, rawsize, chars):
        self.name = name
        self.va = va
        self.vsize = vsize
        self.raw = raw
        self.rawsize = rawsize
        self.chars = chars

    @property
    def span(self):
        return max(self.vsize, self.rawsize)

    def __repr__(self):
        return ('Section(%r, va=0x%x, vsize=0x%x, raw=0x%x, rawsize=0x%x)'
                % (self.name, self.va, self.vsize, self.raw, self.rawsize))


class Image(object):
    """A parsed PE image.  Construct once per file; it keeps no open handle."""

    def __init__(self, path):
        self.path = path
        with open(path, 'rb') as fh:
            self.data = b = fh.read()

        e_lfanew = _u32(b, 0x3C)
        if b[e_lfanew:e_lfanew + 4] != b'PE\0\0':
            raise ValueError('%s is not a PE image' % path)
        coff = e_lfanew + 4
        self.machine = _u16(b, coff)
        nsec = _u16(b, coff + 2)
        opt_size = _u16(b, coff + 16)
        opt = coff + 20
        magic = _u16(b, opt)
        if magic not in (0x10B, 0x20B):
            raise ValueError('unknown optional-header magic 0x%x' % magic)
        self.pe32plus = magic == 0x20B

        self.base = _u64(b, opt + 24) if self.pe32plus else _u32(b, opt + 28)
        self.entry = _u32(b, opt + 16)
        self.image_size = _u32(b, opt + 56)
        # The 5.8.3 image carries a load config; keep only what the plan cites.
        dd_off = opt + (112 if self.pe32plus else 96)
        ndirs = _u32(b, opt + (108 if self.pe32plus else 92))
        self.dirs = []
        for i in range(16):
            if i < ndirs:
                self.dirs.append((_u32(b, dd_off + i * 8), _u32(b, dd_off + i * 8 + 4)))
            else:
                self.dirs.append((0, 0))

        self.sections = []
        sec = opt + opt_size
        for i in range(nsec):
            o = sec + i * 40
            name = b[o:o + 8].split(b'\0', 1)[0].decode('ascii', 'replace')
            vsize = _u32(b, o + 8)
            va = _u32(b, o + 12)
            rawsize = _u32(b, o + 16)
            raw = _u32(b, o + 20)
            chars = _u32(b, o + 36)
            self.sections.append(Section(name, va, vsize, raw, rawsize, chars))

        self._starts = None
        self._funcs = None
        self._exports = None
        self._imports = None

    # ------------------------------------------------------------------ mapping
    def rva_to_off(self, rva):
        """File offset for an RVA, or None when the RVA has no file backing."""
        for s in self.sections:
            if s.va <= rva < s.va + s.span:
                delta = rva - s.va
                if delta >= s.rawsize:
                    return None          # in .bss-style tail: mapped, not stored
                return s.raw + delta
        return None

    def off_to_rva(self, off):
        for s in self.sections:
            if s.raw <= off < s.raw + s.rawsize:
                return s.va + (off - s.raw)
        return None

    def read(self, rva, size):
        """Bytes at an RVA, or b'' when any of it is not file-backed."""
        off = self.rva_to_off(rva)
        if off is None or off + size > len(self.data):
            # A run that ends in the unmapped tail: give back what is stored.
            if off is None:
                return b''
            return self.data[off:off + size]
        return self.data[off:off + size]

    def cstr(self, rva, limit=4096):
        off = self.rva_to_off(rva)
        if off is None:
            return ''
        end = self.data.find(b'\0', off, off + limit)
        if end < 0:
            end = off + limit
        return self.data[off:end].decode('ascii', 'replace')

    def section(self, name):
        for s in self.sections:
            if s.name == name:
                return s
        return None

    def in_image(self, rva):
        return 0 <= rva < self.image_size

    # ---------------------------------------------------------------- functions
    def functions(self):
        """`[(begin, end, unwind)]` from `.pdata`, sorted by begin.

        Windows x64 uses the exception directory as an array of
        `RUNTIME_FUNCTION {ULONG Begin; ULONG End; ULONG UnwindInfo}`.  AOT images
        emit one entry per compiled method, so this *is* the function inventory.
        Entries are de-duplicated and sorted; a chained entry (begin == end == the
        previous entry's begin, used for split unwind info) is dropped, which is
        why the count can differ slightly from the raw table.
        """
        if self._funcs is not None:
            return self._funcs
        rva, size = self.dirs[3]
        out = []
        if rva and size:
            off = self.rva_to_off(rva)
            raw = self.data[off:off + size]
            for i in range(0, len(raw) - 11, 12):
                begin, end, unwind = struct.unpack_from('<III', raw, i)
                if begin == 0 or end <= begin:
                    continue
                out.append((begin, end, unwind))
        out.sort()
        # Chained unwind entries repeat the *previous* begin; first one wins.
        dedup = []
        for f in out:
            if dedup and f[0] == dedup[-1][0]:
                continue
            dedup.append(f)
        self._funcs = dedup
        self._starts = [f[0] for f in dedup]
        return self._funcs

    def function_at(self, rva):
        """(begin, end) of the function containing `rva`, or None.

        Falls back to the nearest preceding entry when `rva` sits in a gap that
        `.pdata` does not describe (thunks, hand-written asm, data in .text).
        The `strict` flag is what callers that must not be fooled should use.
        """
        funcs = self.functions()
        if not funcs:
            return None
        i = bisect.bisect_right(self._starts, rva) - 1
        if i < 0:
            return None
        begin, end, _ = funcs[i]
        if rva < end:
            return (begin, end)
        return None

    def function_at_lenient(self, rva):
        funcs = self.functions()
        if not funcs:
            return None
        i = bisect.bisect_right(self._starts, rva) - 1
        if i < 0:
            return None
        begin, end, _ = funcs[i]
        if rva < end:
            return (begin, end)
        # In the gap after `begin`: cap at the next function's start.
        nxt = funcs[i + 1][0] if i + 1 < len(funcs) else end
        return (begin, max(nxt, begin + 1))

    # ------------------------------------------------------------------ exports
    def exports(self):
        if self._exports is not None:
            return self._exports
        out = {}
        rva, size = self.dirs[0]
        if not rva:
            self._exports = out
            return out
        o = self.rva_to_off(rva)
        nfun = _u32(self.data, o + 20)
        nname = _u32(self.data, o + 24)
        afun = _u32(self.data, o + 28)
        anam = _u32(self.data, o + 32)
        aord = _u32(self.data, o + 36)
        for i in range(nname):
            nrva = _u32(self.data, self.rva_to_off(anam) + i * 4)
            name = self.cstr(nrva)
            ordv = _u16(self.data, self.rva_to_off(aord) + i * 2)
            if ordv < nfun:
                frva = _u32(self.data, self.rva_to_off(afun) + ordv * 4)
                out[name] = frva
        self._exports = out
        return out

    # ------------------------------------------------------------------ imports
    def imports(self):
        """`{dll: {import_name: iat_rva}}`.  By ordinal names come back as '#N'."""
        if self._imports is not None:
            return self._imports
        out = {}
        rva, size = self.dirs[1]
        if not rva:
            self._imports = out
            return out
        o = self.rva_to_off(rva)
        while True:
            desc = self.data[o:o + 20]
            if len(desc) < 20:
                break
            oft, _ts, _fc, name_rva, ft = struct.unpack('<IIIII', desc)
            if name_rva == 0:
                break
            dll = self.cstr(name_rva)
            thunks = []
            r = self.rva_to_off(oft or ft)
            i = 0
            while True:
                v = _u64(self.data, r + i * 8)
                if v == 0:
                    break
                if v & (1 << 63):
                    thunks.append('#%d' % (v & 0xFFFF))
                else:
                    thunks.append(self.cstr((v & 0x7FFFFFFF) + 2))
                i += 1
            table = {}
            for i, nm in enumerate(thunks):
                table[nm] = ft + i * 8
            out[dll] = table
            o += 20
        self._imports = out
        return out

    # ------------------------------------------------------------------ helpers
    def va(self, rva):
        return self.base + rva

    def rva_of_va(self, va):
        r = va - self.base
        return r if 0 <= r < self.image_size else None

    def load_config(self):
        """The handful of load-config fields the plan cites (§1 CFG row)."""
        rva, size = self.dirs[10]
        if not rva or size < 0x90:
            return {}
        o = self.rva_to_off(rva)
        b = self.data
        keys = {
            'size': 0x00, 'security_cookie': 0x58, 'seh_table': 0x40,
            'guard_cf_check_function': 0x70, 'guard_cf_dispatch': 0x78,
            'guard_cf_function_table': 0x80, 'guard_cf_function_count': 0x88,
            'guard_flags': 0x90,
        }
        out = {'_present': True, '_rva': rva}
        for k, off in keys.items():
            out[k] = _u32(b, o + off) if off + 4 <= size else 0
        return out


def as_dict(img):
    """A JSON-safe summary -- what `nmap.py info --json` prints."""
    return {
        'path': img.path,
        'size': len(img.data),
        'base': img.base,
        'image_size': img.image_size,
        'machine': img.machine,
        'pe32plus': img.pe32plus,
        'entry_rva': img.entry,
        'sections': [{'name': s.name, 'va': s.va, 'vsize': s.vsize,
                      'raw': s.raw, 'rawsize': s.rawsize} for s in img.sections],
        'dirs': [{'index': i, 'rva': r, 'size': sz}
                 for i, (r, sz) in enumerate(img.dirs)],
        'functions': len(img.functions()),
        'exports': sorted(img.exports()),
        'imports': {dll: len(t) for dll, t in sorted(img.imports().items())},
        'load_config': img.load_config(),
    }
