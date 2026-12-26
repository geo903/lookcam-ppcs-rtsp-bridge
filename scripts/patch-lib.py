#!/usr/bin/env python3
"""
Patch an Android (bionic) armeabi-v7a libPPCS_API.so so a glibc dynamic loader
will accept and load it on an arm64 host (with 32-bit compat).

Two edits, header-only (the code is NOT modified):
  1. ARM float-ABI flag in the ELF e_flags: soft-float (0x200) -> hard-float (0x400),
     so a Debian armhf (hard-float) loader does not reject it. Safe here because no
     float values cross the lib<->libc boundary in the PPCS API.
  2. Neutralise bionic symbol-versioning: set every .gnu.version entry to 1 and turn
     the DT_VERSYM / DT_VERNEED{,NUM} / DT_VERDEF{,NUM} dynamic tags into DT_DEBUG,
     so glibc does not look for bionic's "LIBC" version node.

Usage:  python3 patch-lib.py  libPPCS_API.orig.so  libPPCS_API.so
(input = the file from  lib/armeabi-v7a/  of your LookCam APK)
"""
import sys, struct

def main(src, dst):
    d = bytearray(open(src, "rb").read())
    assert d[:4] == b"\x7fELF" and d[4] == 1, "not a 32-bit ELF"

    # 1) float ABI flag
    old = struct.unpack_from("<I", d, 0x24)[0]
    new = (old & ~0x200) | 0x400
    struct.pack_into("<I", d, 0x24, new)

    # section headers
    e_shoff   = struct.unpack_from("<I", d, 0x20)[0]
    e_shent   = struct.unpack_from("<H", d, 0x2e)[0]
    e_shnum   = struct.unpack_from("<H", d, 0x30)[0]
    dynoff = dynsz = versym = None
    for i in range(e_shnum):
        o = e_shoff + i * e_shent
        _n, st, _f, _a, off, size = struct.unpack_from("<IIIIII", d, o)
        if st == 6:            # SHT_DYNAMIC
            dynoff, dynsz = off, size
        if st == 0x6fffffff:   # SHT_GNU_versym
            versym = (off, size)

    # 2a) .gnu.version entries -> 1 (unversioned)
    if versym:
        off, size = versym
        for k in range(size // 2):
            if struct.unpack_from("<H", d, off + k * 2)[0] > 1:
                struct.pack_into("<H", d, off + k * 2, 1)

    # 2b) dynamic version tags -> DT_DEBUG (ignored)
    VER = {0x6ffffff0, 0x6ffffffc, 0x6ffffffd, 0x6ffffffe, 0x6fffffff}
    p = dynoff
    while p < dynoff + dynsz:
        tag, _val = struct.unpack_from("<iI", d, p)
        if tag == 0:
            break
        if (tag & 0xffffffff) in VER:
            struct.pack_into("<iI", d, p, 0x15, 0)   # DT_DEBUG
        p += 8

    open(dst, "wb").write(d)
    print("patched: e_flags 0x%08x -> 0x%08x, versions neutralised -> %s" % (old, new, dst))

if __name__ == "__main__":
    if len(sys.argv) != 3:
        print(__doc__); sys.exit(1)
    main(sys.argv[1], sys.argv[2])
