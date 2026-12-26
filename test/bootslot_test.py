#!/usr/bin/env python3
"""The boot loader's half of safe updates (docs/updating.md): the Limine of an
installed disk (boot/limine-ab) starts the slot the boot state names, takes a
try off a new system before starting it, and goes back to the old one.

    bootslot_test.py [bios] [uefi] [uefi32]     (default: all three)

Makes an installed disk on the host out of the installer's payload
(tools/mkinstall.py) with a stand-in for the kernel that only prints its
command line (test/bootslot_kernel.S), sets boot states on it, and starts it
in QEMU. The real kernel's half is in test/update_test.py. Skips a firmware
that is not installed.
"""
import os, re, shutil, struct, subprocess, sys, tempfile, zlib

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "tools"))
import mkinstall, mkupdate, mkusb

FIRMWARE = {"bios": None,
            "uefi": ("/usr/share/OVMF/OVMF_CODE_4M.fd", "/usr/share/OVMF/OVMF_VARS_4M.fd"),
            "uefi32": ("/usr/share/OVMF/OVMF32_CODE_4M.fd", "/usr/share/OVMF/OVMF32_VARS_4M.fd")}
NONE = 0xFFFFFFFF
STATE = mkinstall.STATE_LBA * 512
fails = 0


def check(name, ok, detail=""):
    global fails
    print(("ok   " if ok else "FAIL ") + name + ("" if ok else ": " + detail))
    fails += not ok


def state(seq, good, trial, tries):
    s = struct.pack("<8sQIIII64s64s", b"BSTBOOT1", seq, good, trial, tries, 0, b"one", b"two")
    s += bytes(508 - len(s))
    return s + struct.pack("<I", zlib.crc32(s))


def make_disk(path, tmp):
    kernel = os.path.join(tmp, "kernel.elf")
    subprocess.run([os.environ.get("CC", "cc"), "-m32", "-nostdlib", "-static", "-no-pie", "-Wl,--build-id=none", "-Wl,-Ttext=0x1000000",
                    "-Wl,-z,max-page-size=4096", "-Wl,--section-start=.mb=0xfff000", "-o", kernel,
                    os.path.join(HERE, "bootslot_kernel.S")], check=True)
    pay = os.path.join(tmp, "pay")
    subprocess.run([os.path.join(HERE, "..", "tools", "mkinstall.py"), pay, "--kernel", kernel, "--limine", "build/limine-ab",
                    "--conf", "boot/limine-installed.conf", "--version", "one"], check=True, stdout=subprocess.DEVNULL)
    mkinstall.scratch_disk(path)
    with open(pay, "rb") as f, open(path, "r+b") as d:
        h = f.read(512)
        d.write(h[52:52 + 440])
        for _ in range(struct.unpack_from("<I", h, 48)[0]):
            lba, blocks = struct.unpack("<QQ", f.read(16))
            data = f.read(blocks * 4096)
            d.seek(lba * 512)
            d.write(data)
            if lba >= mkinstall.A_LBA and lba < mkinstall.B_LBA:      # the same system in slot b
                d.seek((lba - mkinstall.A_LBA + mkinstall.B_LBA) * 512)
                d.write(data)


def set_state(disk, one, two):
    with open(disk, "r+b") as d:
        for i, s in enumerate((one, two)):
            d.seek(STATE + 4096 * i)
            d.write(s)


def get_state(disk):
    """The copies that check out, as (seq, good, trial, tries), highest first."""
    out = []
    with open(disk, "rb") as d:
        for i in range(2):
            d.seek(STATE + 4096 * i)
            s = d.read(512)
            if s[:8] == b"BSTBOOT1" and zlib.crc32(s[:508]) == struct.unpack_from("<I", s, 508)[0]:
                out.append(struct.unpack_from("<QIII", s, 8))
    return sorted(out, reverse=True)


def start(disk, tmp, fw, extra=(), limit=90):
    """Starts the disk; the command line the kernel got, or None."""
    a = ["qemu-system-x86_64", "-m", "256M", "-display", "none", "-no-reboot", "-serial", "stdio", "-monitor", "none",
         "-net", "none", "-device", "isa-debug-exit,iobase=0xf4,iosize=0x04"]
    drive = f"file={disk},format=raw,if=none,id=d"
    if FIRMWARE[fw]:
        code, vars_ = FIRMWARE[fw]
        mine = os.path.join(tmp, fw + ".fd")
        if not os.path.exists(mine):
            shutil.copy(vars_, mine)
        a += ["-machine", "q35", "-drive", f"if=pflash,format=raw,readonly=on,file={code}", "-drive", f"if=pflash,format=raw,file={mine}"]
    a += ["-drive", ",".join([drive, *extra]), "-device", "virtio-blk-pci,drive=d,bootindex=1"]
    try:
        r = subprocess.run(a, stdin=subprocess.DEVNULL, capture_output=True, timeout=limit)
        out = r.stdout
    except subprocess.TimeoutExpired as e:
        out = e.stdout or b""
    text = re.sub(r"\x1b\[[0-9;?]*[A-Za-z]", "", out.decode("latin-1"))
    m = re.search(r"started <([^>]*)>", text)
    return m.group(1) if m else None, text


def run(fw, tmp):
    disk = os.path.join(tmp, fw + ".img")
    shutil.copy(os.path.join(tmp, "disk.img"), disk)

    def case(name, one, two, want, after, **kw):
        set_state(disk, one, two)
        got, text = start(disk, tmp, fw, **kw)
        now = get_state(disk)
        check(f"({fw}) {name}", got == want and now[:len(after)] == after, f"{got!r} {now} {text[-600:] if got is None else ''}")

    zero = bytes(512)
    torn = state(9, 1, NONE, 0)[:300] + bytes(212)
    case("the slot known to work starts", state(5, 1, NONE, 0), state(4, 0, NONE, 0), "slot=b", [(5, 1, NONE, 0)])
    case("a new system is tried, and the try is on the disk", state(5, 0, 1, 2), state(4, 0, NONE, 0), "slot=b", [(6, 0, 1, 1), (5, 0, 1, 2)])
    case("no tries left: the old system starts", state(5, 0, 1, 1), state(6, 0, 1, 0), "slot=a", [(6, 0, 1, 0)])
    case("a state cut off in the middle: the copy before it counts", state(8, 0, NONE, 0), torn, "slot=a", [(8, 0, NONE, 0)])
    case("no state at all: slot a starts", zero, zero, "slot=a", [])
    # The new system's kernel is not there: the loader restarts by itself
    # (-no-reboot ends QEMU), and the next start has one try less.
    with open(disk, "r+b") as d:
        d.seek(mkinstall.B_LBA * 512)
        d.write(bytes(4096))
    case("a new system that cannot be loaded: a restart, not a prompt", state(5, 0, 1, 1), zero, None, [(6, 0, 1, 0)], limit=60)
    got, _ = start(disk, tmp, fw)
    check(f"({fw}) then the old system starts", got == "slot=a", repr(got))


def main():
    want = sys.argv[1:] or list(FIRMWARE)
    mkupdate.need_tools()
    if not shutil.which("qemu-system-x86_64"):
        print("SKIP bootslot: qemu-system-x86_64 missing")
        return 0
    with tempfile.TemporaryDirectory() as tmp:
        make_disk(os.path.join(tmp, "disk.img"), tmp)
        for fw in want:
            if FIRMWARE[fw] and not os.path.exists(FIRMWARE[fw][0]):
                print(f"SKIP bootslot ({fw}): {FIRMWARE[fw][0]} missing")
                continue
            run(fw, tmp)
    print("bootslot: " + (f"{fails} FAILED" if fails else "ok"))
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
