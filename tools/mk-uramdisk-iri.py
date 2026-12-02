#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 CEMAXECUTER LLC
"""Make uramdisk_iri.image.gz from the base firmware's uramdisk.image.gz (Python 3 only, no other tools).

    mk-uramdisk-iri.py BASE_uramdisk.image.gz OUT_uramdisk_iri.image.gz [S97iri]

The base RAM disk is copied unchanged; one small cpio archive holding /etc/init.d/S97iri (the
Thaumas start script) is appended after it. The kernel unpacks concatenated archives in order, so the
result is the base root file system plus that one file. The output is a U-Boot legacy ramdisk
image, as the base one is.
"""
import gzip
import os
import struct
import sys
import time
import zlib

HDR = ">IIIIIIIBBBB32s"          # U-Boot legacy image header, 64 bytes
MAGIC = 0x27051956
IH_OS_LINUX, IH_ARCH_ARM, IH_TYPE_RAMDISK, IH_COMP_GZIP = 5, 2, 3, 1


def read_uimage(path):
    raw = open(path, "rb").read()
    f = list(struct.unpack(HDR, raw[:64]))
    if f[0] != MAGIC:
        sys.exit(f"{path}: not a U-Boot image")
    hcrc = f[1]
    f[1] = 0
    if zlib.crc32(struct.pack(HDR, *f)) != hcrc:
        sys.exit(f"{path}: header checksum wrong")
    size, dcrc, os_, arch, typ, comp = f[3], f[6], f[7], f[8], f[9], f[10]
    data = raw[64:64 + size]
    if len(data) != size or zlib.crc32(data) != dcrc:
        sys.exit(f"{path}: data checksum wrong")
    if (typ, comp) != (IH_TYPE_RAMDISK, IH_COMP_GZIP):
        sys.exit(f"{path}: not a gzip ramdisk (type {typ}, compression {comp})")
    return gzip.decompress(data), os_, arch


def cpio_newc(entries):
    """entries: (name, mode, data); owner 0:0. Returns a newc archive with its trailer."""
    out = bytearray()
    ino = 1
    for name, mode, data in entries + [("TRAILER!!!", 0, b"")]:
        nb = name.encode() + b"\0"
        hdr = "070701" + "".join(f"{v:08X}" for v in (
            ino, mode, 0, 0, 1, int(time.time()) if data else 0, len(data), 0, 0, 0, 0, len(nb), 0))
        out += hdr.encode() + nb
        out += b"\0" * (-len(out) % 4)
        out += data
        out += b"\0" * (-len(out) % 4)
        ino += 1
    return bytes(out)


def main():
    if len(sys.argv) not in (3, 4):
        sys.exit(__doc__)
    src, dst = sys.argv[1], sys.argv[2]
    s97 = sys.argv[3] if len(sys.argv) == 4 else os.path.join(
        os.path.dirname(os.path.abspath(__file__)), "..", "common", "sd", "rootfs-overlay", "etc", "init.d", "S97iri")
    stock, os_, arch = read_uimage(src)
    if not stock.startswith(b"070701"):
        sys.exit(f"{src}: payload is not a newc cpio archive")
    extra = cpio_newc([("etc/init.d/S97iri", 0o100755, open(s97, "rb").read())])
    payload = gzip.compress(stock + extra, compresslevel=9, mtime=0)
    name = b"thaumas iri".ljust(32, b"\0")
    f = [MAGIC, 0, int(time.time()), len(payload), 0, 0, zlib.crc32(payload), os_, arch,
         IH_TYPE_RAMDISK, IH_COMP_GZIP, name]
    f[1] = zlib.crc32(struct.pack(HDR, *f))
    with open(dst, "wb") as out:
        out.write(struct.pack(HDR, *f) + payload)
    # check: read it back, the base archive must be intact and S97iri present
    back, _, _ = read_uimage(dst)
    assert back[:len(stock)] == stock and back[len(stock):] == extra
    print(f"{dst}: base ramdisk {len(stock)} bytes unchanged + S97iri; image {64 + len(payload)} bytes")


if __name__ == "__main__":
    main()
