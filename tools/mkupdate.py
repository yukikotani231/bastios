#!/usr/bin/env python3
"""Makes a system update for an installed BastiOS disk (docs/updating.md).

    mkupdate.py OUT.bup --kernel bastios.elf --version TEXT

An installed disk has two system slots, each a partition of SLOT_N sectors
that holds a FAT16 volume with the kernel in it (/bastios.elf). An update is
the image of such a volume, up to its last block that is not zero, behind a
header of 512 bytes, little-endian:

    "BSTUPD01", u64 image bytes (a multiple of 4096), the image's SHA-256
    (32 bytes), the version (64 bytes, ends in a zero byte), zeros, and at
    508 the CRC-32 of the header before it

`bstboot update` (user/bstboot.c) writes it to the slot that is not running.
tools/mkinstall.py puts the same image in slot a of a new disk. Needs
mkfs.fat and mcopy (dosfstools, mtools).
"""
import hashlib, os, shutil, struct, subprocess, sys, tempfile, zlib

SECTOR = 512
BLOCK = 4096
SLOT_N = 131072                 # sectors in a slot: 64 MiB
VERSION_LEN = 64


def need_tools():
    for tool in ("mkfs.fat", "mcopy"):
        if not shutil.which(tool):
            sys.exit(f"{os.path.basename(sys.argv[0])}: {tool} is missing (apt-get install dosfstools mtools)")


def version_bytes(text):
    b = text.encode("ascii", "replace")[:VERSION_LEN - 1]
    if not b:
        sys.exit("mkupdate: an empty version")
    return b + bytes(VERSION_LEN - len(b))


def slot_image(kernel):
    """The FAT volume of a system slot, without the zeros at its end."""
    with tempfile.TemporaryDirectory() as tmp:
        img = os.path.join(tmp, "slot.img")
        with open(img, "wb") as f:
            f.truncate(SLOT_N * SECTOR)
        subprocess.run(["mkfs.fat", "-F", "16", "-s", "4", "-S", "512", "-n", "BASTIOSYS", "-i", "BA571006", img],
                       check=True, stdout=subprocess.DEVNULL)
        subprocess.run(["mcopy", "-i", img, kernel, "::/bastios.elf"], check=True,
                       env=dict(os.environ, MTOOLS_SKIP_CHECK="1"))
        buf = open(img, "rb").read()
    n = len(buf.rstrip(b"\0"))
    return buf[:(n + BLOCK - 1) // BLOCK * BLOCK]


def update(image, version):
    h = struct.pack("<8sQ32s64s", b"BSTUPD01", len(image), hashlib.sha256(image).digest(), version_bytes(version))
    h += bytes(508 - len(h))
    return h + struct.pack("<I", zlib.crc32(h)) + image


def main():
    a = sys.argv[1:]
    if len(a) != 5 or a[1] != "--kernel" or a[3] != "--version":
        sys.exit(__doc__)
    need_tools()
    data = update(slot_image(a[2]), a[4])
    with open(a[0], "wb") as f:
        f.write(data)
    print(f"{a[0]}: {a[4]}, {len(data) >> 10} KiB")


if __name__ == "__main__":
    main()
