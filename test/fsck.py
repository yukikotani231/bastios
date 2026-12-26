#!/usr/bin/env python3
"""Checks a BastiOS disk image (src/diskfs.bastio's BSTDISK6 format, which is BSTDISK5 plus names of up to 255 bytes (past 200 the name goes on into the entry after, kind 5); BSTDISK5, which is BSTDISK4 plus files past 1 GiB (a super map of root maps); BSTDISK4, which is BSTDISK3 plus
extension blocks for a directory past 512 blocks; BSTDISK3 itself; or the
older BSTDISK2, which is the same with only the fixed directory blocks).

    fsck.py DISK.img

It reads the image the way a mount would and checks every rule the kernel
keeps, without changing anything:

  - the magic, and every entry's kind (0 free, 1 file, 2 directory,
    3 orphan, 4 hard link, 5 the rest of the name before it);
  - the directory's blocks past the fixed four: named in the superblock
    in order with no gap, each a block of the disk used by nothing else,
    and entry 64 (DTOP) never used;
  - names: 1 to 255 bytes, no "/" or NUL, nothing after the name, and no
    two names alike in one directory; one past 200 bytes is in an even
    entry whose next one is kind 5 holding the other bytes (from byte 1),
    on a BSTDISK6 disk;
  - parents: the top (64) or a directory, reached without a cycle;
  - directories: size 0, no root map;
  - files and orphans: a size up to 1 GiB, every block number in a map 0
    (a hole) or a block of the disk, no block in two places (two files,
    or twice in one), no data block wholly past the end, and the bytes of
    the last block past the end all zero;
  - hard links: naming a file entry under another name.

Three states are what a power cut leaves and the next mount clears, so they
are reported but are not errors: an orphan (a file removed while open),
a hard link whose file is gone or has taken its name
(disk_take_name), and a file that another was renamed over (disk_move),
which still has the name beside the one that replaced it. Prints "fsck: clean ..." and exits 0, or prints each
error and exits 1.
"""
import struct, sys

BLOCK = 4096
DIR_AT = BLOCK
DSLOTS = 262144
DENT = 256
DPB = BLOCK // DENT
DIR_FIXED = 4
DIR_BLOCKS = DSLOTS // DPB
DIR_SB = 512
EXT_PTRS = 511
EXT_MAX = 32
DATA_B0 = 5
PTRS = 512
MAX_BLOCKS = 1 << 28
DTOP = 64
DNAME_MAX = 255
DNAME_HEAD = 200
XNAME = 5
E_XNAME = 1
SEG_FLAG = 1 << 40                    # E_ROOT with this bit names a super map of root maps, one per 1 GiB
SEG_BLOCKS = PTRS * PTRS
FILE_MAX = PTRS * SEG_BLOCKS * BLOCK
MAGICS = (b"BSTDISK2", b"BSTDISK3", b"BSTDISK4", b"BSTDISK5", b"BSTDISK6")
E_NAME = 56
FILE, DIR, ORPHAN, LINK = 1, 2, 3, 4


MAP = struct.Struct(f"<{PTRS}Q")      # a map block: PTRS block numbers


def used(img, b):
    """The (index, block number) pairs of map block b that are not holes."""
    return [(n, x) for n, x in enumerate(MAP.unpack_from(img, b * BLOCK)) if x]


def u64(b, at):
    return struct.unpack_from("<Q", b, at)[0]


def replaced(ents, i, j):
    """Was entry j renamed over file i, of the same name, which the power
    cut left there?"""
    return ents[j]["over"] == i + 1 and all(ents[x]["kind"] in (FILE, LINK) for x in (i, j))


def entries(img):
    """The directory: (its blocks, its DSLOTS entries as dicts), read the
    way a mount reads them; and the errors in the superblock's list."""
    errors = []
    blocks = min(len(img) // BLOCK, MAX_BLOCKS)
    # Where each directory block is: the fixed ones, then the superblock's.
    dblocks = [1 + db for db in range(DIR_FIXED)]
    seen = []
    if img[0:8] in (b"BSTDISK3", b"BSTDISK4", b"BSTDISK5", b"BSTDISK6"):
        ptrs = [u64(img, 8 * db) for db in range(DIR_FIXED, DIR_SB)]
        if img[0:8] in (b"BSTDISK4", b"BSTDISK5", b"BSTDISK6"):
            # The extension chain: word 0 names the next block, the others
            # directory blocks DIR_SB + EXT_PTRS * e + (w - 1).
            eb, seen = u64(img, 8), []
            while eb and len(seen) < EXT_MAX:
                if not DATA_B0 <= eb < blocks or eb in seen:
                    errors.append(f"superblock: extension block {len(seen)} ({eb}) is off the disk or repeated")
                    break
                seen.append(eb)
                ptrs.extend(u64(img, eb * BLOCK + 8 * w) for w in range(1, EXT_PTRS + 1))
                eb = u64(img, eb * BLOCK)
        ended = False
        for n, b in enumerate(ptrs[:DIR_BLOCKS - DIR_FIXED]):
            db = DIR_FIXED + n
            if b == 0:
                ended = True
            elif ended:
                errors.append(f"directory block {db} ({b}) is named past a gap")
            elif not DATA_B0 <= b < blocks:
                errors.append(f"directory block {db} ({b}) is off the disk")
                ended = True
            else:
                dblocks.append(b)
    slots = DPB * len(dblocks)
    ents = []
    for i in range(min(slots, DSLOTS)):
        at = dblocks[i // DPB] * BLOCK + (i % DPB) * DENT
        ents.append(_entry(img[at:at + DENT]))
    # The slots past the directory's blocks are all free: one shared entry
    # (nothing changes an entry), so a small disk costs no more to check
    # than its directory.
    ents.extend([_EMPTY] * (DSLOTS - len(ents)))
    return dblocks, ents, errors, seen


def _entry(e):
    return {
        "kind": e[0], "nlen": e[1], "parent": u64(e, 8), "size": u64(e, 16),
        "root": u64(e, 24), "mode": u64(e, 32), "link": u64(e, 48),
        "over": int.from_bytes(e[4:7], "little"),
        "name": bytes(e[E_NAME:E_NAME + min(e[1], DNAME_HEAD)]),
        "tail": bytes(e[E_NAME + e[1]:]) if e[1] <= DNAME_HEAD else b"",
        "raw": bytes(e),
    }


_EMPTY = _entry(bytes(DENT))


def check(img):
    notes = []
    if img[0:8] not in MAGICS:
        return ["no BSTDISK6, BSTDISK5, BSTDISK4, BSTDISK3 or BSTDISK2 magic (a blank disk is formatted at mount)"], notes, {}
    blocks = min(len(img) // BLOCK, MAX_BLOCKS)
    dblocks, ents, errors, exts = entries(img)

    def where(i):
        return f"entry {i} ({ents[i]['name'].decode(errors='replace')!r})"

    named = (FILE, DIR, LINK)
    # A name past DNAME_HEAD bytes goes on into the next (odd) entry.
    conts = set()
    for i, e in enumerate(ents):
        if e["kind"] in named and e["nlen"] > DNAME_HEAD and e["nlen"] <= DNAME_MAX:
            nx = ents[i + 1] if i % 2 == 0 and i + 1 < DSLOTS else None
            if nx is None or nx["kind"] != XNAME:
                errors.append(f"{where(i)}: a name of {e['nlen']} bytes with no continuation entry")
                continue
            conts.add(i + 1)
            n = e["nlen"] - DNAME_HEAD
            raw = nx["raw"]
            ents[i] = dict(e, name=e["name"] + raw[E_XNAME:E_XNAME + n], tail=raw[E_XNAME + n:])
            if img[0:8] != b"BSTDISK6":
                errors.append(f"{where(i)}: a name past {DNAME_HEAD} bytes on a disk that does not say BSTDISK6")
    for i, e in enumerate(ents):
        if e["kind"] == XNAME and i not in conts:
            notes.append(f"entry {i}: a name continuation with no name before it (the mount takes it for free)")
    if ents[DTOP]["kind"]:
        errors.append(f"entry {DTOP}: in use, but its number means the top directory")
        ents[DTOP]["kind"] = 0
    for i, e in enumerate(ents):
        if e["kind"] > LINK and e["kind"] != XNAME:
            errors.append(f"entry {i}: unknown kind {e['kind']}")
    # Names and parents.
    for i, e in enumerate(ents):
        if e["kind"] not in named:
            continue
        if not 1 <= e["nlen"] <= DNAME_MAX:
            errors.append(f"{where(i)}: name length {e['nlen']}")
        elif b"/" in e["name"] or b"\0" in e["name"]:
            errors.append(f"{where(i)}: '/' or NUL in the name")
        if any(e["tail"]):
            errors.append(f"{where(i)}: bytes after the name")
        p, steps = e["parent"], 0
        while p != DTOP:
            if p >= DSLOTS or ents[p]["kind"] != DIR:
                errors.append(f"{where(i)}: parent {p} is not a directory")
                break
            steps += 1
            if steps > DSLOTS:
                errors.append(f"{where(i)}: its parents form a cycle")
                break
            p = ents[p]["parent"]
    seen = {}
    for i, e in enumerate(ents):
        if e["kind"] not in named:
            continue
        key = (e["parent"], e["name"])
        if key in seen:
            j = seen[key]
            pair = {ents[i]["kind"], ents[j]["kind"]}
            link, file = (i, j) if ents[i]["kind"] == LINK else (j, i)
            if pair == {LINK, FILE} and ents[link]["link"] == file:
                pass                    # reported with the links below
            elif replaced(ents, i, j) or replaced(ents, j, i):
                old = i if replaced(ents, i, j) else j
                notes.append(f"{where(old)}: replaced by a rename (the mount drops it)")
            else:
                errors.append(f"{where(i)} and entry {j} have the same name")
        else:
            seen[key] = i
    # Directories and links.
    stats = {"files": 0, "dirs": 0, "links": 0, "orphans": 0, "blocks": 0}
    for i, e in enumerate(ents):
        if e["kind"] == DIR:
            stats["dirs"] += 1
            if e["size"] or e["root"]:
                errors.append(f"{where(i)}: a directory with a size or a root map")
        elif e["kind"] == LINK:
            stats["links"] += 1
            t = e["link"]
            if t >= DSLOTS or ents[t]["kind"] != FILE:
                notes.append(f"{where(i)}: a hard link to no file (the mount drops it)")
            elif (ents[t]["parent"], ents[t]["name"]) == (e["parent"], e["name"]):
                notes.append(f"{where(i)}: a hard link its file took the name of (the mount drops it)")
    # Files: maps and blocks; the directory's own blocks first.
    owner = {}
    for db, b in enumerate(dblocks[DIR_FIXED:], DIR_FIXED):
        owner[b] = f"directory block {db}"
        stats["blocks"] += 1
    for e, b in enumerate(exts):
        owner[b] = f"extension block {e}"
        stats["blocks"] += 1

    def claim(b, i, what):
        if b in owner:
            errors.append(f"{where(i)}: block {b} ({what}) is also used by {owner[b]}")
        else:
            owner[b] = f"entry {i}"
            stats["blocks"] += 1

    def block_ok(b, i, what):
        if b == 0:
            return False
        if not DATA_B0 <= b < blocks:
            errors.append(f"{where(i)}: {what} block {b} is off the disk")
            return False
        return True

    for i, e in enumerate(ents):
        if e["kind"] not in (FILE, ORPHAN):
            continue
        stats["files" if e["kind"] == FILE else "orphans"] += 1
        if e["kind"] == ORPHAN:
            notes.append(f"{where(i)}: an orphan (the mount frees it)")
        size = e["size"]
        if size > FILE_MAX:
            errors.append(f"{where(i)}: size {size} is past the limit")
            continue
        w = e["root"]
        roots = []                      # (first block of the file it maps, root map)
        if w >= SEG_FLAG:
            if img[0:8] not in (b"BSTDISK5", b"BSTDISK6"):
                errors.append(f"{where(i)}: a super map on a disk that does not say BSTDISK5")
            sp = w - SEG_FLAG
            if not block_ok(sp, i, "super map"):
                continue
            claim(sp, i, "super map")
            roots = [(m * SEG_BLOCKS, r) for m, r in used(img, sp)]
        elif block_ok(w, i, "root map"):
            roots = [(0, w)]
        else:
            continue                    # no root map: all holes
        nblocks = (size + BLOCK - 1) // BLOCK
        for base, root in roots:
            if not block_ok(root, i, "root map"):
                continue
            claim(root, i, "root map")
            for m, l1 in used(img, root):
                if not block_ok(l1, i, "map"):
                    continue
                claim(l1, i, "map")
                for k, b in used(img, l1):
                    if not block_ok(b, i, "data"):
                        continue
                    claim(b, i, "data")
                    idx = base + m * PTRS + k
                    if idx >= nblocks:
                        errors.append(f"{where(i)}: data block {b} (block {idx} of the file) is wholly past the end ({size} bytes)")
                    elif idx == nblocks - 1 and size % BLOCK:
                        tail = img[b * BLOCK + size % BLOCK:(b + 1) * BLOCK]
                        if any(tail):
                            errors.append(f"{where(i)}: bytes past the end ({size}) in its last block are not zero")
    return errors, notes, stats


def main():
    if len(sys.argv) != 2:
        sys.exit("usage: fsck.py DISK.img")
    img = open(sys.argv[1], "rb").read()
    errors, notes, stats = check(img)
    for n in notes:
        print("fsck: note:", n)
    for e in errors:
        print("fsck: error:", e)
    if errors:
        print(f"fsck: {len(errors)} error(s)")
        sys.exit(1)
    print("fsck: clean, {files} files, {dirs} directories, {links} hard links, {orphans} orphans, {blocks} blocks in use".format(**stats))


if __name__ == "__main__":
    main()
