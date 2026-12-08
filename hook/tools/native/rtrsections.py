#!/usr/bin/env python3
"""rtrsections -- what the image's ReadyToRun header actually contains.

`metablob.py` reads one section of the ReadyToRun header, id 313
(`EmbeddedMetadata`).  This prints all of them: id, flags, start RVA and size, with
the id translated to the `ReflectionMapBlob` name it is defined as, so a question
like "is there a method map in this image?" is answered by the artifact rather than
by memory.

    python rtrsections.py [--image PATH] [--json OUT]

Ids are `300 + ReflectionMapBlob`, from
src/coreclr/tools/Common/Internal/Runtime/MetadataBlob.cs (v10.0.0).

Exit codes: 0 listed, 2 the image is missing, 3 no ReadyToRun header.
"""
import argparse
import json
import os
import struct
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)

import pemap            # noqa: E402
import metablob         # noqa: E402
from xscan import default_image  # noqa: E402

BLOB_NAMES = {
    # NativeAOT ReadyToRunSectionType, 200-299 (ModuleHeaders.cs).
    200: 'StringTable (unused)', 201: 'GCStaticRegion', 202: 'ThreadStaticRegion',
    204: 'TypeManagerIndirection', 205: 'EagerCctor', 206: 'FrozenObjectRegion',
    207: 'DehydratedData', 208: 'ThreadStaticOffsetRegion',
    212: 'ImportAddressTables', 213: 'ModuleInitializerList',
    # 300 + ReflectionMapBlob (MetadataBlob.cs).
    1: 'TypeMap', 2: 'ArrayMap', 3: 'PointerTypeMap', 4: 'FunctionPointerTypeMap',
    6: 'InvokeMap', 7: 'VirtualInvokeMap', 8: 'CommonFixupsTable',
    9: 'FieldAccessMap', 10: 'CCtorContextMap', 11: 'ByRefTypeMap',
    13: 'EmbeddedMetadata', 15: 'UnboxingAndInstantiatingStubMap',
    16: 'StructMarshallingStubMap', 17: 'DelegateMarshallingStubMap',
    18: 'GenericVirtualMethodTable', 19: 'InterfaceGenericVirtualMethodTable',
    21: 'TypeTemplateMap', 22: 'GenericMethodsTemplateMap',
    24: 'BlobIdResourceIndex', 25: 'BlobIdResourceData',
    26: 'BlobIdStackTraceEmbeddedMetadata', 27: 'BlobIdStackTraceMethodRvaToTokenMapping',
    30: 'NativeLayoutInfo', 31: 'NativeReferences', 32: 'GenericsHashtable',
    33: 'NativeStatics', 34: 'StaticsInfoHashtable', 35: 'GenericMethodsHashtable',
    36: 'ExactMethodInstantiationsHashtable',
    40: 'ExternalTypeMap', 41: 'ProxyTypeMap',
}


def blob_name(sid):
    if sid < 300:
        return BLOB_NAMES.get(sid, '?')
    return BLOB_NAMES.get(sid - 300, '?')


def sections(image):
    img = pemap.Image(image)
    rtrs = metablob.find_rtr(img)
    if not rtrs:
        raise SystemExit(3)
    out = []
    for rtr in rtrs:
        rows = []
        for k in range(rtr['entries']):
            off = rtr['file_off'] + 16 + k * rtr['entry_size']
            if off + rtr['entry_size'] > len(img.data):
                break
            sid, flags, start, end_or_size = struct.unpack_from('<IIQQ', img.data, off)
            start_rva = img.rva_of_va(start)
            if start_rva is None:
                start_rva = start
            size = None
            if flags & 1 and end_or_size:
                end_rva = img.rva_of_va(end_or_size)
                if end_rva is not None and end_rva > start_rva:
                    size = end_rva - start_rva
            rows.append({'id': sid, 'blob_id': sid - 300 if sid >= 300 else None,
                         'name': blob_name(sid),
                         'flags': flags, 'start_rva': start_rva, 'size': size})
        out.append({'major': rtr['major'], 'minor': rtr['minor'],
                    'entries': rtr['entries'], 'entry_size': rtr['entry_size'],
                    'section': rtr['section'], 'file_off': rtr['file_off'],
                    'sections': rows})
    return out


def main(argv=None):
    ap = argparse.ArgumentParser(prog='rtrsections',
                                 description='list every ReadyToRun section in an image')
    ap.add_argument('--image', default=None)
    ap.add_argument('--json', default=None)
    ap.add_argument('--min-size', type=int, default=0,
                    help='hide sections smaller than this many bytes')
    args = ap.parse_args(argv)

    try:
        sys.stdout.reconfigure(encoding='utf-8', errors='replace')
    except AttributeError:
        pass

    image = args.image or default_image()
    if not os.path.isfile(image):
        raise SystemExit(2)

    data = sections(image)
    print('image  %s' % image)
    for hdr in data:
        print('RTR    v%d.%d  %s  %d entries of %d bytes'
              % (hdr['major'], hdr['minor'], hdr['section'], hdr['entries'],
                 hdr['entry_size']))
        print('%-6s %-9s %-46s %10s  %s'
              % ('id', 'blob', 'ReflectionMapBlob', 'size', 'start rva'))
        for row in hdr['sections']:
            if row['size'] is not None and row['size'] < args.min_size:
                continue
            print('%-6d %-9s %-46s %10s  0x%08x'
                  % (row['id'],
                     '' if row['blob_id'] is None else str(row['blob_id']),
                     row['name'],
                     row['size'] if row['size'] is not None else 'until-section-end',
                     row['start_rva']))
    if args.json:
        with open(args.json, 'w', encoding='utf-8') as fh:
            json.dump(data, fh, indent=1)
        print('\nwrote %s' % args.json)
    return 0


if __name__ == '__main__':
    sys.exit(main())
