#!/usr/bin/env python3
"""Writes the database disk for the compat suite (test/compat/db.txt):
MariaDB 10.11 of Ubuntu 24.04, with the glibc and the libraries it
links against, as a tar file (/disk/root.tar) next to a static BusyBox at
/disk/busybox. The checks unpack the root under /disk/s, chroot into it and
run the server and its client.

    dbdisk.py OUT.img --cache DIR

Every package is a .deb of Ubuntu's release pocket, pinned below by its
SHA-256 and kept in DIR (checked each time it is used), so the archive is
asked only for what the cache lacks. The Ubuntu snapshot service is the
fallback. The packages are unpacked with dpkg-deb.
"""
import hashlib, os, shutil, subprocess, sys, tarfile, urllib.request

HERE = os.path.dirname(os.path.abspath(__file__))
MIRRORS = ("https://archive.ubuntu.com/ubuntu/", "https://snapshot.ubuntu.com/ubuntu/20240425T000000Z/")
PACKAGES = (
    ("pool/main/b/busybox/busybox-static_1.36.1-6ubuntu3_amd64.deb",
     "9936a597976a42088f977bfb204b84f02615feb42bb732ff1fdb8bef5b5c13f4"),
    ("pool/main/g/glibc/libc6_2.39-0ubuntu8_amd64.deb",
     "af36c7ac770770fe3d3c10e85d6bc538e76e57570ba7db7d397fb9f654783ef3"),
    ("pool/main/g/gcc-14/libgcc-s1_14-20240412-0ubuntu1_amd64.deb",
     "a39efdcaa2245f026dc3254ce14fcff255fc430a17064632b6ba7c5da974a912"),
    ("pool/main/g/gcc-14/gcc-14-base_14-20240412-0ubuntu1_amd64.deb",
     "bc5a682c694a1ce5af50772b7c737a21e9a74f0f0edaae98e97bc9c4af583fef"),
    ("pool/universe/m/mariadb/mariadb-client-core_10.11.7-2ubuntu2_amd64.deb",
     "be7c0781af8433c319ca7ffb49991744c544e4b39de0a84ba1d8d0c657530911"),
    ("pool/main/z/zlib/zlib1g_1.3.dfsg-3.1ubuntu2_amd64.deb",
     "0b93d16d7498f092fa3070fbbad28cdbc6b3d640f1a7681b96fc37f20d1219f1"),
    ("pool/main/n/ncurses/libtinfo6_6.4+20240113-1ubuntu2_amd64.deb",
     "53e1e1753729d04cf65b05e6e58abe06e2bb76cc07eff0e1b2a638a638ca209b"),
    ("pool/main/g/gcc-14/libstdc++6_14-20240412-0ubuntu1_amd64.deb",
     "4863e880d6ee538e4734c430c5579c1ac933b88a42c25bc9980d0f148c54b21e"),
    ("pool/main/o/openssl/libssl3t64_3.0.13-0ubuntu3_amd64.deb",
     "6cde53feabd28f26586a4db2ffb9fc84e7b0598aee15b33bee907b6392a92d24"),
    ("pool/main/n/ncurses/libncurses6_6.4+20240113-1ubuntu2_amd64.deb",
     "f2b8efe3a3e2f622c5266d5a1301048306441885d2bbebc02685cb8c2d097537"),
    ("pool/main/libe/libedit/libedit2_3.1-20230828-1build1_amd64.deb",
     "3afbc8ddf835049dd4d88275b9d13680e4c4cdd59e191cbd63424152cc08e00e"),
    ("pool/main/libb/libbsd/libbsd0_0.12.1-1build1_amd64.deb",
     "8e97b7d541416512a81e7845c5f21910344c9c5c610893cf265d3298e0caad6b"),
    ("pool/main/libm/libmd/libmd0_1.1.0-2build1_amd64.deb",
     "77f8cdbf03a43656bbf6604e18bd16834fc8bf2c949d4fbdf24ac297869b667a"),
    ("pool/universe/m/mariadb/mariadb-common_10.11.7-2ubuntu2_all.deb",
     "454b97ba668f0ff7a268e419b7412ba8b44c6447b0152eeb6af5415742df4865"),
    ("pool/main/m/mysql-defaults/mysql-common_5.8+1.1.0build1_all.deb",
     "2a9ed286f4a78849bb0231b11a9ababf8c8694667caf986cd2563a6b67f939bc"),
    ("pool/universe/m/mariadb/libmariadb3_10.11.7-2ubuntu2_amd64.deb",
     "d48b626fba31317d8997ce5f6a9bda84bb018fa79fa44ef477c16de790570809"),
    ("pool/universe/m/mariadb/mariadb-server-core_10.11.7-2ubuntu2_amd64.deb",
     "2cf6703c676a6b1a25008b55ad68de9cfab3493f3e1d159c4719675817498c34"),
    ("pool/main/libu/liburing/liburing2_2.5-1build1_amd64.deb",
     "c2aef62accee92a06263c3ad4ef46132c13e409b54296c44792a20491830a7b0"),
    ("pool/main/s/systemd/libsystemd0_255.4-1ubuntu8_amd64.deb",
     "64ba97fddff491b86597e93b078e2fe3256cb80f9a113ae9d8dd1361f01b84ed"),
    ("pool/main/libz/libzstd/libzstd1_1.5.5+dfsg2-2build1_amd64.deb",
     "4dcc3ba9606a5837a55248d08162a5b426dd621f75c0eb24d86409e0d0e71d52"),
    ("pool/main/x/xz-utils/liblzma5_5.6.1+really5.4.5-1_amd64.deb",
     "28851b3997e4ba74bb3197bd58796bd3041c204c21df85fe0ddafdcaced647f0"),
    ("pool/main/l/lz4/liblz4-1_1.9.4-1build1_amd64.deb",
     "b9b69dedb126755f063396a6d3a3361066f9661f1c21cf5635cdd5ff6605796a"),
    ("pool/main/libg/libgcrypt20/libgcrypt20_1.10.3-2build1_amd64.deb",
     "ff32bae487706ba6ca646b5b72d89b935e3b8b2811d02e4ad7360cb97d90e2d0"),
    ("pool/main/libg/libgpg-error/libgpg-error0_1.47-3build2_amd64.deb",
     "81a30b5888e0af43b72bfdbdb44209b82e521eadf8848ff201542e6d258f6a1f"),
    ("pool/main/libc/libcap2/libcap2_2.66-5ubuntu2_amd64.deb",
     "a6cce0b5f149707a6359e4f03a05fb7417c5e1d3fde9e12c651e804b4c479bbb"),
    ("pool/main/p/pmdk/libpmem1_1.13.1-1.1ubuntu2_amd64.deb",
     "8f1be1cc834a98f0cf5c0950153f7f939a0c2c92095e98cd7bb40c752c545c1b"),
    ("pool/main/n/ndctl/libndctl6_77-2ubuntu2_amd64.deb",
     "4eab53588a8fa9e3192635e118c2d91bc069cde46a4a3785c77a0bb1ae001d02"),
    ("pool/main/u/util-linux/libuuid1_2.39.3-9ubuntu6_amd64.deb",
     "4ba2c3a10469d1ab8e01a9af8e39093ed43addada658c04737287c5f91a1645b"),
    ("pool/main/s/systemd/libudev1_255.4-1ubuntu8_amd64.deb",
     "0955df93006711ba7328cc919673902c75a04f57f6ad37010b0ee052996fbb08"),
    ("pool/main/k/kmod/libkmod2_31+20240202-2ubuntu7_amd64.deb",
     "43858c80a67c3a8a5a10d8e6769e7d92614d9eb19cb14e159b4311a16b9cf54b"),
    ("pool/main/n/ndctl/libdaxctl1_77-2ubuntu2_amd64.deb",
     "c6629b49c79343fb11ae404aeaa3156f051168da6c6d3d9d8d516acd94705061"),
    ("pool/main/p/pcre2/libpcre2-8-0_10.42-4ubuntu2_amd64.deb",
     "bb38c38adb4ef548f2851b5cf7f70bbdbcb27d582c17550aa053edb9e4098d84"),
    ("pool/main/n/numactl/libnuma1_2.0.18-1build1_amd64.deb",
     "508daa855e99959acaa945e6a89d218e0be6b5727fd28773580942ff37cf5805"),
    ("pool/main/libx/libxcrypt/libcrypt1_4.4.36-4build1_amd64.deb",
     "9474785cd6f398512bf8c305c3901dbb111569dccb6f5832002373c0a8ac5832"),
)


def sha256(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for b in iter(lambda: f.read(1 << 20), b""):
            h.update(b)
    return h.hexdigest()


def fetch(path, digest, cache):
    dest = os.path.join(cache, digest + ".deb")
    if os.path.exists(dest) and sha256(dest) == digest:
        return dest
    # alsadisk.py, serverdisk.py and dbdisk.py run at once under make -j and share
    # some .debs (libc6 and the like): each writes its own part file, so
    # neither renames the other's away.
    part = f"{dest}.{os.getpid()}.part"
    for mirror in MIRRORS:
        try:
            with urllib.request.urlopen(mirror + path, timeout=120) as r, open(part, "wb") as f:
                shutil.copyfileobj(r, f)
        except OSError as e:
            print(f"dbdisk: {mirror}{path}: {e}", file=sys.stderr)
            continue
        if sha256(part) == digest:
            os.replace(part, dest)
            return dest
        print(f"dbdisk: {mirror}{path}: wrong checksum", file=sys.stderr)
    if os.path.exists(part):
        os.remove(part)
    sys.exit(f"dbdisk: cannot get {path}")


def main():
    args = sys.argv[1:]
    cache = None
    if "--cache" in args:
        cache = args[args.index("--cache") + 1]
        del args[args.index("--cache"):args.index("--cache") + 2]
    out, = args
    work = os.path.join(os.path.dirname(os.path.abspath(out)), "db")
    cache = cache or work
    os.makedirs(cache, exist_ok=True)
    shutil.rmtree(work + "/root", ignore_errors=True)
    shutil.rmtree(work + "/bb", ignore_errors=True)
    os.makedirs(work + "/root")
    os.makedirs(work + "/bb")
    for path, digest in PACKAGES:
        deb = fetch(path, digest, cache)
        subprocess.check_call(["dpkg-deb", "-x", deb, work + ("/bb" if "busybox" in path else "/root")])
    # Ubuntu merges /usr: /lib and /lib64 are links into it, which the debs do not carry.
    for link, to in (("lib", "usr/lib"), ("lib64", "usr/lib64"), ("bin", "usr/bin"), ("sbin", "usr/sbin")):
        if not os.path.lexists(f"{work}/root/{link}"):
            os.symlink(to, f"{work}/root/{link}")
    for d in ("dev", "proc", "tmp", "etc", "run", "var/lib/mysql"):
        os.makedirs(f"{work}/root/{d}", exist_ok=True)
    root = work + "/root.tar"
    with tarfile.open(root, "w", format=tarfile.PAX_FORMAT) as t:
        t.add(work + "/root", arcname=".")
    env = dict(os.environ, MKDISK_FREE_MB="100")   # room for the unpacked root
    os.execve(sys.executable, [sys.executable, os.path.join(HERE, "mkdisk.py"), out,
                               f"busybox={work}/bb/usr/bin/busybox", f"root.tar={root}"], env)


if __name__ == "__main__":
    main()
