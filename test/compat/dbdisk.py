#!/usr/bin/env python3
"""Writes the database disk for the compat suite (test/compat/db.txt):
MariaDB 10.11 and PostgreSQL 16 of Ubuntu 24.04, with the glibc and the libraries it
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
    ("pool/main/p/postgresql-16/libpq5_16.2-1ubuntu4_amd64.deb",
     "1e0fc42cdf4de9323e454a7bb3ccdf3efc087784b396a094da92d79ba3a707d5"),
    ("pool/main/o/openldap/libldap2_2.6.7+dfsg-1~exp1ubuntu8_amd64.deb",
     "35294f2750d3601b3f134eb90500e4b542b0f60c7f411e0b024bd00018c80c24"),
    ("pool/main/c/cyrus-sasl2/libsasl2-2_2.1.28+dfsg1-5ubuntu3_amd64.deb",
     "9a5b0cf88b19de419e585b91b3837c4d7621df229f78a0a58935761866ca1f4d"),
    ("pool/main/c/cyrus-sasl2/libsasl2-modules-db_2.1.28+dfsg1-5ubuntu3_amd64.deb",
     "490d4c86d1212021ed3ff3ce0146cfb902ac4c98db9907c0da7c8a9b4bf3a93c"),
    ("pool/main/d/db5.3/libdb5.3t64_5.3.28+dfsg2-7_amd64.deb",
     "a78a25c8fad8fdd0b7bc6b297da5d5685579be1e57732aa47870830e4a13161e"),
    ("pool/main/g/gnutls28/libgnutls30t64_3.8.3-1.1ubuntu3_amd64.deb",
     "fdaa2c2fd34d7ac4ebd7d62e5b5d94c3cf9322b1fa1760d70b8e86425e9f6c36"),
    ("pool/main/libu/libunistring/libunistring5_1.1-2build1_amd64.deb",
     "78acc4c141a499e0c1e4cc47ca8e9082996f3972662c4d92337669ecc9b0a519"),
    ("pool/main/libt/libtasn1-6/libtasn1-6_4.19.0-3build1_amd64.deb",
     "e30d8b4b7769966185b5acb40ac81205467022c96d7b1688bf06a3eaded2b98c"),
    ("pool/main/p/p11-kit/libp11-kit0_0.25.3-4ubuntu2_amd64.deb",
     "2496ec055ee1660b8733e267fa0aa27068869548bc7a898773607024f2df50c3"),
    ("pool/main/libf/libffi/libffi8_3.4.6-1build1_amd64.deb",
     "637e6a7744de08cd331a41f4efd0d24e6ea9064843dea9d1c6ca87bdb5f038a2"),
    ("pool/main/n/nettle/libnettle8t64_3.9.1-2.2build1_amd64.deb",
     "4cac2064e2984c4bc5a31659d4f00c7efe0c4b691559d536dd726c05d3632a57"),
    ("pool/main/libi/libidn2/libidn2-0_2.3.7-2build1_amd64.deb",
     "f1be32391a2fabf06c27618a2000ae8f9a26c30fad1b482a007049ae8156d19c"),
    ("pool/main/n/nettle/libhogweed6t64_3.9.1-2.2build1_amd64.deb",
     "594a82d7b70ecff393753ee0ab6611b0b18226c4f922d27ccb3f66caeae3d5d1"),
    ("pool/main/g/gmp/libgmp10_6.3.0+dfsg-2ubuntu6_amd64.deb",
     "649a5ee5f74f0aa1e1b9c4f169eabbae56a79aa5aac51ef733eb9e18700bd8fc"),
    ("pool/main/k/krb5/libgssapi-krb5-2_1.20.1-6ubuntu2_amd64.deb",
     "0e22fb29a907ef6deeb56543bcbf9f736500cb37da2e3a6257c1bedf7c0783db"),
    ("pool/main/k/krb5/libkrb5support0_1.20.1-6ubuntu2_amd64.deb",
     "5a6aa4d7f11ccad8f4bdfbce5e718827875d9440b1fb3d40c82dff0d9edb6e9b"),
    ("pool/main/k/krb5/libk5crypto3_1.20.1-6ubuntu2_amd64.deb",
     "212318ab9c98e151cfd331b9310827d43316dcf33e1e0e8d3d9fc2b3fbd88cfb"),
    ("pool/main/e/e2fsprogs/libcom-err2_1.47.0-2.4~exp1ubuntu4_amd64.deb",
     "c95d59cad331f88ddffa3a85f1119bac98dd956916af642c60dd66a485ee97df"),
    ("pool/main/k/krb5/libkrb5-3_1.20.1-6ubuntu2_amd64.deb",
     "10ab284396a94349aa319c7c0a59cc747c5d75ba8b81e0ffcbdae96d8d8a2a78"),
    ("pool/main/k/keyutils/libkeyutils1_1.6.3-3build1_amd64.deb",
     "0679f198b0128179e46cdf956fb2022c23c758664c00bc8efa0382d509683a8a"),
    ("pool/main/p/postgresql-16/postgresql-client-16_16.2-1ubuntu4_amd64.deb",
     "d9f308ba17d9ac027d3a44fd07e5464e3d69407fb609a7d3ecd6e81937e5282d"),
    ("pool/main/r/readline/libreadline8t64_8.2-4build1_amd64.deb",
     "563977a16df03b611f5239cc1e9a0426e86479fcc616b5c9e200ea32063119e5"),
    ("pool/main/r/readline/readline-common_8.2-4build1_all.deb",
     "879bfd7f8a9bc4c0f7cdc777cdd8bc6de5f8c4a2ac80c060322a1b22f13504bb"),
    ("pool/main/s/sensible-utils/sensible-utils_0.0.22_all.deb",
     "410c29ff82c6916d14e235b511287e67a45cb78d509b19aab48608acdc941254"),
    ("pool/main/p/postgresql-16/postgresql-16_16.2-1ubuntu4_amd64.deb",
     "7f25383e8f39ca99f4886b7b2cbb31c62534ac924e3a61da3f0e8e6456091e69"),
    ("pool/main/libx/libxslt/libxslt1.1_1.1.39-0exp1build1_amd64.deb",
     "152684a8e830291d02999bbc7f35b807d365e4aa52ff921db625bb6b04c3b229"),
    ("pool/main/libx/libxml2/libxml2_2.9.14+dfsg-1.3ubuntu3_amd64.deb",
     "8c4efd7abe155df3cf0f9b64d659f2d866215785f8e8c44234fbb341d58cc967"),
    ("pool/main/i/icu/libicu74_74.2-1ubuntu3_amd64.deb",
     "d29c97a21a3e3254731cfac186e4d4e611e5e67d2c9a0430f6acfbd9acaefa2e"),
    ("pool/main/libs/libselinux/libselinux1_3.5-2ubuntu2_amd64.deb",
     "c0fe6dfac61d458f3e65c4a2bf6a920030a97d2429e33d0b405a8c4a63ef2864"),
    ("pool/main/p/pam/libpam0g_1.5.3-5ubuntu5_amd64.deb",
     "4f82423cce72fb29c6a52d86cd060bed427fb393b86a45e1b404a1785e5c4ae2"),
    ("pool/main/a/audit/libaudit1_3.1.2-2.1build1_amd64.deb",
     "ab7708324073d0978b3355e0bc265192c57711e81847d01458c305332ea7f98e"),
    ("pool/main/libc/libcap-ng/libcap-ng0_0.8.4-2build2_amd64.deb",
     "cf1e9437ac7ddf6539dbe87b68858cbdef84d78c6aac243ab3b6e564a52ed930"),
    ("pool/main/a/audit/libaudit-common_3.1.2-2.1build1_all.deb",
     "f2dd99597b416cff8cefeb350c1e4eb7e15fc6f7a57cd37f4a4c11f4a8049a92"),
)

from ubuntu_arm64 import for_arch
PACKAGES, MIRRORS = for_arch(PACKAGES, MIRRORS)   # COMPAT_ARCH=aarch64: the arm64 builds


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
    # arm64: the program interpreter is /lib/ld-linux-aarch64.so.1, and /lib is a
    # real directory there (systemd's files), so the link is made by hand.
    if os.environ.get("COMPAT_ARCH") == "aarch64" and not os.path.lexists(f"{work}/root/lib/ld-linux-aarch64.so.1"):
        os.symlink("../usr/lib/ld-linux-aarch64.so.1", f"{work}/root/lib/ld-linux-aarch64.so.1")
    for d in ("dev", "proc", "tmp", "etc", "run", "var/lib/mysql"):
        os.makedirs(f"{work}/root/{d}", exist_ok=True)
    root = work + "/root.tar"
    with tarfile.open(root, "w", format=tarfile.PAX_FORMAT) as t:
        t.add(work + "/root", arcname=".")
    env = dict(os.environ, MKDISK_FREE_MB="450")   # room for the unpacked root
    os.execve(sys.executable, [sys.executable, os.path.join(HERE, "mkdisk.py"), out,
                               f"busybox={work}/bb/usr/bin/busybox", f"root.tar={root}"], env)


if __name__ == "__main__":
    main()
