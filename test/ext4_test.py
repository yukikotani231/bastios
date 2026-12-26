#!/usr/bin/env python3
"""Checks writing to ext4 (src/ext4w.bastio, src/ext4j.bastio) on this
machine: test/ext4host.bastio does random operations on images that mke2fs
made, and the result has to be what a model of a file system says, a file
system that e2fsck finds no fault with, and the same to debugfs.

Then the power is cut: from the log of writes and flushes this makes disks
as a cut would leave them (what was flushed, any part of what was not, and
one write torn between sectors). Each has to come back, through the replay
of ext4host and, on another copy, that of e2fsck, as the file system was
after one of the operations: not before the last sync, with no file half
there and no block that was never the file's.

usage: ext4_test.py --host PROGRAM [--rounds N] [--steps N] [--cuts N] [--seed N] [--only NAME] [--keep DIR]
"""
import argparse, os, random, shutil, struct, subprocess, sys, tempfile, zlib

OK, NOSPC, IO, MANY, FULLDIR, NAME, KIND, BIG = 0, 16, 17, 18, 19, 20, 21, 22
REG, DIR, LNK, CHR, FIFO = 0o100000, 0o040000, 0o120000, 0o020000, 0o010000

KINDS = {
    # name: (mke2fs options, size in KiB, has a journal)
    "ext4": (["-t", "ext4", "-O", "^orphan_file,^metadata_csum_seed", "-b", "4096"], 12288, True),
    "ext4-1k": (["-t", "ext4", "-O", "^orphan_file,metadata_csum_seed", "-b", "1024", "-g", "2048", "-N", "512"], 12288, True),
    "ext4-old": (["-t", "ext4", "-O", "^metadata_csum,uninit_bg,^64bit,^orphan_file,^metadata_csum_seed", "-b", "1024", "-g", "4096"], 12288, True),
    "ext4-2k": (["-t", "ext4", "-O", "^metadata_csum,^uninit_bg,^64bit,^orphan_file,^metadata_csum_seed,^flex_bg", "-b", "2048"], 12288, True),
    "ext3": (["-t", "ext3", "-b", "1024"], 12288, True),
    "ext2": (["-t", "ext2", "-b", "1024"], 8192, False),
    "ext2-4k": (["-t", "ext2", "-b", "4096"], 8192, False),
}


def run(cmd, ok=(0,), **kw):
    r = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, **kw)
    if r.returncode not in ok:
        raise SystemExit("%s: exit %d\n%s" % (" ".join(cmd), r.returncode, r.stdout.decode("latin1")[-3000:]))
    return r.stdout


def pattern(seed, off, n):
    return bytes((seed * 31 + p * 7 + p // 256) & 255 for p in range(off, off + n))


PAT = {}


def pat(seed, off, n):
    """pattern(), from a cached 64 KiB period."""
    s = seed & 255
    if s not in PAT:
        PAT[s] = pattern(s, 0, 65536) * 2
    o = off % 65536
    out = b""
    while n:
        k = min(n, 65536)
        out += PAT[s][o:o + k]
        o = (o + k) % 65536
        n -= k
    return out


class Node:
    def __init__(self, mode, uid=0, gid=0):
        self.mode, self.uid, self.gid = mode, uid, gid
        self.links = 0
        self.size = 0
        self.data = {}          # 4096-byte blocks by number
        self.ents = {}
        self.target = b""
        self.dev = 0
        self.open = 0
        self.history = None     # versions of the content, for the cuts

    def type(self):
        return self.mode & 0o170000

    def write(self, off, b):
        i = 0
        while i < len(b):
            blk, o = divmod(off + i, 4096)
            k = min(4096 - o, len(b) - i)
            cur = self.data.get(blk, bytes(4096))
            self.data[blk] = cur[:o] + b[i:i + k] + cur[o + k:]
            i += k
        self.size = max(self.size, off + len(b))

    def resize(self, n):
        if n < self.size:
            last, o = divmod(n, 4096)
            for b in [b for b in self.data if b > last or (b == last and o == 0)]:
                del self.data[b]
            if last in self.data:
                self.data[last] = self.data[last][:o] + bytes(4096 - o)
        self.size = n

    def content(self):
        out = bytearray(self.size)
        for b, d in self.data.items():
            e = min(self.size, b * 4096 + 4096)
            if e > b * 4096:
                out[b * 4096:e] = d[:e - b * 4096]
        return bytes(out)


class Model:
    """What the file system should hold."""

    def __init__(self):
        self.root = Node(DIR | 0o755)
        self.root.links = 2
        self.fds = {}

    def walk(self, path):
        n = self.root
        for p in [p for p in path.split("/") if p]:
            if n is None or n.type() != DIR:
                return None
            n = n.ents.get(p)
        return n

    def up(self, path):
        d, _, name = path.rpartition("/")
        return self.walk(d), name

    def below(self, a, d):
        """Is directory node a at or above d?"""
        if a is d:
            return True
        return any(self.below(x, d) for x in a.ents.values() if x.type() == DIR)

    def add(self, path, node):
        d, name = self.up(path)
        d.ents[name] = node
        node.links = 2 if node.type() == DIR else node.links + 1
        if node.type() == DIR:
            d.links += 1

    def step(self, line):
        w = line.split()
        op = w[0]
        if op in "mlwtuarox":
            pass
        if op in ("m", "l"):
            d, name = self.up(w[1])
            if d is None or d.type() != DIR:
                return KIND
            if name in d.ents:
                return NAME
            if op == "l":
                n = Node(LNK | 0o777)
                n.target = w[2].encode()
                n.size = len(n.target)
            else:
                n = Node(int(w[2]), int(w[3]), int(w[4]))
                n.dev = int(w[5])
            self.add(w[1], n)
            return OK
        if op in ("w", "t", "a"):
            n = self.walk(w[1])
            if n is None:
                return NAME
            if op == "a":
                if int(w[2]) < 4096:
                    n.mode = n.type() | int(w[2])
                n.uid, n.gid = int(w[3]), int(w[4])
                return OK
            if n.type() != REG:
                return KIND
            if op == "w":
                n.write(int(w[2]), pat(int(w[4]), int(w[2]), int(w[3])))
            else:
                n.resize(int(w[2]))
            return OK
        if op in ("u", "r"):
            d, name = self.up(w[1])
            n = self.walk(w[1])
            if d is None or n is None or not name:
                return NAME
            if (n.type() == DIR) != (op == "r"):
                return KIND
            if op == "r" and n.ents:
                return FULLDIR
            del d.ents[name]
            if op == "r":
                d.links -= 1
                n.links = 0
            else:
                n.links -= 1
            return OK
        if op == "h":
            n, (d, name) = self.walk(w[1]), self.up(w[2])
            if n is None:
                return NAME
            if d is None or d.type() != DIR or n.type() == DIR:
                return KIND
            if name in d.ents:
                return NAME
            d.ents[name] = n
            n.links += 1
            return OK
        if op == "n":
            a, b = self.walk(w[1]), self.walk(w[2])
            (d1, n1), (d2, n2) = self.up(w[1]), self.up(w[2])
            if d2 is None or d2.type() != DIR:
                return KIND
            if a is None or (b is not None and w[3] == "0"):
                return NAME
            if a is b:
                return OK
            if a.type() == DIR and self.below(a, d2):
                return KIND
            if b is not None:
                if (a.type() == DIR) != (b.type() == DIR):
                    return KIND
                if b.ents:
                    return FULLDIR
                if b.type() == DIR:
                    d2.links -= 1
                    b.links = 0
                else:
                    b.links -= 1
            del d1.ents[n1]
            d2.ents[n2] = a
            if a.type() == DIR:
                d1.links -= 1
                d2.links += 1
            return OK
        if op == "x":
            a, b = self.walk(w[1]), self.walk(w[2])
            (d1, n1), (d2, n2) = self.up(w[1]), self.up(w[2])
            if a is None or b is None:
                return NAME
            if a is b:
                return OK
            if (a.type() == DIR and self.below(a, d2)) or (b.type() == DIR and self.below(b, d1)):
                return KIND
            d1.ents[n1], d2.ents[n2] = b, a
            for n, f, t in ((a, d1, d2), (b, d2, d1)):
                if n.type() == DIR:
                    f.links -= 1
                    t.links += 1
            return OK
        if op == "o":
            n = self.walk(w[1])
            if n is None or w[2] in self.fds:
                return NAME
            self.fds[w[2]] = n
            return OK
        if op == "W":
            n = self.fds.get(w[1])
            if n is None:
                return NAME
            if n.type() != REG:
                return KIND
            n.write(int(w[2]), pat(int(w[4]), int(w[2]), int(w[3])))
            return OK
        if op == "c":
            return OK if self.fds.pop(w[1], None) is not None else NAME
        return OK

    def tree(self):
        """path -> node, for every name."""
        out = {}

        def go(n, p):
            out[p] = n
            for k, c in n.ents.items():
                go(c, p + "/" + k)

        go(self.root, "")
        return out


def sig(n):
    """What of a node must be right after a cut, whatever became of its data."""
    size = -1 if n.type() == DIR else n.size
    return (n.mode, n.uid, n.gid, n.links, size)


class Script:
    """Random operations, kept to a small set of names so that they meet."""

    def __init__(self, rnd, model, small, big):
        self.r, self.m, self.small, self.big = rnd, model, small, big

    def path(self, dirs_only=False):
        r = self.r
        t = self.m.tree()
        c = [p for p, n in t.items() if p and "lost+found" not in p and (not dirs_only or n.type() == DIR)]
        return r.choice(c) if c else "/none"

    def new(self):
        r = self.r
        dirs = [p for p, n in self.m.tree().items() if n.type() == DIR and "lost+found" not in p and p.count("/") < 6]
        name = "n%d" % r.randrange(60)
        if r.random() < 0.2:
            name = "long-name-" * r.randrange(1, 24) + name
        return r.choice(dirs) + "/" + name

    def line(self):
        r = self.r
        k = r.random()
        if k < 0.16:
            return "m %s %d %d %d 0" % (self.new(), REG | r.choice([0o644, 0o600, 0o4755]), r.choice([0, 1000, 70000]), r.choice([0, 100, 99999]))
        if k < 0.23:
            return "m %s %d 0 0 0" % (self.new(), DIR | 0o755)
        if k < 0.26:
            return "m %s %d 0 0 %d" % (self.new(), r.choice([CHR, FIFO]) | 0o620, r.choice([0x105, 0x12345678]))
        if k < 0.30:
            return "l %s %s" % (self.new(), "t" * r.choice([1, 59, 60, 61, 700]))
        if k < 0.62:
            p = self.path()
            n = self.m.walk(p)
            size = n.size if n and n.type() == REG else 0
            if self.small:
                off = r.choice([size, r.randrange(size + 1), size + r.randrange(20000)])
                ln = min(r.choice([1, 100, 512, 1000, 4096]), 4096 - off % 4096)
            else:
                off = r.choice([size, size, r.randrange(size + 1), size + r.randrange(300000), r.randrange(self.big)])
                ln = r.choice([1, 100, 4096, 5000, 30000, 120000])
            return "w %s %d %d %d" % (p, off, ln, r.randrange(1, 255))
        if k < 0.70:
            p = self.path()
            n = self.m.walk(p)
            return "t %s %d" % (p, r.choice([0, r.randrange((n.size if n else 0) + 1), r.randrange(60000)]))
        if k < 0.78:
            return "u " + self.path()
        if k < 0.81:
            return "r " + self.path(True)
        if k < 0.87:
            return "n %s %s %d" % (self.path(), self.new() if r.random() < 0.6 else self.path(), r.randrange(2))
        if k < 0.89:
            return "x %s %s" % (self.path(), self.path())
        if k < 0.92:
            return "h %s %s" % (self.path(), self.new())
        if k < 0.94:
            return "a %s %d %d %d %d" % (self.path(), r.choice([0o600, 0o777]), r.randrange(100000), r.randrange(100000), r.randrange(1 << 33) * 10**9)
        if k < 0.955:
            return "o %s %d" % (self.path(), r.randrange(8))
        if k < 0.965:
            return "W %d %d %d %d" % (r.randrange(8), r.randrange(8) * 4096, r.choice([10, 4096]), r.randrange(1, 255))
        if k < 0.975:
            return "c %d" % r.randrange(8)
        return r.choice(["y", "y", "k"])


def dump(host, img):
    """ext4host's listing of an image: path -> (mode, uid, gid, size, links, mtime, bytes, crc)."""
    out = {}
    for l in run([host, img]).decode().splitlines():
        w = l.split(" ")
        out[w[0]] = [int(x) for x in w[1:]]
    return out


def compare(host, img, model, where):
    d = dump(host, img)
    t = model.tree()
    t = {p: n for p, n in t.items()}
    d = {p: x for p, x in d.items() if not p.startswith("/lost+found")}
    if set(d) != set(t):
        raise SystemExit("%s: names differ: only on disk %s, only in the model %s" % (where, sorted(set(d) - set(t))[:5], sorted(set(t) - set(d))[:5]))
    for p, n in t.items():
        mode, uid, gid, size, links, mtime, got, crc = d[p]
        want = (n.mode, n.uid, n.gid)
        if (mode, uid, gid) != want or (p and links != n.links):
            raise SystemExit("%s: %s: %o %d %d links %d, not %o %d %d links %d" % (where, p, mode, uid, gid, links, n.mode, n.uid, n.gid, n.links))
        if n.type() in (REG, LNK):
            c = n.content() if n.type() == REG else n.target
            if size != len(c) or got != size or crc != zlib.crc32(c):
                raise SystemExit("%s: %s: %d bytes (read %d), crc %x, not %d, %x" % (where, p, size, got, crc, len(c), zlib.crc32(c)))


def fsck(img, where):
    r = subprocess.run(["e2fsck", "-fn", img], stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    if r.returncode != 0:
        raise SystemExit("%s: e2fsck finds faults (exit %d):\n%s" % (where, r.returncode, r.stdout.decode("latin1")[-3000:]))


def rdump(img, model, tmp, where):
    """The same files, as debugfs copies them out."""
    d = os.path.join(tmp, "rdump")
    shutil.rmtree(d, ignore_errors=True)
    os.mkdir(d)
    run(["debugfs", "-R", "rdump / " + d, img])
    for p, n in model.tree().items():
        if n.type() == REG:
            got = open(d + p, "rb").read()
            if got != n.content():
                raise SystemExit("%s: debugfs reads other bytes in %s" % (where, p))
        elif n.type() == LNK and os.readlink(d + p).encode() != n.target:
            raise SystemExit("%s: debugfs reads another target in %s" % (where, p))
    shutil.rmtree(d)


def make(kind, img, tmp, rnd, seedtree, spare=0):
    opts, kib, journal = KINDS[kind]
    if os.path.exists(img):
        os.unlink(img)
    cmd = ["mke2fs", "-q", "-F", "-E", "lazy_itable_init=0,root_owner=0:0", "-U", "%08x-1111-2222-3333-444444444444" % rnd.getrandbits(32)] + opts
    if journal:
        cmd += ["-J", "size=%d" % (4 if "4096" in opts else 2 if "2048" in opts else 1)]
    m = Model()
    if seedtree:
        # Something is there already, written by e2fsprogs: a directory
        # with a hash tree, and a file of some size.
        src = os.path.join(tmp, "src")
        shutil.rmtree(src, ignore_errors=True)
        os.makedirs(src + "/many")
        for i in range(200):
            name = "/many/a-file-with-a-long-name-%04d" % i
            open(src + name, "w").close()
            os.chmod(src + name, 0o644)
        os.chmod(src + "/many", 0o755)
        os.chmod(src, 0o755)
        open(src + "/data", "wb").write(pat(9, 0, 150000))
        os.chmod(src + "/data", 0o644)
        os.link(src + "/data", src + "/data2")
        cmd += ["-d", src]
        u, g = os.getuid(), os.getgid()
        many = Node(DIR | 0o755, u, g)
        m.add("/many", many)
        for i in range(200):
            m.add("/many/a-file-with-a-long-name-%04d" % i, Node(REG | 0o644, u, g))
        f = Node(REG | 0o644, u, g)
        f.write(0, pat(9, 0, 150000))
        m.add("/data", f)
        m.add("/data2", f)
    run(cmd + [img, "%dk" % kib])
    if seedtree:
        run(["e2fsck", "-fyD", img], ok=(0, 1))
    if spare:
        # Almost full: what an operation frees is soon wanted again.
        bs = int(opts[opts.index("-b") + 1])
        free = int([l for l in run(["dumpe2fs", "-h", img]).decode().splitlines() if l.startswith("Free blocks:")][0].split()[2])
        size = max(free - free // 100 - spare, 1) * bs
        p = os.path.join(tmp, "fill")
        open(p, "wb").write(pat(1, 0, size))
        os.chmod(p, 0o600)
        run(["debugfs", "-w", "-R", "write %s fill" % p, img])
        f = Node(REG | 0o600, os.getuid(), os.getgid())
        f.write(0, pat(1, 0, size))
        m.add("/fill", f)
    if kind == "ext4" and rnd.random() < 0.5:
        # As Linux leaves the journal of such a file system: with checksums.
        run(["debugfs", "-w", "-R", "journal_open -c -v 3", img])
    fsck(img, "mke2fs")
    return m


def steps(rnd, m, n, small):
    """Makes a script of n steps and the codes it has to give. small: each
    step is one transaction's work, and the state after each is kept."""
    s = Script(rnd, m, small, 9000000)
    lines, codes, states = [], [], [snap(m)] if small else []
    while len(lines) < n:
        l = s.line()
        if l[0] in "nhxu" and "lost+found" in l:
            continue
        lines.append(l)
        codes.append(m.step(l))
        if small:
            states.append(snap(m))
    return lines, codes, states


def snap(m):
    """The state for the cuts: path -> (sig, identity, content)."""
    return {p: (sig(n), id(n), (dict(n.data) if n.type() == REG else n.target), n) for p, n in m.tree().items()}


def execute(host, img, lines, tmp):
    sc, out, log = (os.path.join(tmp, x) for x in ("script", "out.img", "log"))
    open(sc, "w").write("\n".join(lines) + "\n")
    r = subprocess.run([host, img, sc, out, log], stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    if r.returncode != 0:
        raise SystemExit("ext4host: exit %d %s after %d lines" % (r.returncode, r.stderr.decode(), len(r.stdout.split())))
    return [int(x) for x in r.stdout.split()], out, log


def random_round(host, kind, rnd, n, tmp):
    img = os.path.join(tmp, "a.img")
    m = make(kind, img, tmp, rnd, rnd.random() < 0.6)
    lines, codes, _ = steps(rnd, m, n, False)
    got, out, log = execute(host, img, lines, tmp)
    if NOSPC in got:
        # The model has no size: go on only as far as the disk did.
        k = got.index(NOSPC)
        return random_full(host, kind, out, lines, k)
    for i, (a, b) in enumerate(zip(got, codes)):
        if a != b:
            raise SystemExit("%s: step %d, %s: %d, not %d" % (kind, i, lines[i][:200], a, b))
    fsck(out, kind)
    compare(host, out, m, kind)
    rdump(out, m, tmp, kind)
    return "%d steps" % n


def random_full(host, kind, out, lines, k):
    fsck(out, kind + " (full)")
    dump(host, out)
    return "full at step %d" % k


def read_log(path):
    """The log as a list: ("w", offset, bytes), ("f",) or ("s", step)."""
    b = open(path, "rb").read()
    out, i = [], 0
    while i < len(b):
        off, n = struct.unpack_from("<QI", b, i)
        i += 12
        if off:
            out.append(("w", off - 1, b[i:i + n]))
            i += n
        else:
            out.append(("s", n) if n else ("f",))
    return out


def cut_image(base, log, at, rnd):
    """The disk if the power goes just before entry `at` of the log."""
    img = bytearray(base)
    last = 0
    for i in range(at):
        if log[i][0] == "f":
            last = i
    how = rnd.choice(["none", "all", "some", "some", "torn"])
    for i in range(at):
        e = log[i]
        if e[0] != "w":
            continue
        if i < last or how == "all" or (how != "none" and rnd.random() < 0.5):
            d = e[2]
            # The two sectors of the superblock (at byte 1024) stay together:
            # e2fsck, too, takes one with a wrong checksum for no file system.
            sb = 1024 - e[1] if len(d) >= 1024 else -1
            if i > last and how == "torn":
                both = rnd.random() < 0.5
                for s in range(0, len(d), 512):
                    if both if s - sb in (0, 512) else rnd.random() < 0.5:
                        img[e[1] + s:e[1] + s + 512] = d[s:s + 512]
            else:
                img[e[1]:e[1] + len(d)] = d
    return img


def check_cut(host, img, states, lo, hi, tmp, where):
    """The recovered image must be one of states[lo..hi]."""
    d = {p: x for p, x in dump(host, img).items() if not p.startswith("/lost+found")}
    have = {p: (x[0], x[1], x[2], x[4] if p else 0, -1 if x[0] & 0o170000 == DIR else x[3]) for p, x in d.items()}

    def want(s):
        return {p: (g[0], g[1], g[2], g[3] if p else 0, g[4] if g[0] & 0o170000 not in (CHR, FIFO) else 0) for p, (g, _, _, _) in s.items()}

    found = [j for j in range(lo, hi + 1) if want(states[j]) == have]
    if not found:
        w = want(states[hi])
        diff = [(p, have.get(p), w.get(p)) for p in sorted(set(have) | set(w)) if have.get(p) != w.get(p)][:6]
        raise SystemExit("%s: not the state after any of steps %d to %d; from the last it differs in %s" % (where, lo, hi, diff))
    # The files' bytes: a sector may be newer than the names are (data is
    # written in place), but it was the file's at one of the steps.
    rd = os.path.join(tmp, "rd")
    shutil.rmtree(rd, ignore_errors=True)
    os.mkdir(rd)
    run(["debugfs", "-R", "rdump / " + rd, img])
    for j in found:
        bad = None
        for p, (g, ident, data, node) in states[j].items():
            if g[0] & 0o170000 != REG:
                continue
            got = open(rd + p, "rb").read()
            vers = []
            for k in range(j, hi + 1):
                for _, i2, d2, _ in states[k].values():
                    if i2 == ident and all(d2 is not v and d2 != v for v in vers):
                        vers.append(d2)
                        break
            for b in range(0, (len(got) + 4095) // 4096):
                c = got[b * 4096:b * 4096 + 4096]
                cand = [v.get(b, bytes(4096)) for v in vers]
                for s in range(0, len(c), 512):
                    x = c[s:s + 512]
                    if not any(v[s:s + len(x)] == x for v in cand) and x.strip(b"\0"):
                        bad = (p, b * 4096 + s)
            if bad:
                break
        if not bad:
            shutil.rmtree(rd)
            return j
    raise SystemExit("%s: %s has bytes at %d that it never had" % (where, bad[0], bad[1]))


def cut_round(host, kind, rnd, n, cuts, tmp, keep):
    img = os.path.join(tmp, "a.img")
    m = make(kind, img, tmp, rnd, rnd.random() < 0.3, rnd.choice([0, 60, 150]))
    lines, codes, states = steps(rnd, m, n, True)
    got, out, logf = execute(host, img, lines, tmp)
    if NOSPC in got:
        n = got.index(NOSPC)                # the model has no size: only as far as the disk went
        lines, codes, states = lines[:n], codes[:n], states[:n + 1]
        got, out, logf = execute(host, img, lines, tmp)
    for i, (a, b) in enumerate(zip(got, codes)):
        if a != b:
            raise SystemExit("%s: step %d, %s: %d, not %d" % (kind, i, lines[i][:200], a, b))
    fsck(out, kind)
    log = read_log(logf)
    base = open(img, "rb").read()
    ends = [i for i, e in enumerate(log) if e[0] == "s"]
    c1, c2 = os.path.join(tmp, "c1.img"), os.path.join(tmp, "c2.img")
    empty = os.path.join(tmp, "empty")
    open(empty, "w").close()
    for c in range(cuts):
        # Often near a flush, where the order matters.
        at = rnd.randrange(len(log) + 1)
        if rnd.random() < 0.5:
            f = [i for i, e in enumerate(log) if e[0] == "f"]
            at = max(0, min(len(log), rnd.choice(f) + rnd.randrange(-2, 6)))
        done = sum(1 for e in ends if e < at)
        lo = 0
        for i in range(done):
            if lines[i] == "y":
                lo = i + 1
        hi = min(done + 1, n)
        where = "%s, cut %d at entry %d of %d (steps %d..%d)" % (kind, c, at, len(log), lo, hi)
        disk = cut_image(base, log, at, rnd)
        open(c1, "wb").write(disk)
        open(c2, "wb").write(disk)
        try:
            r = subprocess.run([host, c1, empty, c1, os.path.join(tmp, "log2")], stdout=subprocess.PIPE, stderr=subprocess.PIPE)
            if r.returncode != 0:
                raise SystemExit("%s: ext4host cannot mount it: exit %d %s" % (where, r.returncode, r.stderr.decode()))
            fsck(c1, where)
            j1 = check_cut(host, c1, states, lo, hi, tmp, where)
            run(["e2fsck", "-fy", c2], ok=(0, 1))
            check_cut(host, c2, states, lo, hi, tmp, where + ", replayed by e2fsck")
        except SystemExit:
            if keep:
                open(os.path.join(keep, "cut.img"), "wb").write(disk)
                shutil.copy(img, os.path.join(keep, "base.img"))
                shutil.copy(logf, os.path.join(keep, "log"))
                open(os.path.join(keep, "script"), "w").write("\n".join(lines) + "\n")
            raise
    return "%d steps, %d cuts" % (n, cuts)


def journal_round(host, rnd, tmp):
    """Journals written by debugfs, with every kind of checksum, revoke
    records, and a block that looks like the journal's own: ext4host has to
    replay them as debugfs does."""
    n = 0
    for sums in ([], ["-c", "-v", "2"], ["-c", "-v", "3"]):
        for opts in (["-O", "^64bit,^metadata_csum", "-b", "1024"], ["-O", "64bit,metadata_csum", "-b", "4096"]):
            if sums and "^metadata_csum" in opts[1]:
                continue                        # debugfs then uses an older kind, and does not read back its own
            img, ref = os.path.join(tmp, "a.img"), os.path.join(tmp, "ref.img")
            if os.path.exists(img):
                os.unlink(img)
            run(["mke2fs", "-q", "-F", "-t", "ext4"] + opts + ["-J", "size=%d" % (4 if "4096" in opts else 1), img, "12M"])
            bs = int(opts[-1])
            free = 2900 if bs == 4096 else 11000
            data = []
            for i in range(4):
                p = os.path.join(tmp, "j%d" % i)
                b = bytearray(rnd.randbytes(bs * 40))
                if i == 1:
                    b[:4] = struct.pack(">I", 0xC03B3998)
                open(p, "wb").write(b)
                data.append(p)
            blocks = lambda a, k: ",".join(str(free + a + j) for j in range(k))
            cmds = ["jo " + " ".join(sums), "jw -b %s %s" % (blocks(0, 40), data[0]), "jw -b %s %s" % (blocks(20, 40), data[1]),
                    "jw -r %s" % blocks(10, 25), "jw -b %s %s" % (blocks(30, 40), data[2]), "jw -b %s -r %s %s" % (blocks(5, 3), blocks(60, 5), data[3]), "jc"]
            cf = os.path.join(tmp, "cmds")
            open(cf, "w").write("\n".join(cmds) + "\n")
            run(["debugfs", "-w", "-f", cf, img])
            shutil.copy(img, ref)
            run(["debugfs", "-w", "-R", "jr", ref])
            want = open(ref, "rb").read()[free * bs:(free + 80) * bs]
            if want == open(img, "rb").read()[free * bs:(free + 80) * bs]:
                raise SystemExit("journals: debugfs replayed nothing")
            _, out, _ = execute(host, img, [], tmp)
            got = open(out, "rb").read()[free * bs:(free + 80) * bs]
            if got != want:
                bad = [free + i for i in range(80) if got[i * bs:i * bs + bs] != want[i * bs:i * bs + bs]]
                raise SystemExit("journals %s %s: blocks %s differ from what debugfs replays" % (sums, opts, bad))
            fsck(out, "journals")
            n += 1
    return "%d replayed as debugfs does" % n


def special_round(host, kind, rnd, tmp):
    """What random operations seldom reach: extent trees two levels deep
    (or all the indirect blocks), built in any order and cut from the end,
    a directory whose hash tree has two levels, a directory of many
    entries, and a file with holes of gigabytes."""
    img = os.path.join(tmp, "a.img")
    m = Model()
    src = os.path.join(tmp, "src")
    shutil.rmtree(src, ignore_errors=True)
    os.makedirs(src + "/deep")
    os.chmod(src, 0o755)
    os.chmod(src + "/deep", 0o755)
    u, g = os.getuid(), os.getgid()
    m.add("/deep", Node(DIR | 0o755, u, g))
    for i in range(1500):
        name = "/deep/" + "x" * 90 + "%d" % i
        open(src + name, "w").close()
        os.chmod(src + name, 0o644)
        m.add(name, Node(REG | 0o644, u, g))
    opts, _, journal = KINDS[kind]
    opts = [o for i, o in enumerate(opts) if o != "-N" and (i == 0 or opts[i - 1] != "-N")]
    if os.path.exists(img):
        os.unlink(img)
    run(["mke2fs", "-q", "-F", "-E", "root_owner=0:0", "-N", "4000", "-d", src] + opts + (["-J", "size=4"] if journal else []) + [img, "24M"])
    run(["e2fsck", "-fyD", img], ok=(0, 1))
    lines = ["m /f %d 0 0 0" % (REG | 0o644), "m /g %d 0 0 0" % (REG | 0o644), "m /d %d 0 0 0" % (DIR | 0o755)]
    order = list(range(0, 2400, 2))
    rnd.shuffle(order)
    bs = int(opts[opts.index("-b") + 1])
    for k, b in enumerate(order):
        lines.append("w /f %d %d %d" % (b * bs, rnd.choice([bs, bs // 2]), rnd.randrange(1, 255)))
        if k % 3 == 0:
            lines.append("w /g %d %d %d" % (k * 1024, 1024, rnd.randrange(1, 255)))
        if k % 2 == 0:
            lines.append("m /d/%s%d %d 0 0 0" % ("y" * rnd.randrange(120), k, REG | 0o600))
    far = 3000000 if kind.startswith("ext4") else 70000
    lines += ["m /s %d 0 0 0" % (REG | 0o644), "w /s 10 10 3", "w /s %d 100 4" % (far * bs - 50 if far > 100000 else far * 1024), "t /s 5000"]
    lines += ["u /deep/%s%d" % ("x" * 90, i) for i in rnd.sample(range(1500), 700)]
    lines += ["m /deep/new-%d %d 0 0 0" % (i, REG | 0o600) for i in range(40)]
    lines += ["t /f %d" % (1201 * bs + 7), "y"]
    lines += ["u /deep/new-%d" % i for i in range(40)]
    lines += ["t /g 1000", "w /f %d 3000 77" % (1000 * bs), "u /g"]
    codes = [m.step(l) for l in lines]
    got, out, _ = execute(host, img, lines, tmp)
    for i, (a, b) in enumerate(zip(got, codes)):
        if a != b:
            raise SystemExit("%s: step %d, %s: %d, not %d" % (kind, i, lines[i][:200], a, b))
    fsck(out, kind)
    compare(host, out, m, kind)
    rdump(out, m, tmp, kind)
    # And with everything gone, all blocks are free again.
    more = ["u /f", "u /s"] + ["u " + p for p, n in m.tree().items() if p.startswith(("/d/", "/deep/"))] + ["r /d", "r /deep"]
    got, out2, _ = execute(host, shutil.copy(out, img), more, tmp)
    if any(got):
        raise SystemExit("%s: removing: %s" % (kind, [(l, c) for l, c in zip(more, got) if c][:3]))
    fsck(out2, kind + ", emptied")
    return "deep trees, %d steps" % (len(lines) + len(more))


def main():
    a = argparse.ArgumentParser()
    a.add_argument("--host", required=True)
    a.add_argument("--rounds", type=int, default=3)
    a.add_argument("--steps", type=int, default=400)
    a.add_argument("--cuts", type=int, default=12)
    a.add_argument("--seed", type=int, default=1)
    a.add_argument("--only")
    a.add_argument("--keep")
    o = a.parse_args()
    if not shutil.which("mke2fs"):
        print("SKIP ext4_test: mke2fs is missing")
        return
    os.environ["DEBUGFS_PAGER"] = "cat"
    with tempfile.TemporaryDirectory() as tmp:
        if not o.only or o.only == "journals":
            print("ok   journals: " + journal_round(o.host, random.Random(o.seed), tmp), flush=True)
        for r in range(o.seed, o.seed + o.rounds):
            for kind in KINDS:
                if o.only and o.only != kind:
                    continue
                rnd = random.Random("%d %s" % (r, kind))
                try:
                    if r == o.seed:
                        print("ok   %s, %s" % (kind, special_round(o.host, kind, rnd, tmp)), flush=True)
                    print("ok   %s, seed %d: %s" % (kind, r, random_round(o.host, kind, rnd, o.steps, tmp)), flush=True)
                    if KINDS[kind][2] and o.cuts:
                        print("ok   %s, seed %d, power cuts: %s" % (kind, r, cut_round(o.host, kind, rnd, o.steps // 2, o.cuts, tmp, o.keep)), flush=True)
                except SystemExit as e:
                    if o.keep:
                        for f in ("a.img", "out.img", "script", "log"):
                            if os.path.exists(os.path.join(tmp, f)):
                                shutil.copy(os.path.join(tmp, f), os.path.join(o.keep, "last-" + f))
                    print("FAIL %s, seed %d: %s" % (kind, r, e))
                    sys.exit(1)


main()
