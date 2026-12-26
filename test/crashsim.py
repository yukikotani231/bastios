#!/usr/bin/env python3
"""Power cuts the way a disk with a write cache sees them.

    crashsim.py [--kernel K] [--runs N] [--boots N] [--every E] [--seed S] [--jobs J]

test/shell_test.sh cuts power by killing QEMU. That keeps every sector
write that completed, in order, so it only ever tests the states between
two writes. A real disk with a volatile write cache can lose any of the
writes that came after the last cache flush, in any combination, and can
tear a write of several sectors (NVMe promises one logical block is
atomic, not eight). Where src/diskfs.bastio puts its flushes is what keeps
the file system whole across those, and killing QEMU cannot test that.

So this records instead. It boots the kernel once with the disk on NVMe
(a drive whose FLUSH the kernel uses) behind QEMU's blklogwrites driver,
which logs every write and every flush in the order the drive saw them
(the dm-log-writes format), and runs user/crashme.bastio RUNS times from a
blank disk. Then, without QEMU, it rebuilds the disk as a power cut could
have left it at every point of the log:

  - everything up to some flush, plus every subset of the writes after
    it (applied in log order: those writes were in the cache together);
  - the same with one of those writes torn: only some of its sectors
    reach the disk (the first half, the second half, and a random mix).

test/fsck.py checks every one of those images. A sample of them (BOOTS,
with the reordered and torn ones first) is then booted in QEMU on virtio,
and crashme checks what it finds there: the records, the in-place
rewrites, the renames and links (see the top of user/crashme.bastio).
With --workload sync, `mpc sync` (user/mpc.c) says each time an fsync, an
fdatasync or a sync has returned, and waits; the length of the log then
says which cuts came later, and in each of those everything promised by
then must be on the disk whole: a new file, a file replaced by writing
another, fsync, rename and an fsync of the directory (before that fsync the
old one or the new one), a log's records, and a file made under one name,
linked to another and the first removed.
With --workload names, `mpc names` takes a few names again and again, by
creating, linking, renaming and removing; whatever a cut leaves, a name may
hold only a file that had that name at some point.

Images with no BSTDISK magic are not errors: the cut came before the
format finished, and the next mount formats the disk again.

Prints one line per finding and a summary; exits 1 if any image failed.
"""
import argparse, hashlib, multiprocessing, os, random, select, struct, subprocess, sys, tempfile, time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import fsck  # noqa: E402

SECTOR = 512
DISK_BYTES = 33 << 20
LOG_BYTES = 1 << 30                     # sparse: only what is logged takes space
FLUSH = 1
MAGIC = b"rhswfsj\0"                    # dm-log-writes' superblock magic


def qemu(kernel, drive):
    return subprocess.Popen(
        ["qemu-system-x86_64", "-kernel", kernel, "-m", "256M", "-display", "none", "-no-reboot",
         "-device", "isa-debug-exit,iobase=0xf4,iosize=0x04", "-serial", "stdio",
         "-monitor", "none", "-nic", "none"] + drive,
        stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)


class Guest:
    def __init__(self, kernel, drive, timeout):
        self.q = qemu(kernel, drive)
        self.out = b""
        self.deadline = time.time() + timeout

    def until(self, *marks, start=0):
        while not any(m in self.out[start:] for m in marks):
            left = self.deadline - time.time()
            if left <= 0:
                return False
            r, _, _ = select.select([self.q.stdout], [], [], left)
            if not r:
                return False
            chunk = self.q.stdout.read1(4096)
            if not chunk:
                return False
            self.out += chunk
        return True

    def send(self, line):
        mark = len(self.out)
        self.q.stdin.write(line.encode() + b"\r")
        self.q.stdin.flush()
        return mark

    def kill(self):
        self.q.kill()
        self.q.wait()


def mpc_disk(path):
    """A disk holding user/mpc (test/compat/mkdisk.py): /disk/mpc."""
    subprocess.run([sys.executable, os.path.join(os.path.dirname(os.path.abspath(__file__)), "compat", "mkdisk.py"),
                    path, "mpc=" + os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "build/user/mpc.elf")],
                   check=True)


def record(kernel, runs, dirname, timeout, workload="crashme", secs=6, hog=False, seed=1):
    """Runs crashme RUNS times on a blank disk (or, for mpc, SECS seconds of
    its workers on a disk holding it); returns (base, log path)."""
    disk = os.path.join(dirname, "rec.img")
    log = os.path.join(dirname, "log.img")
    marks = []                          # sync: (log entries by then, what, step)
    if workload != "crashme":
        mpc_disk(disk)
        with open(disk, "rb") as f:
            base = f.read()
    else:
        base = bytes(DISK_BYTES)
        with open(disk, "wb") as f:
            f.truncate(DISK_BYTES)
    with open(log, "wb") as f:
        f.truncate(LOG_BYTES)
    g = Guest(kernel, [
        "-machine", "q35", "-device", "pcie-root-port,id=rp1,chassis=1",
        "-blockdev", f"driver=file,filename={disk},node-name=d",
        "-blockdev", f"driver=file,filename={log},node-name=l",
        "-blockdev", "driver=blklogwrites,file=d,log=l,log-sector-size=512,node-name=w",
        "-device", "nvme,serial=bastios,drive=w,bus=rp1"], timeout)
    ok = g.until(b"bastios> ")
    if workload != "crashme" and ok:
        mark = g.send("ash")
        ok = g.until(b"\n# ", start=mark)
    if workload == "sync":
        size, count = SECTOR, 0
        mark = g.send(f"/disk/mpc sync /disk/pc {secs}") if ok else 0
        while ok:
            ok = g.until(b"mpc: at ", b"mpc: sync ", start=mark)
            at = g.out.find(b"mpc: at ", mark)
            if not ok or at < 0:
                ok = ok and g.until(b"mpc: sync done", start=mark)
                break
            ok = g.until(b"\n", start=at)
            _, _, what, step = g.out[at:].split(b"\n")[0].split()
            size, count = entries_from(log, size, count)
            marks.append((count, what.decode(), int(step)))
            mark = at + 8
            g.send("")
    elif workload == "names":
        if ok:
            mark = g.send(f"/disk/mpc names /disk/pc {secs * 100} {seed}")
            ok = g.until(b"mpc: names ", start=mark) and b"mpc: names done" in g.out[mark:]
            marks = [(0, *l.split()[2:4]) for l in g.out[mark:].decode(errors="replace").split("\n") if l.startswith("mpc: bind ")]
    elif workload == "mpc":
        if ok:
            mark = g.send(("MPC_HOG=1 " if hog else "") + "/disk/mpc run /disk/pc 4")
            ok = g.until(b"mpc: running", start=mark)
            time.sleep(secs)
    else:
        for n in range(runs):
            if not ok:
                break
            mark = g.send("crashme")
            ok = g.until(b"crashme: done", b"crashme: bad", start=mark) and b"crashme: done" in g.out[mark:]
            ok = ok and g.until(b"bastios> ", start=mark)
    g.kill()
    if not ok:
        sys.stdout.write(g.out[-2000:].decode(errors="replace"))
        sys.exit("crashsim: the recording run did not finish")
    return base, log, marks


def entries_from(log, at, count):
    """The offset past the log's last entry and how many there are, given
    those of an earlier entry's end."""
    with open(log, "rb") as f:
        while True:
            f.seek(at)
            sector, nr, flags, _ = struct.unpack_from("<QQQQ", f.read(SECTOR))
            if not (sector or nr or flags):
                return at, count
            at += (1 + nr) * SECTOR
            count += 1


def parse(log, marks=()):
    """The log as epochs: the writes (sector, data) between two flushes.
    Also, for each mark, the epoch it fell in: a cut then may keep all of
    the epochs before it and any subset of that one's writes."""
    epochs, count, marks, where = [[]], 0, list(marks), []
    with open(log, "rb") as f:
        sb = f.read(SECTOR)
        if sb[:8] != MAGIC:
            sys.exit("crashsim: the write log has no dm-log-writes superblock")
        sectsize = struct.unpack_from("<I", sb, 24)[0]
        assert sectsize == SECTOR, sectsize
        while True:
            head = f.read(SECTOR)
            sector, nr, flags, _ = struct.unpack_from("<QQQQ", head)
            while len(where) < len(marks) and marks[len(where)][0] <= count:
                where.append(sum(1 for e in epochs[:-1] if e))
            count += 1
            if not (sector or nr or flags):
                break                   # past the last entry (the superblock's count lags)
            if nr:
                epochs[-1].append((sector, f.read(nr * SECTOR)))
            if flags & FLUSH:
                epochs.append([])
    return [e for e in epochs if e], [(e, what, step) for e, (_, what, step) in zip(where, marks)]


def cuts(epoch, rng):
    """The states a cut during this epoch can leave: lists of (sector,
    data) to apply on top of the epochs before it. The first is the empty
    one (nothing of this epoch reached the disk)."""
    m = len(epoch)
    subsets = range(1 << m) if m <= 6 else [(1 << k) - 1 for k in range(m + 1)] + [rng.getrandbits(m) for _ in range(64)]
    for bits in subsets:
        kind = "prefix" if bits & (bits + 1) == 0 else "reordered"
        yield kind, [epoch[i] for i in range(m) if bits >> i & 1]
    for i, (sector, data) in enumerate(epoch):
        n = len(data) // SECTOR
        if n < 2:
            continue
        mixed = [s for s in range(n) if rng.random() < 0.5]
        if 0 < len(mixed) < n:
            mixed = [mixed]
        else:
            mixed = []
        for keep in [list(range(n // 2)), list(range(n // 2, n))] + mixed:
            torn = [(sector + s, data[s * SECTOR:(s + 1) * SECTOR]) for s in keep]
            yield "torn", epoch[:i] + torn


def apply(img, writes, undo=None):
    for sector, data in writes:
        at = sector * SECTOR
        if undo is not None:
            undo.append((sector, bytes(img[at:at + len(data)])))
        img[at:at + len(data)] = data


# user/crashme.bastio's checks, on the image itself: what its files would
# read as after a mount. The boots below run the real ones on a sample.
REC, SNAP, MAX_RECS = 16, 2000, 65536
OW, OW_A, OW_AT, OW_N = 6000, 4096, 1000, 4000
TR_SMALL, TR_BIG, PAY, GMAX, GRUN, MADE = 3000, 9000, 100, 600, 16, 64


def files(img):
    """{path: bytes} of every file the mount would show, by name from the
    disk's top ("log", "g/000", ...). A hard link reads as its file; the
    links the mount drops (fsck's two notes) and orphans are not there."""
    _, ents, _, _ = fsck.entries(img)
    B = fsck.BLOCK

    def data(e):
        out = bytearray(e["size"])
        w = e["root"]
        roots = [(0, w)] if 0 < w < fsck.SEG_FLAG else []
        if w >= fsck.SEG_FLAG:
            roots = [(m * fsck.SEG_BLOCKS, r) for m, r in fsck.used(img, w - fsck.SEG_FLAG)]
        for base, root in roots:
            for m, l1 in fsck.used(img, root):
                for k, b in fsck.used(img, l1):
                    at = (base + m * fsck.PTRS + k) * B
                    if at < len(out):
                        out[at:at + B] = img[b * B:(b + 1) * B][:len(out) - at]
        return bytes(out)

    def path(i):
        parts, p = [], i
        while p != fsck.DTOP:
            parts.append(ents[p]["name"].decode(errors="replace"))
            p = ents[p]["parent"]
        return "/".join(reversed(parts))

    out = {}
    gone = set()                        # files another was renamed over
    for j, e in enumerate(ents):
        t = e["over"] - 1
        if 0 <= t < fsck.DSLOTS and t != j and fsck.replaced(ents, t, j) \
                and (ents[t]["parent"], ents[t]["name"]) == (e["parent"], e["name"]):
            gone.add(t)
    for i, e in enumerate(ents):
        if e["kind"] == fsck.FILE:
            if i not in gone:
                out[path(i)] = data(e)
        elif e["kind"] == fsck.DIR:
            out.setdefault(path(i) + "/", b"")
    for i, e in enumerate(ents):
        t = e["link"]
        if e["kind"] == fsck.LINK and i not in gone and t < fsck.DSLOTS and ents[t]["kind"] == fsck.FILE \
                and (ents[t]["parent"], ents[t]["name"]) != (e["parent"], e["name"]):
            out[path(i)] = data(ents[t])
    return out


def rec(i):
    return b"r" + b"%014d" % i + b"\n"


def crashme_check(img):
    """The first thing crashme would find wrong ("log", "ra/rb", ...), or None."""
    f = files(img)
    log = f.get("log", b"")
    n = len(log) // REC
    if len(log) % REC or n > MAX_RECS or log != b"".join(rec(i) for i in range(n)):
        return "log"
    snap = f.get("snap", b"")
    if snap and (len(snap) != SNAP or snap[0] not in b"0123456789" or snap != snap[:1] * SNAP):
        return "snap"
    if f.get("t"):
        return "t"
    ow = f.get("ow", b"")
    if ow:
        if len(ow) == OW_A:
            good = ow == b"x" * OW_A
        else:
            mid = ow[OW_AT:OW_AT + OW_N]
            good = len(ow) == OW and ow[:OW_AT] + ow[OW_AT + OW_N:] == b"x" * (OW - OW_N) \
                and mid[0] in b"x0123456789" and mid == mid[:1] * OW_N
        if not good:
            return "ow"
    tr = f.get("tr", b"")
    if tr and (len(tr) not in (TR_SMALL, TR_BIG) or tr[:TR_SMALL] != b"a" * TR_SMALL or any(tr[TR_SMALL:])):
        return "tr"

    def pay(name, c):                   # None absent, 0 empty, PAY whole, -1 wrong
        if name not in f:
            return None
        d = f[name]
        return len(d) if d in (b"", c * PAY) else -1
    a, b = pay("ra", b"R"), pay("rb", b"R")
    if -1 in (a, b) or (a is not None and b is not None) or (n > 5 + MADE and a is None and b is None):
        return "ra/rb"
    a, b = pay("la", b"L"), pay("lb", b"L")
    if -1 in (a, b) or (n > 11 + MADE and a is None and b is None):
        return "la/lb"
    first = None                        # the first missing or empty file
    for k in range(GMAX):
        d = f.get("g/%03d" % k)
        if not d:
            first = k if first is None else first
        elif d != b"%03d" % k or (first is not None and k - first >= GRUN):
            return "g"
    return None


def mpc_pat(k, ident, i):
    return 1 + (k * 131 + ident * 17 + i * 7 + (i >> 12) * 29) % 250


_mpc_cache = {}


def mpc_bytes(k, ident, n):
    """The first N bytes of the pattern of identity (K, IDENT)."""
    have = _mpc_cache.get((k, ident), b"")
    if len(have) < n:
        have = bytes(mpc_pat(k, ident, i) for i in range(max(n, 200000)))
        _mpc_cache[(k, ident)] = have
    return have[:n]


def mpc_check(img, top="pc"):
    """The first thing `mpc check` would find wrong in the tree under
    TOP (user/mpc.c), or None: every name of a known form, every file's
    bytes the pattern of its identity, no identity under two names."""
    import re
    f = files(img)
    seen = set()

    def ok(path, k, ident):
        if (k, ident) in seen or not 0 <= k < 16:
            return False
        seen.add((k, ident))
        d = f[path]
        # The pattern repeats with period 4096 * 250 / gcd; compare by blocks.
        return d == mpc_bytes(k, ident, len(d))

    for path in sorted(f):
        if not path.startswith(top + "/") or path.endswith("/"):
            continue
        rel = path[len(top) + 1:]
        m = re.fullmatch(r"hog/h(\d+)", rel)
        if m:
            if f[path] != mpc_bytes(15, 160, len(f[path])):
                return rel
            continue
        m = re.fullmatch(r"w(\d+)/(final|tmp)", rel)
        if m:
            d = f[path]
            k = int(m[1])
            if (m[2] == "final" and len(d) != 20000) or d != mpc_bytes(k, 150, len(d)) or len(d) > 20000:
                return rel
            if (k, m[2]) in seen:
                return rel
            seen.add((k, m[2]))
            continue
        m = re.fullmatch(r"w(\d+)/f(\d)", rel) or re.fullmatch(r"shared/k(\d+)f(\d)", rel)
        if m:
            if not ok(path, int(m[1]), int(m[2])):
                return rel
            continue
        m = re.fullmatch(r"w(\d+)/d(\d)/x", rel) or re.fullmatch(r"shared/dk(\d+)m(\d)/x", rel)
        if m:
            if not ok(path, int(m[1]), 100 + int(m[2])):
                return rel
            continue
        if re.fullmatch(r"(w\d+|shared)(/(d\d|dk\d+m\d))?/", rel + "/") or rel.count("/") == 0 or rel == "hog/":
            continue
        return rel
    return None


def sync_check(img, promised):
    """What of `mpc sync`'s promises (user/mpc.c) the image does not keep,
    or None. PROMISED: the (epoch, what, step) marks up to the cut."""
    f = files(img)

    def body(k, n):
        return mpc_bytes(k, n, 9000 if n % 4 == 3 else 100 + n)
    want, gone, cfg, log = {}, {}, [None], 0
    for _, what, n in promised:
        if what == "file":
            want[f"d{n}/f{n}" if n % 4 == 0 else f"f{n}"] = body(0, n)
        elif what == "replace":
            cfg = cfg[-1:] + [body(1, n)]
        elif what == "replaced":
            cfg = [body(1, n)]
        elif what == "log":
            log = (n + 1) * 700
        elif what == "link":
            want[f"o{n}"] = body(0, n)
        elif what == "gone":
            for name in (f"o{n}", f"d{n}/f{n}" if n % 4 == 0 else f"f{n}"):
                gone[name] = want.pop(name)
    for name, data in gone.items():
        if f.get("pc/" + name, data) != data:
            return f"{name}, removed"
    for name, data in want.items():
        if f.get("pc/" + name) != data:
            return name
    if None not in cfg and f.get("pc/cfg") not in cfg:
        return "cfg"
    d = f.get("pc/log", b"")
    if len(d) < log or d != mpc_bytes(0, 0, len(d)):
        return "log"
    return None


def names_check(img, marks):
    """A name of `mpc names` that holds a file which never had it, or None.
    MARKS: (_, name, id) for every name each file had."""
    had = {}
    for _, name, ident in marks:
        had.setdefault("pc/" + name, set()).add(b"%07d " % int(ident))
    for name, data in files(img).items():
        if not name.startswith("pc/") or name.endswith("/") or not data:
            continue
        if data[:8] not in had.get(name, ()) or data != (data[:8] * (len(data) // 8 + 1))[:len(data)]:
            return f"{name} ({data[:8]!r})"
    return None


def check_range(args):
    """fsck on every cut state of epochs [lo, hi). Returns (states, the
    failures as (epoch, kind, writes, errors), the boot candidates)."""
    base, epochs, lo, hi, seed, every, workload, marks = args
    rng = random.Random(seed * 100003 + lo)
    img = bytearray(base)
    for e in epochs[:lo]:
        apply(img, e)
    states, fails, seen, picks = 0, [], set(), []
    for k in range(lo, hi):
        if (k + seed) % every:
            apply(img, epochs[k])
            continue
        for idx, (kind, writes) in enumerate(cuts(epochs[k], rng)):
            undo = []
            apply(img, writes, undo)
            # The same image can come from two subsets (a sector written
            # twice, or a write that changed nothing): check it once.
            key = hashlib.blake2b(b"".join(struct.pack("<Q", s) + d for s, d in undo) + b"|" +
                                  b"".join(struct.pack("<Q", s) + d for s, d in writes), digest_size=16).digest()
            if key not in seen:
                seen.add(key)
                states += 1
                if bytes(img[0:8]) in (b"BSTDISK2", b"BSTDISK3", b"BSTDISK4", b"BSTDISK5", b"BSTDISK6"):
                    errors, notes, _ = fsck.check(img)
                    if not errors:
                        if workload == "sync":
                            bad = sync_check(img, [m for m in marks if m[0] <= k])
                        elif workload == "names":
                            bad = names_check(img, marks)
                        else:
                            bad = mpc_check(img) if workload == "mpc" else crashme_check(img)
                        errors = [f"{workload} would find {bad} wrong"] if bad else []
                    if errors:
                        fails.append((k, kind, writes, errors))
                    elif any("replaced by a rename" in n for n in notes):
                        picks.append((k, idx, "mid-rename", len(writes)))
                    elif kind != "prefix":
                        picks.append((k, idx, kind, len(writes)))
            for sector, data in reversed(undo):
                img[sector * SECTOR:sector * SECTOR + len(data)] = data
        apply(img, epochs[k])
    return states, fails, picks


def rebuild(base, epochs, k, writes):
    img = bytearray(base)
    for e in epochs[:k]:
        apply(img, e)
    apply(img, writes)
    return img


def fnv(d):
    h = 2166136261
    for b in d:
        h = (h ^ b) * 16777619 & 0xFFFFFFFF
    return h


def boot_check(kernel, path, timeout, workload="crashme"):
    g = Guest(kernel, ["-drive", f"file={path},format=raw,if=none,id=vd", "-device", "virtio-blk-pci,drive=vd"], timeout)
    ok = g.until(b"bastios> ")
    line = "(no prompt)"
    if ok and workload in ("sync", "names"):
        # The kernel sees the files that files() reads out of the image.
        mark = g.send("ash")
        ok = g.until(b"\n# ", start=mark)
        mark = g.send("/disk/mpc sum /disk/pc")
        ok = ok and g.until(b"mpc: summed", start=mark)
        g.kill()
        got = sorted(l.split()[2:] for l in g.out[mark:].decode(errors="replace").split("\n") if l.startswith("mpc: sum "))
        with open(path, "rb") as f:
            want = sorted([n[3:], str(len(d)), str(fnv(d))] for n, d in files(f.read()).items() if n.startswith("pc/") and not n.endswith("/"))
        diff = [x for x in got + want if x not in got or x not in want]
        return ok and not diff, f"{len(got)} files, as in the image" if not diff else f"not as in the image: {diff[:4]}"
    if ok and workload == "mpc":
        mark = g.send("ash")
        ok = g.until(b"\n# ", start=mark)
        if ok:
            mark = g.send("/disk/mpc check /disk/pc")
            ok = g.until(b"mpc: clean", b"mpc: damaged", start=mark)
            lines = [l for l in g.out[mark:].split(b"\n") if b"mpc:" in l]
            line = lines[0].strip().decode(errors="replace") if lines else "(nothing)"
            ok = ok and b"mpc: clean" in g.out[mark:]
        g.kill()
        return ok, line
    if ok:
        mark = g.send("crashme")
        ok = g.until(b" records\r\n", b"crashme: bad", start=mark)
        lines = [l for l in g.out[mark:].split(b"\n") if b"crashme:" in l]
        line = lines[0].strip().decode(errors="replace") if lines else "(nothing)"
        ok = ok and b"crashme: clean" in g.out[mark:]
    g.kill()
    return ok, line


def main():
    here = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    ap = argparse.ArgumentParser()
    ap.add_argument("--kernel", default=os.path.join(here, "build", "bastios.elf"))
    ap.add_argument("--runs", type=int, default=2, help="crashme runs to record")
    ap.add_argument("--boots", type=int, default=40, help="states to boot and check with crashme")
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--every", type=int, default=1, help="cut only every EVERY-th epoch (make test: a quick pass)")
    ap.add_argument("--jobs", type=int, default=min(4, os.cpu_count() or 1))
    ap.add_argument("--timeout", type=int, default=300)
    ap.add_argument("--workload", default="crashme", choices=["crashme", "mpc", "sync", "names"],
                    help="mpc: concurrent workers (user/mpc.c) instead of crashme; sync: what fsync and sync promised is there; names: no name holds another's file")
    ap.add_argument("--hog", action="store_true", help="mpc: one more process fills the disk and frees it again")
    ap.add_argument("--secs", type=int, default=6, help="how long mpc runs while recorded; sync: its steps; names: hundreds of changes")
    a = ap.parse_args()
    rng = random.Random(a.seed)
    fails = 0
    with tempfile.TemporaryDirectory() as tmp:
        t0 = time.time()
        base, log, marks = record(a.kernel, a.runs, tmp, a.timeout, a.workload, a.secs, a.hog, a.seed)
        epochs, marks = parse(log, marks)
        writes = sum(len(e) for e in epochs)
        print(f"crashsim: recorded {a.runs if a.workload == 'crashme' else 'mpc ' + a.workload if a.workload != 'mpc' else str(a.secs) + ' s of mpc'} {'crashme run(s)' if a.workload == 'crashme' else ''}: {writes} writes in {len(epochs)} flush epochs "
              f"(largest {max(len(e) for e in epochs)} writes), {time.time() - t0:.0f} s")
        t0 = time.time()
        step = max(1, (len(epochs) + 4 * a.jobs - 1) // (4 * a.jobs))
        ranges = [(base, epochs, lo, min(lo + step, len(epochs)), a.seed, a.every, a.workload, marks) for lo in range(0, len(epochs), step)]
        with multiprocessing.Pool(a.jobs) as pool:
            results = pool.map(check_range, ranges)
        states = sum(r[0] for r in results)
        bad = [f for r in results for f in r[1]]
        picks = [p for r in results for p in r[2]]
        for k, kind, w, errors in bad[:20]:
            print(f"FAIL cut in epoch {k}, {kind} ({len(w)} writes: sectors {[s for s, _ in w]}):")
            for e in errors[:5]:
                print("       ", e)
        print(("ok  " if not bad else "FAIL"),
              f"fsck and the crashme checks on {states} cut states: {len(bad)} failed ({time.time() - t0:.0f} s)")
        fails += len(bad)
        if a.workload == "sync":
            print(f"crashsim: {len(marks)} promises, the last before epoch {marks[-1][0] if marks else 0}")
        # Boot a sample: the reordered and torn states, spread over the log.
        t0 = time.time()
        rng.shuffle(picks)
        mid = [p for p in picks if p[2] == "mid-rename"][:a.boots // 3]
        picks = sorted(mid + [p for p in picks if p not in mid][:a.boots - len(mid)])
        booted = 0
        for k, idx, kind, n in picks:
            # The same state again: replay the generator from where its
            # range started, so the random choices come out the same.
            lo = next(r[2] for r in ranges if r[2] <= k < r[3])
            erng = random.Random(a.seed * 100003 + lo)
            for j in range(lo, k):
                if (j + a.seed) % a.every:
                    continue
                for _ in cuts(epochs[j], erng):
                    pass
            want = next(w for i, (_, w) in enumerate(cuts(epochs[k], erng)) if i == idx)
            path = os.path.join(tmp, "cut.img")
            with open(path, "wb") as f:
                f.write(rebuild(base, epochs, k, want))
            ok, line = boot_check(a.kernel, path, a.timeout, a.workload)
            booted += 1
            print(("ok  " if ok else "FAIL"), f"boot after a {kind} cut in epoch {k} ({n} writes):", line)
            fails += not ok
        # And a few of the failures, to show the kernel sees them too
        # (crashme's own checks; an fsck error may not show in a file).
        for k, kind, w, errors in bad[:3]:
            path = os.path.join(tmp, "cut.img")
            with open(path, "wb") as f:
                f.write(rebuild(base, epochs, k, w))
            _, line = boot_check(a.kernel, path, a.timeout, a.workload)
            booted += 1
            print(f"     boot after the failing {kind} cut in epoch {k}:", line)
        print(f"crashsim: booted {booted} cut states ({time.time() - t0:.0f} s)")
    print(f"---- {fails} failed ----")
    sys.exit(1 if fails else 0)


if __name__ == "__main__":
    main()
