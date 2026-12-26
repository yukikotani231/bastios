#!/usr/bin/env python3
"""Makes the ext4 images user/mext4.c checks, with mke2fs -d.

    ext4img.py OUTDIR [PROGRAM]

Writes e4.img (ext4, 4 KiB blocks, extents, journal), e2.img (ext2, 1 KiB
blocks, block maps with indirect blocks), e4k.img (ext4, 1 KiB blocks, no
journal), recover.img (e4.img not unmounted: its journal is to be replayed)
and four that must be refused: bad-zero.img (no file system), bad-short.img
(e4.img cut off after 1 MiB), bad-journal.img (recover.img with a damaged
journal) and bad-inline.img (inline data, which is not read). parts.img is a disk with an MBR and two partitions, e4.img and, at a
sector that is not a multiple of 8, e2.img. w4.img and w2.img (ext4 and
ext2) hold only the directory `empty` and PROGRAM, to be written to, and wparts.img has
two such partitions: ext4 with 1 KiB blocks, and ext3 at an odd sector.
PROGRAM is put in the top
directory of each file system, to be run from there. Exits 77 if mke2fs is
not installed.
"""
import os, shutil, struct, subprocess, sys

FIRSTS = (2048, 18441)                  # the partitions' first sectors

def crc32c(data):
    """The superblock's checksum: CRC-32C, not inverted at the end."""
    c = 0xffffffff
    for b in data:
        c ^= b
        for _ in range(8):
            c = c >> 1 ^ (0x82f63b78 if c & 1 else 0)
    return c

def main():
    out = sys.argv[1]
    if not shutil.which("mke2fs"):
        print("ext4img: mke2fs is not installed", file=sys.stderr)
        return 77
    os.makedirs(out, exist_ok=True)
    tree = os.path.join(out, "tree")
    shutil.rmtree(tree, ignore_errors=True)
    for d in ("dir/sub", "empty"):
        os.makedirs(os.path.join(tree, d))
    def w(name, data):
        with open(os.path.join(tree, name), "wb") as f:
            f.write(data)
    w("small", b"hello ext4\n")
    os.chmod(os.path.join(tree, "small"), 0o640)
    w("big", bytes((i * 7 + i // 251) % 256 for i in range(700000)))
    with open(os.path.join(tree, "sparse"), "wb") as f:
        f.truncate(3 << 20)
        f.seek(2 << 20)
        f.write(b"tail-data\n")
    w("dir/sub/deep", b"deep file\n")
    w("zero", b"")
    os.symlink("small", os.path.join(tree, "short"))
    os.symlink("dir/sub/" + "x" * 70 + "/../deep", os.path.join(tree, "long"))
    os.link(os.path.join(tree, "small"), os.path.join(tree, "dir/hard"))
    os.mkfifo(os.path.join(tree, "pipe"))
    w("dir/" + "n" * 200, b"long name\n")
    for i in range(300):
        w(f"dir/f{i:03}", f"{i}\n".encode())
    if len(sys.argv) > 2:
        shutil.copy(sys.argv[2], tree)
    def mk(name, *opts):
        path = os.path.join(out, name)
        if os.path.exists(path):
            os.unlink(path)
        subprocess.run(["mke2fs", "-q", *opts, "-d", tree, path, "8M"], check=True)
    mk("e4.img", "-t", "ext4", "-b", "4096")
    mk("e2.img", "-t", "ext2", "-O", "^resize_inode", "-b", "1024")
    mk("e4k.img", "-t", "ext4", "-b", "1024", "-O", "^has_journal")
    with open(os.path.join(out, "e4.img"), "rb") as f:
        good = f.read()
    def bad(name, data):
        with open(os.path.join(out, name), "wb") as f:
            f.write(data)
    bad("bad-zero.img", bytes(1 << 20))
    bad("bad-short.img", good[:1 << 20])
    for name, bit in (("recover.img", 0x4), ("bad-inline.img", 0x8000)):
        img = bytearray(good)
        flags = int.from_bytes(img[1024 + 0x60:1024 + 0x64], "little") | bit
        img[1024 + 0x60:1024 + 0x64] = flags.to_bytes(4, "little")
        img[2044:2048] = crc32c(img[1024:2044]).to_bytes(4, "little")
        bad(name, bytes(img))
        if bit == 0x4:
            at = img.find(b"\xc0\x3b\x39\x98\0\0\0\x04")     # the journal's superblock
            img[at + 4] ^= 1
            bad("bad-journal.img", bytes(img))
    shutil.rmtree(tree)
    os.makedirs(os.path.join(tree, "empty"))
    if len(sys.argv) > 2:
        shutil.copy(sys.argv[2], tree)
    mk("w4.img", "-t", "ext4", "-b", "4096")
    mk("w2.img", "-t", "ext2", "-b", "1024")
    mk("wp1.img", "-t", "ext4", "-b", "1024")
    mk("wp2.img", "-t", "ext3", "-b", "4096")
    for name, parts in (("parts.img", ("e4.img", "e2.img")), ("wparts.img", ("wp1.img", "wp2.img"))):
        disk = bytearray((20 << 20))
        for i, (part, first) in enumerate(zip(parts, FIRSTS)):
            with open(os.path.join(out, part), "rb") as f:
                data = f.read()
            disk[first * 512:first * 512 + len(data)] = data
            disk[446 + 16 * i:462 + 16 * i] = struct.pack("<B3sB3sII", 0, b"\0\2\0", 0x83, b"\0\0\0", first, len(data) // 512)
        disk[510:512] = b"\x55\xaa"
        bad(name, bytes(disk))
    shutil.rmtree(tree)
    return 0

sys.exit(main())
