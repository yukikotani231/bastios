"""An installed BastiOS disk made on the host, for the update tests: the layout
of tools/mkinstall.py filled from an installer payload, as user/binstall.c
fills it, and access to its boot state (user/bootstate.h)."""
import os, struct, sys, zlib

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "tools"))
import mkinstall, mkupdate

NONE = 0xFFFFFFFF
STATE = mkinstall.STATE_LBA * 512


def make(path, pay, both=False, fs=None, os_n=2048):
    """The disk at `path` from the payload file `pay`; `both` puts its system in
    slot b too, `fs` is the image of a BastiOS file system to put on it."""
    if fs:
        os_n = max(os_n, os.path.getsize(fs) // 512)
    mkinstall.scratch_disk(path, os_n)
    with open(pay, "rb") as f, open(path, "r+b") as d:
        h = f.read(512)
        d.write(h[52:52 + 440])
        for _ in range(struct.unpack_from("<I", h, 48)[0]):
            lba, blocks = struct.unpack("<QQ", f.read(16))
            data = f.read(blocks * 4096)
            d.seek(lba * 512)
            d.write(data)
            if both and mkinstall.A_LBA <= lba < mkinstall.B_LBA:
                d.seek((lba - mkinstall.A_LBA + mkinstall.B_LBA) * 512)
                d.write(data)
        if fs:
            d.seek(mkinstall.OS_LBA * 512)
            with open(fs, "rb") as i:
                d.write(i.read())


def state(seq, good, trial, tries, versions=(b"one", b"two")):
    s = struct.pack("<8sQIIII64s64s", b"BSTBOOT1", seq, good, trial, tries, 0, *versions)
    s += bytes(508 - len(s))
    return s + struct.pack("<I", zlib.crc32(s))


def set_state(disk, one, two):
    with open(disk, "r+b") as d:
        for i, s in enumerate((one, two)):
            d.seek(STATE + 4096 * i)
            d.write(s)


def states(disk):
    """The copies that check out, as (seq, good, trial, tries, version a, version b), newest first."""
    out = []
    with open(disk, "rb") as d:
        for i in range(2):
            d.seek(STATE + 4096 * i)
            s = d.read(512)
            if s[:8] == b"BSTBOOT1" and zlib.crc32(s[:508]) == struct.unpack_from("<I", s, 508)[0]:
                a, b = (s[at:at + 64].rstrip(b"\0").decode() for at in (32, 96))
                out.append(struct.unpack_from("<QIII", s, 8) + (a, b))
    return sorted(out, reverse=True)
