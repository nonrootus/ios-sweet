#!/usr/bin/env python3
"""Pack AIR modules into a .metallib (MTLB container), the reverse of tools/metallib.py.

usage: mkmetallib.py OUT.metallib NAME[=vertex|fragment|kernel] MODULE.bc [NAME MODULE.bc ...]

A function is a kernel (TYPE 2) unless NAME says otherwise with =vertex (TYPE 0) or =fragment (TYPE 1). Each MODULE.bc is one AIR module as llvm-as writes it (raw bitcode,
wrapped here in the 20-byte 0x0B17C0DE wrapper that Apple's shipped metallibs use), or a file already
wrapped. The layout matches the iOS 16.5 system metallibs (VideoDecoders/AV1SW.metallib,
CoreImage/PortraitFilters.cifilter/default.metallib): header 0x58 bytes ("MTLB", file version major 1 and
minor 2 as u16 @4 and @6, bytes 8..15 = 0x82000007 and 0x00050010 as in every real header, total size
@0x10, function list @0x18, list size - 4 @0x20, public metadata offset/size @0x28, private @0x38, modules
offset/size @0x48), the list (count, then one ENDT-terminated entry per function with NAME, TYPE, HASH, VERS,
OFFT, MDSZ), a UUID tag and ENDT, an empty public and an empty private section (u32 8 + ENDT each), then the
modules back to back. Every offset and size lands inside the file; the modules end at the file end.
Major must be 1: Metal reads it as a signed 16-bit value; 32769 (0x8001) fails its header check with
"This library format is not supported on this platform".
"""
import hashlib
import struct
import sys


def tag(entry, name, value):
    entry += name.encode('ascii') + struct.pack('<H', len(value)) + value
    return entry


def wrap(module):
    """Wrap raw bitcode in the 0x0B17C0DE wrapper: magic, version 0, offset 0x14, size, cputype -1."""
    if module[:4] == b'\xde\xc0\x17\x0b':
        return module
    return struct.pack('<IIIII', 0x0B17C0DE, 0, 0x14, len(module), 0xFFFFFFFF) + module


FUNCTION_TYPES = {'vertex': 0, 'fragment': 1, 'kernel': 2}  # TYPE tag values, as tools/metallib.py reads them


def kernel_entry(name, offset, size, module, ftype=2):
    e = bytearray(4)
    e = tag(e, 'NAME', name.encode('ascii') + b'\0')
    e = tag(e, 'TYPE', bytes([ftype]))                  # 2 kernel, 0 vertex, 1 fragment
    e = tag(e, 'HASH', hashlib.sha256(module).digest())  # sha256 of the wrapped module, as in every real entry
    e = tag(e, 'VERS', struct.pack('<HHHH', 2, 5, 3, 0))  # AIR 2.5.3.0, as the iOS 16.5 kernels carry
    e = tag(e, 'OFFT', struct.pack('<QQQ', 0, 0, offset))  # module offset is the third word (byte 16)
    e = tag(e, 'MDSZ', struct.pack('<Q', size))
    e += b'ENDT'
    struct.pack_into('<I', e, 0, len(e))
    return bytes(e)


def main(argv):
    if len(argv) < 4 or (len(argv) - 2) % 2:
        sys.stderr.write(__doc__)
        return 2
    out, pairs = argv[1], argv[2:]
    names, modules, types = [], [], []
    for i in range(0, len(pairs), 2):
        # NAME or NAME=vertex|fragment|kernel (default kernel)
        name, _, kind = pairs[i].partition('=')
        kind = kind or 'kernel'
        if kind not in FUNCTION_TYPES:
            sys.stderr.write(f'mkmetallib.py: {pairs[i]}: type must be vertex, fragment or kernel\n')
            return 2
        names.append(name)
        types.append(FUNCTION_TYPES[kind])
        with open(pairs[i + 1], 'rb') as f:
            modules.append(wrap(f.read()))

    modbuf = b''.join(modules)
    offsets, at = [], 0
    for m in modules:
        offsets.append(at)
        at += len(m)

    entries = b''.join(kernel_entry(n, o, len(m), m, t) for n, o, m, t in zip(names, offsets, modules, types))
    listbuf = struct.pack('<I', len(names)) + entries
    # Trailer after the list: a UUID tag (16 bytes, derived from the content) and ENDT. Real files have it.
    uuid = hashlib.sha256(modbuf).digest()[:16]
    trailer = tag(b'', 'UUID', uuid) + b'ENDT'

    header = bytearray(0x58)
    header[0:4] = b'MTLB'
    struct.pack_into('<HH', header, 4, 1, 2)
    struct.pack_into('<II', header, 8, 0x82000007, 0x00050010)
    list_at = len(header)
    # Public and private metadata sections sit between the list and the modules. Each is empty here:
    # a u32 length of 8 followed by ENDT. The old packer left these header fields at zero.
    empty_section = struct.pack('<I', 8) + b'ENDT'
    pub_at = list_at + len(listbuf) + len(trailer)
    priv_at = pub_at + len(empty_section)
    modules_at = priv_at + len(empty_section)
    total = modules_at + len(modbuf)
    struct.pack_into('<Q', header, 0x10, total)
    struct.pack_into('<Q', header, 0x18, list_at)
    struct.pack_into('<Q', header, 0x20, len(listbuf) - 4)
    struct.pack_into('<QQ', header, 0x28, pub_at, len(empty_section))
    struct.pack_into('<QQ', header, 0x38, priv_at, len(empty_section))
    struct.pack_into('<QQ', header, 0x48, modules_at, len(modbuf))

    with open(out, 'wb') as f:
        f.write(bytes(header) + listbuf + trailer + empty_section + empty_section + modbuf)
    print(f'{out}: {total} bytes, {len(names)} function(s):{", ".join(names)}')
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv))
