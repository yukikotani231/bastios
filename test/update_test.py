#!/usr/bin/env python3
"""Safe updates of an installed system (docs/updating.md), in QEMU.

    update_test.py [bios|uefi] [virtio|nvme|ahci|sd|emmc] [--cuts N] [--seed S] [--only-cuts]

Needs build/bastios.elf and build/limine-ab. Makes an installed disk on the
host (test/instdisk.py) with update files on its file system, then, driving
`bstboot` over the serial line:
  - damaged and short update files are refused and leave the system as it was;
  - an update goes to the other slot, is tried at the next start, falls back
    when it is not confirmed, and stays once it is; `rollback` goes back;
  - an update whose kernel hangs is started three times and then no more;
  - the power is cut N times at random moments of an update (QEMU is
    killed): the old system starts each time, and the new one is only ever
    offered when all of it is on the disk.
"""
import argparse, os, random, re, select, shutil, subprocess, sys, tempfile, time

import instdisk
from instdisk import NONE, mkinstall, mkupdate

HERE = os.path.dirname(os.path.abspath(__file__))
OVMF, OVMF_VARS = "/usr/share/OVMF/OVMF_CODE_4M.fd", "/usr/share/OVMF/OVMF_VARS_4M.fd"
ap = argparse.ArgumentParser()
ap.add_argument("what", nargs="*")
ap.add_argument("--cuts", type=int, default=3)
ap.add_argument("--seed", type=int, default=1)
ap.add_argument("--only-cuts", action="store_true")
args = ap.parse_args()
firmware = "uefi" if "uefi" in args.what else "bios"
bus = next((b for b in ("nvme", "ahci", "sd", "emmc") if b in args.what), "virtio")
LOG = open(os.environ["UPDATE_LOG"], "ab") if os.environ.get("UPDATE_LOG") else None
fails = 0


def check(name, ok, detail=""):
    global fails
    print(("ok   " if ok else "FAIL ") + f"({firmware}, {bus}) " + name + ("" if ok else ": " + str(detail)), flush=True)
    fails += not ok
    return ok


class Machine:
    def __init__(self, disk, tmp, limit=240):
        a = ["qemu-system-x86_64", "-cpu", "qemu64,+pdpe1gb", "-m", "512M", "-smp", "2", "-display", "none", "-monitor", "none",
             "-net", "none", "-serial", "stdio", "-drive", f"file={disk},format=raw,if=none,id=d"]
        if bus in ("sd", "emmc"):   # QEMU takes only a power of two for a card
            os.truncate(disk, 1 << (os.path.getsize(disk) - 1).bit_length())
        a += {"virtio": ["-device", "virtio-blk-pci,drive=d,bootindex=1"],
              "nvme": ["-device", "nvme,serial=bastios,drive=d,bootindex=1"],
              "ahci": ["-device", "ahci,id=ahci", "-device", "ide-hd,drive=d,bus=ahci.0,bootindex=1"],
              "sd": ["-device", "sdhci-pci", "-device", "sd-card,drive=d"],
              "emmc": ["-device", "sdhci-pci", "-device", "emmc,drive=d"]}[bus]
        if firmware == "uefi":
            vars_ = os.path.join(tmp, "vars.fd")
            shutil.copy(OVMF_VARS, vars_)
            a += ["-drive", f"if=pflash,format=raw,readonly=on,file={OVMF}", "-drive", f"if=pflash,format=raw,file={vars_}"]
        self.q = subprocess.Popen(a, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        self.out, self.at, self.limit = b"", 0, limit

    def wait(self, marker, limit=None):
        """Reads up to marker; the text before it, or None."""
        end, m = time.time() + (limit or self.limit), marker.encode()
        while m not in self.out[self.at:]:
            r, _, _ = select.select([self.q.stdout], [], [], 0.5)
            d = os.read(self.q.stdout.fileno(), 65536) if r else b""
            if LOG:
                LOG.write(d)
                LOG.flush()
            self.out += d
            if time.time() > end or (r and not d):
                return None
        i = self.out.index(m, self.at)
        text = self.out[self.at:i]
        self.at = i + len(m)
        return re.sub(r"\x1b\[[0-9;?]*[A-Za-z]", "", text.decode("latin-1")).replace("\r", "")

    def send(self, s):
        self.q.stdin.write(s.encode())
        self.q.stdin.flush()

    def shell(self):
        """Waits for the system to come up, and opens ash. The boot's output, or None."""
        up = self.wait("bastios> ")
        if up is None:
            return None
        self.send("ash\r")
        return up if self.wait("# ") is not None else None

    def run(self, cmd):
        self.send(cmd + "; echo EXIT$?.\r")
        self.wait("EXIT$?.")                         # the echo of the command
        out = self.wait("EXIT")
        rc = self.wait(".")
        self.wait("# ")
        return (out or "").strip("\n"), rc

    def tail(self):
        return self.out[-700:].decode("latin-1")

    def cut(self):
        self.q.kill()
        self.q.wait()


def updates(tmp):
    """Update files: two (the real kernel), hang (one that never comes up), damaged, short."""
    d = os.path.join(tmp, "files")
    os.mkdir(d)
    image = mkupdate.slot_image("build/bastios.elf")
    two = mkupdate.update(image, "two")
    stand_in = os.path.join(tmp, "stand-in.elf")
    subprocess.run([os.environ.get("CC", "cc"), "-m32", "-nostdlib", "-static", "-no-pie", "-Wl,--build-id=none", "-Wl,-Ttext=0x1000000",
                    "-Wl,-z,max-page-size=4096", "-Wl,--section-start=.mb=0xfff000", "-o", stand_in,
                    os.path.join(HERE, "bootslot_kernel.S")], check=True)
    hang = mkupdate.update(mkupdate.slot_image(stand_in), "hang")
    damaged = bytearray(two)
    damaged[len(two) // 2] ^= 1
    for name, data in (("two", two), ("hang", hang), ("damaged", damaged), ("short", two[:len(two) // 2]), ("text", b"no update\n" * 200)):
        with open(os.path.join(d, name + ".bup"), "wb") as f:
            f.write(data)
    return d, image


def status(m):
    return m.run("bstboot")[0]


def story(disk, tmp):
    m = Machine(disk, tmp)
    if not check("slot a starts on a new disk", m.shell() is not None, m.tail()):
        return m.cut()
    want = "slot a: one, running, known to work\nslot b: empty"
    s = status(m)
    check("status: one system, in slot a", s == want, s)
    for name, says in (("damaged", "SHA-256 differs"), ("short", "ends early"), ("text", "not a BastiOS update")):
        out, rc = m.run(f"bstboot update /disk/{name}.bup")
        s = status(m)
        check(f"a {name} file is refused", rc == "1" and says in out and s == want, out + s)
    out, rc = m.run("bstboot rollback")
    check("nothing to roll back to", rc == "1" and "empty" in out, out)
    out, rc = m.run("cat /disk/two.bup | bstboot update -")
    check("an update from a pipe is written", rc == "0" and "the next start tries it" in out, out)
    s = status(m)
    check("status: to be tried", s == "slot a: one, running, known to work\nslot b: two, to be tried at the next start", s)
    m.send("reboot -f\r")
    check("the new system comes up", m.shell() is not None, m.tail())
    s = status(m)
    check("status: on trial", s == "slot a: one, known to work\nslot b: two, running, on trial (bstboot confirm keeps it)", s)
    out, rc = m.run("bstboot update /disk/two.bup")
    check("no update over the system known to work", rc == "1" and "on trial" in out, out)
    for _ in range(3):                               # two tries left, then back
        m.send("reboot -f\r")
        if m.shell() is None:
            break
    s = status(m)
    check("not confirmed: the third restart goes back", s == "slot a: one, running, known to work\nslot b: two, did not come up", s)
    m.run("bstboot update /disk/two.bup")
    m.send("reboot -f\r")
    m.shell()
    out, rc = m.run("bstboot confirm")
    m.send("reboot -f\r")
    m.shell()
    s = status(m)
    check("confirmed: it stays", rc == "0" and s == "slot a: one\nslot b: two, running, known to work", out + s)
    m.run("bstboot rollback")
    m.send("reboot -f\r")
    m.shell()
    s = status(m)
    check("rollback: the old system again", s == "slot a: one, running, known to work\nslot b: two", s)
    m.run("bstboot update /disk/hang.bup")
    m.run("sync")
    for i in range(3):
        m.cut()
        m = Machine(disk, tmp)
        got = m.wait("started <slot=b>", 90)
        if not check(f"an update that hangs is started, time {i + 1}", got is not None, m.tail()):
            break
    m.cut()
    m = Machine(disk, tmp)
    m.shell()
    s = status(m)
    check("and then no more", s == "slot a: one, running, known to work\nslot b: hang, did not come up", s)
    m.cut()


def cuts(clean, tmp, image):
    rnd = random.Random(args.seed)
    disk = os.path.join(tmp, "cut.img")
    took = 4.0
    seen = {"empty": 0, "complete": 0}
    for i in range(args.cuts):
        subprocess.run(["cp", "--sparse=always", clean, disk], check=True)
        m = Machine(disk, tmp)
        if m.shell() is None:
            check(f"cut {i + 1}: the system starts", False, m.tail())
            m.cut()
            continue
        m.send("bstboot update /disk/two.bup\r")
        m.wait("writing two")
        t0, delay = time.time(), rnd.uniform(0, took * 1.15)
        if m.wait("tries it", delay) is not None:
            took = time.time() - t0
        m.cut()
        st = instdisk.states(disk)
        with open(disk, "rb") as f:
            f.seek(mkinstall.B_LBA * 512)
            whole = f.read(len(image)) == image
        offered = bool(st) and st[0][2] == 1
        ok = bool(st) and st[0][1] == 0 and (whole and st[0][5] == "two" if offered else st[0][2] == NONE and st[0][5] == "")
        seen["complete" if offered else "empty"] += 1
        check(f"cut {i + 1}, after {delay:.1f} s: {'the whole update is offered' if offered else 'no half update is offered'}", ok, (st, whole))
        m = Machine(disk, tmp)
        up = m.shell()
        s = status(m) if up is not None else m.tail()
        check(f"cut {i + 1}: the next start works", f"slot {'b: two' if offered else 'a: one'}, running" in s, s)
        m.cut()
    print(f"     cuts that left no update: {seen['empty']}, the whole one: {seen['complete']}")


def main():
    if not shutil.which("qemu-system-x86_64") or (firmware == "uefi" and not os.path.exists(OVMF)):
        print("SKIP update: qemu-system-x86_64 or OVMF missing")
        return 0
    mkupdate.need_tools()
    with tempfile.TemporaryDirectory() as tmp:
        files, image = updates(tmp)
        fs, pay, clean = (os.path.join(tmp, n) for n in ("fs.img", "pay", "disk.img"))
        subprocess.run([sys.executable, os.path.join(HERE, "compat", "mkdisk.py"), fs, ] +
                       [f"{n}={files}/{n}" for n in sorted(os.listdir(files))], check=True, stdout=subprocess.DEVNULL)
        subprocess.run([os.path.join(HERE, "..", "tools", "mkinstall.py"), pay, "--kernel", "build/bastios.elf", "--limine", "build/limine-ab",
                        "--conf", "boot/limine-installed.conf", "--version", "one"], check=True, stdout=subprocess.DEVNULL)
        instdisk.make(clean, pay, fs=fs)
        if not args.only_cuts:
            disk = os.path.join(tmp, "story.img")
            subprocess.run(["cp", "--sparse=always", clean, disk], check=True)
            story(disk, tmp)
        cuts(clean, tmp, image)
    print(f"update ({firmware}, {bus}): " + (f"{fails} FAILED" if fails else "ok"))
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
