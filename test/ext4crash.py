#!/usr/bin/env python3
"""Power cuts while the kernel writes to an ext4 file system.

    ext4crash.py --host EXT4HOST [--kernel K] [--kind KIND] [--on part|image] [--steps N] [--cuts N] [--boots N] [--seed S]

test/ext4_test.py cuts the power of src/ext4w.bastio run as a program. This
does it to the kernel, as test/crashsim.py does for BastiOS's own file
system: QEMU's blklogwrites driver logs every write and flush the drive
sees while `mpc sync` (user/mpc.c) makes files, replaces them by a rename,
links and removes them, and says each time an fsync or a sync has returned.
From the log this rebuilds the disk as a cut could have left it: all the
writes before some flush, and any of those after it, one perhaps torn.

The file system is a partition of the disk (--on part), or an image in a
file of BastiOS's own disk (--on image), whose file system then has to
keep the image's writes in order.

Of every such disk:
  - ext4host (test/ext4host.bastio) replays the journal, and e2fsck -fn
    finds nothing to say after it;
  - e2fsck replays the journal of a copy, and everything that had been
    promised by then is there, whole.
A few of them are then mounted by the kernel, which has to read the same
files, and to leave a file system that e2fsck finds nothing wrong with.
"""
import argparse, os, random, shutil, struct, subprocess, sys, tempfile, time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import crashsim  # noqa: E402

SECTOR = 512
FIRST = 2048                            # the partition's first sector
KINDS = {
    "ext4": ["-t", "ext4", "-b", "4096"],
    "ext4-1k": ["-t", "ext4", "-b", "1024", "-I", "256"],
    "ext3": ["-t", "ext3", "-b", "4096"],
}
MPC = os.path.join(os.path.dirname(HERE), "build", "user", "mpc.elf")


def run(cmd, ok=(0,)):
    r = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    if r.returncode not in ok:
        raise SystemExit("%s: exit %d\n%s" % (" ".join(cmd), r.returncode, r.stdout.decode(errors="replace")[-3000:]))
    return r.stdout.decode(errors="replace")


def file_system(kind, path, mib):
    run(["mke2fs", "-q", "-F"] + KINDS[kind] + [path, "%dM" % mib])
    cmds = path + ".cmds"
    with open(cmds, "w") as f:
        f.write("write %s mpc\nset_inode_field mpc mode 0100755\n" % MPC)
    run(["debugfs", "-w", "-f", cmds, path])
    with open(path, "rb") as f:
        return f.read()


def disk(kind, on, tmp):
    """The disk to start with, and where in it the partition is."""
    fs = os.path.join(tmp, "fs.img")
    if on == "image":
        data = file_system(kind, fs, 10)
        out = os.path.join(tmp, "disk.img")
        run([sys.executable, os.path.join(HERE, "compat", "mkdisk.py"), out, "ext4.img=" + fs])
        with open(out, "rb") as f:
            return f.read()
    data = file_system(kind, fs, 31)
    img = bytearray(crashsim.DISK_BYTES)
    img[446:462] = struct.pack("<B3sB3sII", 0, b"\0\2\0", 0x83, b"\0\0\0", FIRST, len(data) // SECTOR)
    img[510:512] = b"\x55\xaa"
    img[FIRST * SECTOR:FIRST * SECTOR + len(data)] = data
    return bytes(img)


def ext4_of(img, on):
    """The ext4 file system on a disk."""
    if on == "image":
        errors, _, _ = crashsim.fsck.check(img)
        if errors:
            raise SystemExit("the disk that holds the image is damaged: %s" % errors[:3])
        return READ(img)["ext4.img"]
    n = struct.unpack_from("<I", img, 458)[0]
    return bytes(img[FIRST * SECTOR:(FIRST + n) * SECTOR])


READ = crashsim.files                   # the files of a disk of BastiOS's own
crashsim.files = lambda f: f            # sync_check gets the files themselves


def files(path, tmp):
    """{path: bytes} of the regular files under /pc, read by debugfs."""
    top = os.path.join(tmp, "rdump")
    shutil.rmtree(top, ignore_errors=True)
    os.makedirs(top)
    run(["debugfs", "-R", "rdump /pc " + top, path])
    out = {}
    for d, _, names in os.walk(top):
        for n in names:
            p = os.path.join(d, n)
            if os.path.isfile(p):
                with open(p, "rb") as f:
                    out[os.path.relpath(p, top)] = f.read()
    return out


def start(kernel, drive, on, timeout):
    """Boots, and mounts the file system on /mnt. The guest, at a prompt."""
    g = crashsim.Guest(kernel, drive, timeout)
    src = "/dev/sda1" if on == "part" else "-o loop /disk/ext4.img"
    for line, mark in (("ash", b"\n# "), ("mkdir /mnt; mount -t ext4 %s /mnt && echo mounted: $?" % src, b"mounted: 0")):
        if line == "ash" and not g.until(b"bastios> "):
            break
        at = g.send(line)
        if not g.until(mark, start=at):
            break
    else:
        return g
    g.kill()
    raise SystemExit("the kernel did not mount it:\n" + g.out.decode(errors="replace")[-1500:])


def record(kernel, base, on, steps, tmp, timeout):
    """Runs the workload; the log, and what was promised when (as
    crashsim.record gives them)."""
    img, log = os.path.join(tmp, "rec.img"), os.path.join(tmp, "log.img")
    with open(img, "wb") as f:
        f.write(base)
    with open(log, "wb") as f:
        f.truncate(crashsim.LOG_BYTES)
    g = start(kernel, ["-machine", "q35", "-device", "pcie-root-port,id=rp1,chassis=1",
                       "-blockdev", "driver=file,filename=%s,node-name=d" % img,
                       "-blockdev", "driver=file,filename=%s,node-name=l" % log,
                       "-blockdev", "driver=blklogwrites,file=d,log=l,log-sector-size=512,node-name=w",
                       "-device", "nvme,serial=bastios,drive=w,bus=rp1"], on, timeout)
    size, count, marks = SECTOR, 0, []
    mark = g.send("/mnt/mpc sync /mnt/pc %d; echo mpc: sync ended: $?" % steps)
    while True:
        ok = g.until(b"mpc: at ", b"mpc: sync done", b"mpc: sync ended: 2", b"mpc: sync failed", start=mark)
        at = g.out.find(b"mpc: at ", mark)
        if not ok or at < 0:
            ok = ok and b"mpc: sync done" in g.out[mark:]
            break
        g.until(b"\n", start=at)
        _, _, what, step = g.out[at:].split(b"\n")[0].split()
        size, count = crashsim.entries_from(log, size, count)
        marks.append((count, what.decode(), int(step)))
        mark = at + 8
        g.send("")
    g.kill()
    if not ok:
        raise SystemExit("the recording run did not finish:\n" + g.out.decode(errors="replace")[-1500:])
    return crashsim.parse(log, marks)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--host", required=True, help="test/ext4host.bastio, built")
    ap.add_argument("--kernel", default=os.path.join(os.path.dirname(HERE), "build", "bastios.elf"))
    ap.add_argument("--kind", default="ext4", choices=sorted(KINDS))
    ap.add_argument("--on", default="part", choices=["part", "image"])
    ap.add_argument("--steps", type=int, default=24, help="of mpc sync")
    ap.add_argument("--cuts", type=int, default=60)
    ap.add_argument("--boots", type=int, default=3)
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--timeout", type=int, default=120)
    ap.add_argument("--keep", help="a directory for the disk of the first failure")
    a = ap.parse_args()
    rng = random.Random(a.seed)
    t0 = time.time()
    fails = 0
    with tempfile.TemporaryDirectory() as tmp:
        base = disk(a.kind, a.on, tmp)
        epochs, marks = record(a.kernel, base, a.on, a.steps, tmp, a.timeout)
        print("ext4crash: %s on a %s: %d writes in %d flush epochs, %d promises (%.0f s)"
              % (a.kind, a.on, sum(len(e) for e in epochs), len(epochs), len(marks), time.time() - t0))
        t0 = time.time()
        # The epochs the mount itself wrote are cut too, but seldom.
        first = marks[0][0] if marks else 0
        at = sorted(rng.randrange(len(epochs)) if rng.random() < 0.1 else rng.randrange(max(0, first - 4), len(epochs)) for _ in range(a.cuts))
        boot = set(rng.sample(range(len(at)), min(a.boots, len(at))))
        img, done = bytearray(base), 0
        one, two, empty = (os.path.join(tmp, n) for n in ("one.img", "two.img", "empty"))
        open(empty, "w").close()
        seen = {}
        for i, k in enumerate(at):
            while done < k:
                crashsim.apply(img, epochs[done])
                done += 1
            states = list(crashsim.cuts(epochs[k], rng))
            kind, writes = rng.choice([s for s in states if s[0] == rng.choice(["prefix", "reordered", "torn"])] or states)
            cut = bytearray(img)
            crashsim.apply(cut, writes)
            seen[kind] = seen.get(kind, 0) + 1
            where = "cut in epoch %d, %s, %d writes of %d" % (k, kind, len(writes), len(epochs[k]))
            try:
                fs = ext4_of(cut, a.on)
                for p in (one, two):
                    with open(p, "wb") as f:
                        f.write(fs)
                run([a.host, one, empty, one, os.path.join(tmp, "l")])
                run(["e2fsck", "-fn", one])
                run(["e2fsck", "-fy", two], ok=(0, 1))
                have = files(two, tmp)
                bad = crashsim.sync_check(have, [m for m in marks if m[0] <= k])
                if bad:
                    raise SystemExit("%s is not as promised" % bad)
                if have != files(one, tmp):
                    raise SystemExit("ext4host and e2fsck replay it differently")
                if i in boot:
                    where += ", booted"
                    path = os.path.join(tmp, "boot.img")
                    with open(path, "wb") as f:
                        f.write(cut)
                    g = start(a.kernel, ["-drive", "file=%s,format=raw,if=none,id=vd" % path, "-device", "virtio-blk-pci,drive=vd"], a.on, a.timeout)
                    mark = g.send("/mnt/mpc sum /mnt/pc; echo x > /mnt/new; umount /mnt; echo left: $?")
                    ok = g.until(b"left: 0", start=mark)
                    if a.on == "image":
                        mark2 = g.send("exit")          # the disk's last batch goes out within 100 ms
                        g.until(b"bastios> ", start=mark2)
                        time.sleep(0.5)
                    g.kill()
                    if not ok:
                        raise SystemExit("the kernel failed:\n" + g.out[mark:].decode(errors="replace")[-1500:])
                    got = sorted(x.split()[2:] for x in g.out[mark:].decode(errors="replace").split("\n") if x.startswith("mpc: sum "))
                    want = sorted([n[3:], str(len(d)), str(crashsim.fnv(d))] for n, d in have.items())
                    if got != want:
                        raise SystemExit("the kernel reads other files: %s" % [x for x in got + want if x not in got or x not in want][:4])
                    with open(path, "rb") as f:
                        after = ext4_of(f.read(), a.on)
                    with open(one, "wb") as f:
                        f.write(after)
                    run(["e2fsck", "-fn", one])
            except SystemExit as e:
                fails += 1
                print("FAIL", where + ":", e)
                if a.keep and fails == 1:
                    with open(os.path.join(a.keep, "cut.img"), "wb") as f:
                        f.write(cut)
                if fails >= 5:
                    break
        print("%s %d cuts (%s), %d of them booted: %d failed (%.0f s)" % ("FAIL" if fails else "ok  ", len(at),
              ", ".join("%d %s" % (n, k) for k, n in sorted(seen.items())), len(boot), fails, time.time() - t0))
    sys.exit(1 if fails else 0)


if __name__ == "__main__":
    main()
