#!/usr/bin/env python3
"""The arm64 counterpart of the Ubuntu .deb lists of dbdisk.py and serverdisk.py.

    from ubuntu_arm64 import for_arch
    packages, mirrors = for_arch(PACKAGES, MIRRORS)

With COMPAT_ARCH=aarch64 each `_amd64.deb` becomes the same version's
`_arm64.deb` from ports.ubuntu.com, checked against the SHA-256 pinned in
ubuntu-arm64.txt (architecture-independent `_all.deb` files keep theirs).
`ubuntu_arm64.py --update dbdisk serverdisk` rewrites the pins from the
archive's Packages indexes (the releases are frozen, so they do not change).
"""
import gzip, importlib.util, os, re, sys, urllib.request

HERE = os.path.dirname(os.path.abspath(__file__))
PINS = os.path.join(HERE, "ubuntu-arm64.txt")
PORTS = ("https://ports.ubuntu.com/ubuntu-ports/",)


def for_arch(packages, mirrors):
    if os.environ.get("COMPAT_ARCH", "x86_64") != "aarch64":
        return packages, mirrors
    pins = dict(l.split() for l in open(PINS) if l.strip() and not l.startswith("#"))
    return tuple((p.replace("_amd64.deb", "_arm64.deb"), d if p.endswith("_all.deb") else pins[p.replace("_amd64.deb", "_arm64.deb")]) for p, d in packages), PORTS


def update(names):
    idx = {}
    for comp in ("main", "universe"):
        url = f"{PORTS[0]}dists/noble/{comp}/binary-arm64/Packages.gz"
        text = gzip.decompress(urllib.request.urlopen(url, timeout=120).read()).decode()
        for blk in text.split("\n\n"):
            d = dict(re.findall(r"^(\S+): (.*)$", blk, re.M))
            if "Filename" in d:
                idx[d["Filename"]] = d["SHA256"]
    out = {}
    for n in names:
        spec = importlib.util.spec_from_file_location(n, os.path.join(HERE, n + ".py"))
        m = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(m)
        for path, _ in m.PACKAGES:
            if not path.endswith("_all.deb"):
                p = path.replace("_amd64.deb", "_arm64.deb")
                out[p] = idx[p]
    with open(PINS, "w") as f:
        f.write("# SHA-256 of the arm64 .debs the compat disks use (ubuntu_arm64.py --update).\n")
        f.write("".join(f"{p} {d}\n" for p, d in sorted(out.items())))


if __name__ == "__main__":
    if sys.argv[1:2] == ["--update"]:
        update(sys.argv[2:])
