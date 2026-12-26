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
import os, re, shutil, subprocess, sys, tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
import instdisk
from instdisk import NONE, mkinstall, mkupdate, set_state, state

FIRMWARE = {"bios": None,
            "uefi": ("/usr/share/OVMF/OVMF_CODE_4M.fd", "/usr/share/OVMF/OVMF_VARS_4M.fd"),
            "uefi32": ("/usr/share/OVMF/OVMF32_CODE_4M.fd", "/usr/share/OVMF/OVMF32_VARS_4M.fd")}
fails = 0


def check(name, ok, detail=""):
    global fails
    print(("ok   " if ok else "FAIL ") + name + ("" if ok else ": " + detail))
    fails += not ok


def make_disk(path, tmp):
    kernel = os.path.join(tmp, "kernel.elf")
    subprocess.run([os.environ.get("CC", "cc"), "-m32", "-nostdlib", "-static", "-no-pie", "-Wl,--build-id=none", "-Wl,-Ttext=0x1000000",
                    "-Wl,-z,max-page-size=4096", "-Wl,--section-start=.mb=0xfff000", "-o", kernel,
                    os.path.join(HERE, "bootslot_kernel.S")], check=True)
    pay = os.path.join(tmp, "pay")
    subprocess.run([os.path.join(HERE, "..", "tools", "mkinstall.py"), pay, "--kernel", kernel, "--limine", "build/limine-ab",
                    "--conf", "boot/limine-installed.conf", "--version", "one"], check=True, stdout=subprocess.DEVNULL)
    instdisk.make(path, pay, both=True)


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
        now = [c[:4] for c in instdisk.states(disk)]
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
