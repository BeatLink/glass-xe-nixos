#!/usr/bin/env python3
"""Write an Android boot image, header v0, as the Glass XE bootloader expects.

Defaults match the stock XE24 boot.img: kernel at 0x80008000, ramdisk at
0x81000000, ATAGs at 0x80000100, 2048-byte pages.
"""
import argparse
import hashlib
import struct
import sys


def pad(data: bytes, page: int) -> bytes:
    return data + b"\0" * ((-len(data)) % page)


def main() -> int:
    p = argparse.ArgumentParser()
    p.add_argument("--kernel", required=True)
    p.add_argument("--ramdisk", help="omit for an empty ramdisk")
    p.add_argument("--cmdline", default="")
    p.add_argument("--base", type=lambda s: int(s, 0), default=0x80000000)
    p.add_argument("--kernel-offset", type=lambda s: int(s, 0), default=0x00008000)
    p.add_argument("--ramdisk-offset", type=lambda s: int(s, 0), default=0x01000000)
    p.add_argument("--tags-offset", type=lambda s: int(s, 0), default=0x00000100)
    p.add_argument("--pagesize", type=int, default=2048)
    p.add_argument("--max-size", type=int, default=8 * 1024 * 1024)
    p.add_argument("-o", "--output", required=True)
    a = p.parse_args()

    kernel = open(a.kernel, "rb").read()
    ramdisk = open(a.ramdisk, "rb").read() if a.ramdisk else b""
    cmdline = a.cmdline.encode()
    if len(cmdline) > 511:
        sys.exit(f"cmdline is {len(cmdline)} bytes, the v0 header holds 511")

    sha = hashlib.sha1()
    for blob in (kernel, ramdisk, b""):
        sha.update(blob)
        sha.update(struct.pack("<I", len(blob)))

    header = struct.pack(
        "<8s10I16s512s32s",
        b"ANDROID!",
        len(kernel), a.base + a.kernel_offset,
        len(ramdisk), a.base + a.ramdisk_offset,
        0, a.base + 0x00f00000,  # no second stage
        a.base + a.tags_offset,
        a.pagesize,
        0, 0,  # header version 0, os version
        b"glass-mainline",
        cmdline,
        sha.digest(),
    )

    image = pad(header, a.pagesize) + pad(kernel, a.pagesize) + pad(ramdisk, a.pagesize)
    if len(image) > a.max_size:
        sys.exit(f"boot image is {len(image)} bytes, over the {a.max_size}-byte limit")
    with open(a.output, "wb") as f:
        f.write(image)
    print(f"{a.output}: {len(image)} bytes (kernel {len(kernel)}, ramdisk {len(ramdisk)})")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
