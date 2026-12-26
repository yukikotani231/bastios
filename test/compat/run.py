#!/usr/bin/env python3
"""The Linux compatibility suite: how much ordinary Linux userland BastiOS runs.

    run.py --kernel build/bastios.elf --disk build/compat/disk.img \\
           --out build/compat PROGRAM...

Boots the kernel in QEMU with a disk holding the suite's programs (static
musl C programs from test/compat/progs, and a BusyBox with a broad set of
applets), starts the kernel's built-in ash, and runs:

  * each PROGRAM as /disk/PROGRAM. A program runs a list of checks and
    prints "@@ NAME", then "ok NAME" or "FAIL NAME: why" for each
    (progs/compat.h);
  * each case in applets.txt, a one-line shell command whose output must
    match exactly;
  * each case in tty.txt: a program driven by keystrokes on the console
    (an editor, a REPL), then a shell command whose output must match.

Commands may name HOSTURL (or HOSTADDR, its address and port, or HOSTPORT,
the port alone): a web server this script runs on the host machine
(WebServer), which the guest reaches through QEMU's user network
(http://10.0.2.2:PORT). HOSTSURL is the same files over HTTPS, with a
certificate made for the run by `openssl` (empty without it).

ssh.txt runs only in the guest. QEMU forwards a port on the host to the
guest's port 22 (SSHPORT); a command starting with "@host " runs on this
machine instead, from the repository, so a client here can log in to the
server the guest started.

The kernel prints "[pid N: Linux system call X not implemented]" for each
call it does not know. Those notes are charged to the check or case that
was running, which gives the list of missing system calls ranked by how
many checks each one shows up in.

A program that hangs is interrupted with Ctrl-C (or the machine rebooted)
and run again with COMPAT_SKIP set past the check that hung, so one hang
costs one check, not the rest of the program.

Writes OUT/report.md (tables), OUT/results.json, and prints the summary.
Exits 1 only if a check listed in test/compat/baseline.txt (checks that
passed when the list was last updated) no longer passes: the suite is a
measurement, so failing checks are expected, but it must not go backwards.
--update-baseline rewrites that list from this run.

--host runs the same programs and cases on this machine instead (from a
scratch directory), to check that the expectations are right for Linux.
"""
import argparse, codecs, concurrent.futures, fcntl, functools, hashlib, http.server, io, json, os, pty, re, select, shutil, signal, socket, ssl, struct, subprocess, sys, tarfile, tempfile, termios, threading, time

HERE = os.path.dirname(os.path.abspath(__file__))
PROMPT = b"\n# "
BB = "/disk/busybox"

NOTE = re.compile(r"\[pid \d+: Linux system call (\d+) not implemented\]")
# What the kernel says on the console when a program faults and is killed: it
# is not the output of the command a case runs.
KILLNOTE = re.compile(r"\[pid \d+ \(.*\): .*killed\]$|\[fault diag: ")


def disk_copy(src, dst):
    """Copies a disk image, leaving its runs of zeros as holes: mkdisk.py
    writes the free space as a hole, and the runner's disk does not hold
    every lane's copy of every image written out in full."""
    zero = bytes(1 << 20)
    with open(src, "rb") as f, open(dst, "wb") as g:
        while True:
            chunk = f.read(1 << 20)
            if not chunk:
                break
            if chunk == zero[:len(chunk)]:
                g.seek(len(chunk), os.SEEK_CUR)
            else:
                g.write(chunk)
        g.truncate()


def clip(text, head=300, tail=450):
    """The start and the end of a failing check's output: the start says what
    went wrong first, the end says how it finished."""
    if len(text) <= head + tail:
        return text
    return text[:head] + " ... " + text[-tail:]


def syscall_names():
    names = {}
    for line in open(os.path.join(HERE, "syscalls.txt")):
        if line.startswith("#"):
            continue
        toks = line.split()
        for i in range(0, len(toks), 2):
            names[int(toks[i])] = toks[i + 1]
    return names


# Cases that need longer than their lane's timeout say so with a line
# "# timeout SECONDS" between their name and their command.
SLOW = {}


def load_applets(path):
    """The cases in applets.txt: (name, command, expected lines)."""
    cases, cur = [], None
    for raw in open(path):
        line = raw.rstrip("\n")
        if line.startswith("== "):
            cur = [line[3:].strip(), None, []]
            cases.append(cur)
        elif cur is not None and cur[1] is None and line.startswith("# timeout "):
            SLOW[cur[0]] = int(line[len("# timeout "):])
        elif cur is None or (cur[1] is None and (line.startswith("#") or not line.strip())):
            continue
        elif cur[1] is None and line.startswith("$ "):
            cur[1] = line[2:]
        elif cur[1] is not None:
            cur[2].append(line)
    out = []
    for name, cmd, exp in cases:
        while exp and not exp[-1].strip():
            exp.pop()
        out.append((name, cmd, exp))
    return out


def load_tty(path):
    """The cases in tty.txt: (name, program, keystrokes, check, expected lines).

        == NAME
        $ PROGRAM        (one line, run by ash in /, in the foreground)
        > KEYS           (typed once the program has drawn something; one
                          line each, with Python's escapes: \\r, \\x1b)
        $ CHECK          (one line, run once the program is back at the shell)
        expected output of CHECK, line by line
    """
    cases, cur = [], None
    for raw in open(path):
        line = raw.rstrip("\n")
        if line.startswith("== "):
            cur = {"name": line[3:].strip(), "prog": None, "keys": [], "check": None, "exp": []}
            cases.append(cur)
        elif cur is None or (cur["check"] is None and (line.startswith("#") or not line.strip())):
            continue
        elif cur["prog"] is None and line.startswith("$ "):
            cur["prog"] = line[2:]
        elif cur["check"] is None and line.startswith("> "):
            cur["keys"].append(codecs.decode(line[2:], "unicode_escape").encode("latin-1"))
        elif cur["check"] is None and line.startswith("$ "):
            cur["check"] = line[2:]
        elif cur["check"] is not None:
            cur["exp"].append(line)
    for c in cases:
        while c["exp"] and not c["exp"][-1].strip():
            c["exp"].pop()
    return [(c["name"], c["prog"], c["keys"], c["check"], c["exp"]) for c in cases]


def add_aports(www, tcc_src=None):
    """The abuild cases' files in the web root: /aports.tar, the APKBUILDs
    and sources of test/compat/aports (every directory but the *-src ones),
    /libgreet-1.2.tar.gz, libgreet's source (the APKBUILD fetches it over
    HTTP), and /tinycc-0.9.28.tar.gz, the tcc checkout in tcc_src."""
    base = os.path.join(HERE, "aports")
    with tarfile.open(os.path.join(www, "aports.tar"), "w") as t:
        for d in sorted(os.listdir(base)):
            if not d.endswith("-src"):
                t.add(os.path.join(base, d), arcname=d, filter=lambda i: setattr(i, "uid", 0) or setattr(i, "gid", 0) or i)
    with tarfile.open(os.path.join(www, "libgreet-1.2.tar.gz"), "w:gz") as t:
        t.add(os.path.join(base, "libgreet-src"), arcname="libgreet-1.2", filter=lambda i: setattr(i, "uid", 0) or setattr(i, "gid", 0) or i)
    if tcc_src:
        subprocess.run(["git", "-C", tcc_src, "archive", "--format=tar.gz", "--prefix=tinycc-0.9.28/",
                        "-o", os.path.join(www, "tinycc-0.9.28.tar.gz"), "HEAD"], check=True)


class WebServer:
    """A web server on the host, for HOSTURL: /hello.txt, a line,
    /mib.bin, 1 MiB whose md5 is 85bfb9943e6f0cb09f0f52679e9eac2b, and
    /repo.git, a git repository for the dumb HTTP protocol, and
    /lsp-server.lua, /lsp-client.lua, /lsp-real-client.lua, /lsp-pylsp-client.lua, /lsp-gopls-client.lua, /lsp-ts-client.lua, /lsp-json-client.lua, /lsp-bash-client.lua, /lsp-yaml-client.lua, /lsp-termdebug.lua and /lsp-JdtlsClient.java, the files of the Neovim LSP, debugger and jdtls cases."""

    def __init__(self, tcc_src=None):
        self.dir = tempfile.mkdtemp(prefix="compat-www-")
        with open(os.path.join(self.dir, "hello.txt"), "w") as f:
            f.write("hello from the host\n")
        with open(os.path.join(self.dir, "mib.bin"), "wb") as f:
            f.write(bytes((i * 7 + i // 256) % 256 for i in range(1 << 20)))
        # A repository for git's dumb HTTP protocol: /repo.git, two commits
        # on main, "two" and "one" in `git log`; it is also a Neovim plugin
        # (plugin/hello.lua sets vim.g.hello_plugin to the file's content).
        if shutil.which("git"):
            work = os.path.join(self.dir, "work")
            git = ["git", "-c", "user.name=t", "-c", "user.email=t@t", "-c", "init.defaultBranch=main"]
            os.makedirs(work)
            for n, msg in (("one", "one"), ("two", "two")):
                with open(os.path.join(work, "f"), "w") as f:
                    f.write(n + "\n")
                if n == "one":
                    subprocess.run(git + ["init", "-q"], cwd=work, capture_output=True)
                os.makedirs(os.path.join(work, "plugin"), exist_ok=True)
                with open(os.path.join(work, "plugin", "hello.lua"), "w") as f:
                    f.write('vim.g.hello_plugin = "%s"\n' % n)
                subprocess.run(git + ["add", "f", "plugin"], cwd=work, capture_output=True)
                subprocess.run(git + ["commit", "-q", "-m", msg], cwd=work, capture_output=True)
            bare = os.path.join(self.dir, "repo.git")
            subprocess.run(git + ["clone", "-q", "--bare", work, bare], capture_output=True)
            subprocess.run(git + ["update-server-info"], cwd=bare, capture_output=True)
            shutil.rmtree(work)
        for name in ("server.lua", "client.lua", "real-client.lua", "pylsp-client.lua", "gopls-client.lua", "ts-client.lua", "json-client.lua", "bash-client.lua", "yaml-client.lua", "termdebug.lua", "JdtlsClient.java"):
            shutil.copy(os.path.join(os.path.dirname(os.path.abspath(__file__)), "lsp", name),
                        os.path.join(self.dir, "lsp-" + name))
        add_aports(self.dir, tcc_src)
        handler = functools.partial(Quiet, directory=self.dir)
        self.httpd = http.server.ThreadingHTTPServer(("127.0.0.1", 0), handler)
        self.port = self.httpd.server_address[1]
        threading.Thread(target=self.httpd.serve_forever, daemon=True).start()
        # The same files over TLS, with a throwaway self-signed certificate.
        self.https, self.sport = None, 0
        cert, key = os.path.join(self.dir, "cert.pem"), os.path.join(self.dir, "key.pem")
        if shutil.which("openssl") and subprocess.run(
                ["openssl", "req", "-x509", "-newkey", "ec", "-pkeyopt", "ec_paramgen_curve:P-256",
                 "-nodes", "-days", "1", "-subj", "/CN=compat.test", "-keyout", key, "-out", cert],
                capture_output=True).returncode == 0:
            ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
            ctx.load_cert_chain(cert, key)
            os.unlink(key)
            self.https = http.server.ThreadingHTTPServer(("127.0.0.1", 0), handler)
            self.https.socket = ctx.wrap_socket(self.https.socket, server_side=True)
            self.sport = self.https.server_address[1]
            threading.Thread(target=self.https.serve_forever, daemon=True).start()

    def add_registry(self, layer_list):
        """A registry for tools/ocipull.sh: /v2/library/alpine, an image index
        whose image for the guest's processor (linux/amd64, or linux/arm64 on AArch64) is the layers named by the JSON file layer_list
        (files sha256-HEX.tar.gz beside it, the cache alpinedisk.py keeps) and a
        layer of ours on top that hides /etc/motd and adds /etc/ocilayer; its
        config gives the process and the environment. /v2/secure/alpine is the
        same behind a token (/token)."""
        cache = os.path.dirname(os.path.abspath(layer_list))
        base = os.path.join(self.dir, "v2", "library", "alpine")
        os.makedirs(os.path.join(base, "blobs"))
        os.makedirs(os.path.join(base, "manifests"))

        def blob(data=None, link=None):
            if link:
                d = link.split("sha256-")[1].split(".")[0]
                os.symlink(os.path.join(cache, link), os.path.join(base, "blobs", "sha256:" + d))
                return "sha256:" + d, os.path.getsize(os.path.join(cache, link))
            d = hashlib.sha256(data).hexdigest()
            with open(os.path.join(base, "blobs", "sha256:" + d), "wb") as f:
                f.write(data)
            return "sha256:" + d, len(data)

        layers = []
        for name in json.load(open(layer_list)):
            d, n = blob(link=name)
            layers.append({"mediaType": "application/vnd.oci.image.layer.v1.tar+gzip", "digest": d, "size": n})
        raw = io.BytesIO()
        with tarfile.open(fileobj=raw, mode="w:gz") as t:
            for name, body in (("etc/.wh.motd", b""), ("etc/ocilayer", b"two\n")):
                ti = tarfile.TarInfo(name)
                ti.size = len(body)
                ti.mode = 0o644
                t.addfile(ti, io.BytesIO(body))
        d, n = blob(raw.getvalue())
        layers.append({"mediaType": "application/vnd.oci.image.layer.v1.tar+gzip", "digest": d, "size": n})
        goarch, other = ("arm64", "amd64") if ARCH == "aarch64" else ("amd64", "arm64")
        config = {"architecture": goarch, "os": "linux",
                  "config": {"Env": ["FOO=bar", "PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin"],
                             "Entrypoint": ["/bin/sh", "-c"],
                             "Cmd": ["echo from-image $FOO; id -u; hostname; test -e /etc/motd || cat /etc/ocilayer"],
                             "WorkingDir": "/etc"},
                  "rootfs": {"type": "layers", "diff_ids": []}}
        cd, cn = blob(json.dumps(config).encode())
        manifest = json.dumps({"schemaVersion": 2, "mediaType": "application/vnd.oci.image.manifest.v1+json",
                               "config": {"mediaType": "application/vnd.oci.image.config.v1+json", "digest": cd, "size": cn},
                               "layers": layers}).encode()
        md = "sha256:" + hashlib.sha256(manifest).hexdigest()
        with open(os.path.join(base, "manifests", md), "wb") as f:
            f.write(manifest)
        index = {"schemaVersion": 2, "mediaType": "application/vnd.oci.image.index.v1+json", "manifests": [
            {"mediaType": "application/vnd.oci.image.manifest.v1+json", "digest": "sha256:" + "0" * 64, "size": 1,
             "platform": {"architecture": other, "os": "linux"}},
            {"mediaType": "application/vnd.oci.image.manifest.v1+json", "digest": md, "size": len(manifest),
             "platform": {"architecture": goarch, "os": "linux"}}]}
        for ref in ("latest", "3.24"):
            with open(os.path.join(base, "manifests", ref), "w") as f:
                json.dump(index, f)

    def shutdown(self):
        self.httpd.shutdown()
        if self.https:
            self.https.shutdown()
        shutil.rmtree(self.dir, ignore_errors=True)


class Quiet(http.server.SimpleHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def do_GET(self):
        # The registry's token (WebServer.add_registry): /v2/secure/ wants one.
        if self.path.startswith("/token"):
            body = b'{"token":"compat-token"}'
            self.send_response(200)
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)
            return
        if self.path.startswith("/v2/secure/"):
            if self.headers.get("Authorization") != "Bearer compat-token":
                self.send_response(401)
                self.send_header("WWW-Authenticate", f'Bearer realm="http://{self.headers["Host"]}/token",service="compat"')
                self.send_header("Content-Length", "0")
                self.end_headers()
                return
            self.path = "/v2/library/" + self.path[len("/v2/secure/"):]
        super().do_GET()


def with_bb(cmd, bb):
    return re.sub(r"\bbb\b", bb, cmd)


# ---------------------------------------------------------------- the guest

# The programs of apps.txt the AArch64 suite builds (arch/aarch64/Makefile).
AARCH64_APPS = ("lua", "qjs", "sqlite3", "ash", "wget", "nc", "httpd", "netns", "micropython", "python", "git", "ripgrep", "perl")
# The tty.txt cases left out on AArch64 (none now).
AARCH64_TTY_SKIP = ()


class Guest:
    def __init__(self, kernel, disk, log, web=None, idle=False, arch="x86_64", mem="256M", sound=False):
        # idle: QEMU runs under SCHED_IDLE, on CPU time no other process wants.
        self.kernel, self.disk, self.log, self.idle, self.arch, self.mem = kernel, disk, log, idle, arch, mem
        self.q = None
        self.sound = sound              # an HD Audio card whose output is discarded and whose input is silent
        self.hosturl = f"http://10.0.2.2:{web.port}" if web else ""
        self.hostaddr = f"10.0.2.2 {web.port}" if web else ""
        self.hostport = f"{web.port}" if web else ""
        self.hostsurl = f"https://10.0.2.2:{web.sport}" if web and web.sport else ""
        self.pick_sshport()

    def pick_sshport(self):
        s = socket.socket()
        s.bind(("127.0.0.1", 0))
        self.sshport = str(s.getsockname()[1])
        s.close()

    def boot(self):
        # The SSH port is free when it is picked, but the guests of other
        # lanes start meanwhile and may take it first: QEMU then refuses to
        # start ("Could not set up host forwarding rule"). Another port is
        # tried, three times at most.
        for _ in range(3):
            self.start()
            if self.read_until(b"bastios> ", 0, 60) or b"Could not set up host forwarding rule" not in self.out:
                break
            self.pick_sshport()
        if b"bastios> " not in self.out:
            tail = self.out[-1500:].decode(errors="replace")
            raise SystemExit("compat: the kernel did not reach its shell prompt; its last output:\n" + tail)
        mark = len(self.out)
        self.send(b"ash\r")
        if not self.read_until(PROMPT, mark, 30):
            raise SystemExit("compat: ash did not start")

    def start(self):
        self.stop()
        self.out = b""
        if self.arch == "aarch64":
            # The kernel powers off through PSCI (no debug-exit device).
            cmd = ["qemu-system-aarch64", "-M", "virt,gic-version=3", "-cpu", os.environ.get("COMPAT_CPU", "cortex-a72"), "-kernel", self.kernel,
                   "-m", self.mem, "-smp", "2", "-nographic", "-no-reboot", "-serial", "stdio", "-monitor", "none",
                   "-drive", f"file={self.disk},format=raw,if=none,id=vd", "-device", "virtio-blk-device,drive=vd",
                   "-netdev", f"user,id=n0,hostfwd=tcp:127.0.0.1:{self.sshport}-:22", "-device", "virtio-net-device,netdev=n0"]
        else:
            # qemu64 plus the x86-64-v2 instruction set (SSSE3, SSE4, POPCNT): what
            # most distributions build their programs for (the Alpaquita gdb, say).
            # And XSAVE with AVX: the kernel keeps the upper halves of the YMM
            # registers (t_avx). Nothing past that (no AVX2, no AVX-512).
            cmd = ["qemu-system-x86_64", "-cpu", os.environ.get("COMPAT_X86_CPU", "SandyBridge"),
                   "-kernel", self.kernel, "-m", self.mem, "-smp", "2",
                   "-display", "none", "-no-reboot", "-device", "isa-debug-exit,iobase=0xf4,iosize=0x04",
                   "-serial", "stdio", "-monitor", "none",
                   "-drive", f"file={self.disk},format=raw,if=none,id=vd", "-device", "virtio-blk-pci,drive=vd",
                   "-netdev", f"user,id=n0,hostfwd=tcp:127.0.0.1:{self.sshport}-:22", "-device", "virtio-net-pci,netdev=n0"]
            if self.sound:
                cmd += ["-audiodev", "none,id=snd0", "-device", "intel-hda", "-device", "hda-duplex,audiodev=snd0"]
        self.q = subprocess.Popen(
            cmd,
            stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
            preexec_fn=(lambda: os.sched_setscheduler(0, os.SCHED_IDLE, os.sched_param(0))) if self.idle else None)

    def stop(self):
        if self.q:
            self.q.kill()
            self.q.wait()
            self.log.write(self.out)
            self.q = None

    def send(self, data):
        self.q.stdin.write(data)
        self.q.stdin.flush()

    def read_until(self, marker, start, timeout):
        deadline = time.time() + timeout
        while marker not in self.out[start:]:
            left = deadline - time.time()
            if left <= 0:
                return False
            r, _, _ = select.select([self.q.stdout], [], [], left)
            if not r:
                return False
            chunk = self.q.stdout.read1(65536)
            if not chunk:
                return False
            self.out += chunk
        return True

    def settle(self, quiet, limit):
        """Waits until the console has been silent for `quiet` seconds (at most
        `limit`), so that a program busy with one line of keys (a :make, a
        slow start on an emulated processor) has finished before the next."""
        end = time.time() + limit
        seen, since = len(self.out), time.time()
        while time.time() < end and time.time() - since < quiet:
            self.read_until(b"\x00never", len(self.out), 0.1)
            if len(self.out) != seen:
                seen, since = len(self.out), time.time()

    def keys(self, prog, keys, timeout):
        """Starts prog and types keys at it once it has drawn something.
        Returns whether it got back to the shell prompt."""
        self.hang_tail = b""
        self.hang_disk = 0
        mark = len(self.out)
        # The marker shows the shell is back: a full-screen program's last
        # output can run into the prompt.
        cmd = prog.encode() + b"; echo @@back\r"
        self.send(cmd)
        # Its command line echoes; then wait for the program's own output, so
        # the keys reach it after it has set up the terminal.
        if not self.read_until(b"\n", mark, 10):
            return False
        echoed = len(self.out)
        deadline = time.time() + 30
        while len(self.out) == echoed and time.time() < deadline:
            self.read_until(b"\x00never", echoed, 0.2)
        time.sleep(0.5)
        typed = len(self.out)
        for k in keys:
            shown = bytes(self.out[echoed:])
            if k != b"\x03" and (b">>> " in shown or b"Ctrl-D to exit" in shown):
                # Keys for a REPL go to its prompt: a program still busy has
                # the terminal in cooked mode, and its switch back to raw
                # (tcsetattr with TCSAFLUSH, here as on Linux) drops what was
                # typed before.
                end = time.time() + 60
                while time.time() < end:
                    tail = bytes(self.out).rstrip(b" ")
                    if tail.endswith(b">>>") or tail.endswith(b"..."):
                        break
                    self.read_until(b"\x00never", len(self.out), 0.2)
            self.send(k)
            typed = len(self.out)
            time.sleep(0.4)
            self.settle(1.0, 15)
        # Back at the shell: the marker and a prompt, or a prompt on a line
        # of its own if a Ctrl-C the program took also cut the shell's list
        # short (as ash does on Linux).
        end = time.time() + timeout
        done = False
        while not done and time.time() < end:
            at = self.out.find(b"@@back\r\n", echoed)
            done = (at >= 0 and PROMPT in self.out[at:]) or self.out[typed:].endswith(b"\r\n# ")
            if not done:
                self.read_until(b"\x00never", len(self.out), 0.2)
        if not done:
            # What the screen showed last, for the report of a hang.
            self.hang_tail = bytes(self.out[-600:])
            self.hang_disk = self.out.count(b"[disk:")
            self.send(b"\x03")
            if not self.read_until(PROMPT, len(self.out), 10):
                self.boot()
        return done

    def run(self, line, timeout):
        """Runs a shell line ending in `echo @@end $?`. Returns (text, status),
        status None if it never finished (the guest is then made usable
        again, by Ctrl-C or a reboot)."""
        mark = len(self.out)
        self.send(line.encode() + b"\r")
        done = self.read_until(b"\n@@end ", mark, timeout)
        if done:
            # The prompt that follows the end mark, not a "# " line of the
            # program's own output before it: the status digits come with it.
            done = self.read_until(PROMPT, mark + self.out[mark:].index(b"\n@@end "), 10)
        text = self.out[mark:].decode(errors="replace").replace("\r", "")
        if done:
            m = re.search(r"\n@@end (\d+)", text)
            return text, int(m.group(1)) if m else None
        mark2 = len(self.out)
        self.send(b"\x03")
        if not self.read_until(PROMPT, mark2, 10):
            self.boot()
        else:
            # The Ctrl-C ended the program; let the trailing echo run, so the
            # next line starts on a clean prompt.
            self.read_until(PROMPT, len(self.out), 2)
        return text, None


class Host:
    """The same interface, on this machine, for checking expectations."""

    def __init__(self, bindir, web=None):
        self.bindir = bindir
        self.cwd = tempfile.mkdtemp(prefix="compat-host-")
        self.hosturl = f"http://127.0.0.1:{web.port}" if web else ""
        self.hostaddr = f"127.0.0.1 {web.port}" if web else ""
        self.hostport = f"{web.port}" if web else ""
        self.hostsurl = f"https://127.0.0.1:{web.sport}" if web and web.sport else ""

    def boot(self):
        pass

    def stop(self):
        shutil.rmtree(self.cwd, ignore_errors=True)

    def keys(self, prog, keys, timeout):
        """As Guest.keys, with the program on a pseudo-terminal here."""
        prog = prog.replace("/disk/", self.bindir + "/")
        pid, fd = pty.fork()
        if pid == 0:
            # 24 rows of 80 columns, as the guest's console reports.
            fcntl.ioctl(0, termios.TIOCSWINSZ, struct.pack("HHHH", 24, 80, 0, 0))
            os.chdir(self.cwd)
            os.execv("/bin/sh", ["sh", "-c", prog])
        def drain(t):
            got, end = b"", time.time() + t
            while time.time() < end:
                r, _, _ = select.select([fd], [], [], 0.05)
                if r:
                    try:
                        got += os.read(fd, 65536)
                    except OSError:
                        break
            return got
        drain(1.0)
        for k in keys:
            os.write(fd, k)
            drain(0.4)
        end = time.time() + timeout
        while time.time() < end:
            drain(0.2)
            done, _ = os.waitpid(pid, os.WNOHANG)
            if done:
                os.close(fd)
                return True
        os.kill(pid, signal.SIGKILL)
        os.waitpid(pid, 0)
        os.close(fd)
        return False

    def run(self, line, timeout):
        line = line.replace("/disk/", self.bindir + "/")
        try:
            # Under `script`, so the programs have a terminal as in the guest.
            p = subprocess.run(["script", "-qec", line, "/dev/null"], cwd=self.cwd, capture_output=True,
                               timeout=timeout, stdin=subprocess.DEVNULL)
        except subprocess.TimeoutExpired as e:
            return (e.stdout or b"").decode(errors="replace").replace("\r", ""), None
        text = p.stdout.decode(errors="replace").replace("\r", "")
        m = re.search(r"(?:^|\n)@@end (\d+)", text)
        return text, int(m.group(1)) if m else None


# ---------------------------------------------------------------- running

def run_program(env, prog, timeout):
    """Runs /disk/PROG, rerunning past hangs. Returns its checks, in order:
    dicts with name, result (pass / fail / hang / crash), detail, syscalls."""
    checks, skip, rounds = [], 0, 0
    # A program that has to wait for real time to pass says so in its first
    # lines: "compat-timeout: SECONDS".
    try:
        for line in open(os.path.join(HERE, "progs", prog + ".c")).readlines()[:3]:
            m = re.search(r"compat-timeout:\s*(\d+)", line)
            if m:
                timeout = max(timeout, int(m.group(1)))
    except OSError:
        pass
    while rounds < 20:
        rounds += 1
        pre = f"COMPAT_SKIP={skip} " if skip else ""
        text, status = env.run(f"{pre}/disk/{prog}; echo @@end $?", timeout)
        cur, idx = None, skip
        for line in text.split("\n"):
            m = NOTE.search(line)
            if m and cur is not None:
                cur["syscalls"].append(int(m.group(1)))
            if line.startswith("@@ "):
                cur = {"name": line[3:], "result": None, "detail": "", "syscalls": [], "index": idx}
                checks.append(cur)
                idx += 1
            elif cur is not None and line.startswith("ok ") and line[3:] == cur["name"]:
                cur["result"] = "pass"
            elif cur is not None and line.startswith("FAIL " + cur["name"] + ": "):
                cur["result"] = "fail"
                cur["detail"] = line[len("FAIL " + cur["name"] + ": "):]
            elif cur is not None and cur["result"] is None and line.startswith("[") and "not implemented" not in line:
                cur["detail"] = (cur["detail"] + " " + line).strip()    # a kernel note: a fault, a kill
        if cur is not None and cur["result"] is None:
            # The program stopped inside this check: hung, or died.
            cur["result"] = "hang" if status is None else "crash"
            if status is not None and not cur["detail"]:
                cur["detail"] = f"program exited with status {status}"
            skip = cur["index"] + 1
            continue
        if status is None and cur is None:
            checks.append({"name": "(start-up)", "result": "hang", "detail": "no output", "syscalls": [], "index": skip})
        elif status is not None and cur is None and skip == 0:
            checks.append({"name": "(start-up)", "result": "crash", "detail": f"exited with {status} before any check",
                           "syscalls": [int(n) for n in NOTE.findall(text)], "index": 0})
        break
    # A check that failed once may only have lost a race with the emulator's
    # timing. Run the failures again, once, and keep a pass.
    failed = [c for c in checks if c["result"] == "fail"]
    if failed:
        text, _ = env.run(f"COMPAT_ONLY={','.join(str(c['index']) for c in failed)} /disk/{prog}; echo @@end $?", timeout)
        for c in failed:
            if re.search(r"(?:^|\n)@@ " + re.escape(c["name"]) + r"\nok " + re.escape(c["name"]) + r"(?:\n|$)", text):
                c["result"], c["detail"], c["retried"] = "pass", "", True
    for c in checks:
        if c["result"] is None:
            # Its result line never came, though the program went on (say,
            # the shell running it was killed).
            c["result"] = "crash"
            c["detail"] = (c["detail"] + " no result line").strip()
        c["syscalls"] = sorted(set(c["syscalls"]))
        c.pop("index", None)
    return checks


# What differs between the guests' processors in the cases (debian.txt's).
ARCH_WORDS = {"x86_64": {"GLIBCLD": "/lib64/ld-linux-x86-64.so.2", "MULTIARCH": "x86_64-linux-gnu", "MACHINE": "x86_64", "SCMPARCH": "SCMP_ARCH_X86_64"},
              "aarch64": {"GLIBCLD": "/lib/ld-linux-aarch64.so.1", "MULTIARCH": "aarch64-linux-gnu", "MACHINE": "aarch64", "SCMPARCH": "SCMP_ARCH_AARCH64"}}
ARCH = "x86_64"

def arch_words(text):
    for k, v in ARCH_WORDS[ARCH].items():
        text = text.replace("%" + k + "%", v)
    return text

def run_applet(env, name, cmd, expected, timeout, bb):
    t = time.time()
    r = run_applet_once(env, name, cmd, expected, timeout, bb)
    r["secs"] = round(time.time() - t, 1)
    return r


def run_applet_once(env, name, cmd, expected, timeout, bb):
    cmd = arch_words(cmd)
    expected = [arch_words(l) for l in expected]
    cmd = cmd.replace("ALPINEURL", env.hosturl + "/alpine")
    cmd = (cmd.replace("HOSTSURL", env.hostsurl).replace("HOSTURL", env.hosturl)
           .replace("HOSTADDR", env.hostaddr).replace("HOSTPORT", env.hostport)
           .replace("SSHPORT", getattr(env, "sshport", "")))
    if cmd.startswith("@host "):
        return run_on_host(name, cmd[6:], expected, timeout)
    text, status = env.run(f"echo @@begin; {with_bb(cmd, bb)}; echo @@end $?", max(timeout, SLOW.get(name, 0)))
    lines = text.split("\n")
    try:
        start = lines.index("@@begin") + 1
    except ValueError:
        start = len(lines)
    body, calls, notes = [], [], []
    for line in lines[start:]:
        if line.startswith("@@end"):
            break
        m = NOTE.search(line)
        if m:
            calls.append(int(m.group(1)))
            line = NOTE.sub("", line)
            if not line:
                continue
        if KILLNOTE.match(line):
            if body and body[-1] == "":
                body.pop()                  # the blank line that comes before the note
            continue
        if line == "Terminated":
            continue                        # the shell reporting a background job the case's kill ended
        body.append(line)
    if status is None:
        seen = "\n".join(body)[-600:]
        return {"name": name, "result": "hang", "detail": "did not finish" + (" (the end mark came, the prompt did not)" if "\n@@end " in text else "") + (", last output:\n" + seen if seen else ""),
                "syscalls": sorted(set(calls))}
    ok = body == expected
    detail = "" if ok else "got " + json.dumps(clip("\n".join(body))) + ", expected " + json.dumps("\n".join(expected))
    return {"name": name, "result": "pass" if ok else "fail", "detail": detail, "syscalls": sorted(set(calls))}


def run_on_host(name, cmd, expected, timeout):
    """A case's command run on this machine (from the repository), with
    its output (stdout and stderr) checked as a guest command's is."""
    try:
        p = subprocess.run(cmd, shell=True, cwd=os.path.dirname(os.path.dirname(HERE)), stdin=subprocess.DEVNULL,
                           stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=timeout)
    except subprocess.TimeoutExpired:
        return {"name": name, "result": "hang", "detail": "did not finish (on the host)", "syscalls": []}
    body = p.stdout.decode(errors="replace").replace("\r", "").split("\n")
    while body and not body[-1]:
        body.pop()
    ok = body == expected
    detail = "" if ok else "got " + json.dumps(clip("\n".join(body))) + ", expected " + json.dumps("\n".join(expected))
    return {"name": name, "result": "pass" if ok else "fail", "detail": detail, "syscalls": []}


def run_tty_once(env, name, prog, keys, check, expected, timeout, bb):
    if not env.keys(with_bb(prog, bb), keys, timeout):
        tail = getattr(env, "hang_tail", b"")
        detail = "the program did not return to the shell"
        if getattr(env, "hang_disk", 0):
            detail += "; the kernel reported a dead disk %d time(s)" % env.hang_disk
        if tail:
            detail += "; the console ended with " + json.dumps(tail.decode("latin-1")[-300:])
        return {"name": name, "result": "hang", "detail": detail,
                "syscalls": []}
    return run_applet(env, name, check, expected, timeout, bb)


def run_tty(env, name, prog, keys, check, expected, timeout, bb):
    """A tty.txt case: prog driven by keys, then check as an applet case.
    Keys typed at a full-screen program race the emulator's timing, and a
    loaded host can lose that race (a hang, or keys that arrive early). As
    for the cases of the other groups, a failure runs again once, and a pass
    is kept; the first try is printed so it does not go unseen."""
    first = run_tty_once(env, name, prog, keys, check, expected, timeout, bb)
    if first["result"] not in ("hang", "fail"):
        return first
    second = run_tty_once(env, name, prog, keys, check, expected, timeout, bb)
    if second["result"] == "pass":
        print(f"compat: {name}: passed on the second try (first: {first['result']}, {first['detail'][:120]})", flush=True)
        second["retried"] = True
    else:
        # Both failed: keep the first try's cause too, since the second
        # can fail only because the first left its files behind.
        second["detail"] = (second["detail"] + f" (first try: {first['result']}, {first['detail'][:200]})").strip()
    return second


def run_gitsuite(env, tests, setup, bb):
    """The gitsuite group: git's own test scripts (t/tNNNN-*.sh), run in
    Alpine's root from /gt (test/compat/gitsuite.sh packs them with the
    build they test). A script passes when it exits 0 (every test ran or
    is a known breakage) and ran at least one test. A script that fails runs
    once more, like the other groups' checks: some of them race the timer."""
    res = lambda n, r, d: {"name": n, "result": r, "detail": d, "syscalls": []}
    for cmd, label in setup:
        text, st = env.run(f"echo @@begin; {with_bb(cmd, bb)}; echo @@end $?", 600)
        if st != 0 or "setup ok" not in text:
            return [res(t, "fail", f"setup failed at {label}: " + clip(text[-300:])) for t in tests]
    out = []
    for t in tests:
        for attempt in (1, 2):
            t0 = time.time()
            text, st = env.run(
                f"echo @@begin; {bb} chroot /disk/a /bin/sh -c 'cd /gt/t && GIT_TEST_DEFAULT_INITIAL_BRANCH_NAME=main "
                f"timeout 600 sh ./{t}-*.sh >/tmp/{t}.log 2>&1; echo exit=$?; echo ok=$(grep -c \"^ok\" /tmp/{t}.log); "
                f"grep \"^not ok\" /tmp/{t}.log | grep -v \"# TODO\" | head -n 5'; echo @@end $?", 700)
            m = re.search(r"exit=(\d+)\nok=(\d+)\n(.*?)(?:@@end|$)", text.replace("\r", ""), re.S)
            if st is None:
                r = res(t, "hang", "did not finish")
            elif not m:
                r = res(t, "crash", clip(text[-200:]))
            elif m.group(1) == "0" and int(m.group(2)) > 0:
                r = res(t, "pass", "")
            else:
                r = res(t, "fail", f"exit {m.group(1)}, {m.group(2)} ok; " + clip(m.group(3).strip()))
            r["secs"] = round(time.time() - t0, 1)
            if r["result"] == "pass":
                if attempt == 2:
                    r["retried"] = True
                    print(f"compat: gitsuite {t}: passed on the second try", flush=True)
                break
        out.append(r)
    return out


# ---------------------------------------------------------------- reporting

def report(results, names, out_dir, elapsed):
    rows = [(g, c) for g, cs in results.items() for c in cs]
    total = len(rows)
    passed = sum(1 for _, c in rows if c["result"] == "pass")
    rank = {}
    for g, c in rows:
        if c["result"] == "pass":
            continue
        for n in c["syscalls"]:
            rank.setdefault(n, []).append(f"{g}: {c['name']}")
    ranked = sorted(rank.items(), key=lambda kv: (-len(kv[1]), kv[0]))
    md = ["# BastiOS Linux compatibility report", "",
          f"{passed} of {total} checks pass ({elapsed:.0f} s). Generated by `make compat` (test/compat/run.py).", "",
          "| Group | Checks | Pass | Fail | Hang | Crash |", "|---|---:|---:|---:|---:|---:|"]
    for g, cs in results.items():
        cnt = {k: sum(1 for c in cs if c["result"] == k) for k in ("pass", "fail", "hang", "crash")}
        md.append(f"| {g} | {len(cs)} | {cnt['pass']} | {cnt['fail']} | {cnt['hang']} | {cnt['crash']} |")
    md += ["", "## Missing system calls, by checks blocked", "",
           "A system call counts against a check when the kernel reported it as not implemented while that "
           "check was running and the check did not pass.", "",
           "| Rank | System call | Nr | Checks | Examples |", "|---:|---|---:|---:|---|"]
    for i, (n, who) in enumerate(ranked, 1):
        ex = "; ".join(who[:3]) + (" ..." if len(who) > 3 else "")
        md.append(f"| {i} | {names.get(n, '?')} | {n} | {len(who)} | {ex} |")
    nosys = [(g, c) for g, c in rows if c["result"] != "pass" and not c["syscalls"]]
    md += ["", "## Failures with no missing system call", "",
           "These checks fail although every call they made exists: wrong results, missing files "
           "(/dev, /proc, /etc), unsupported flags, hangs, or crashes.", "",
           "| Group | Check | Result | Detail |", "|---|---|---|---|"]
    for g, c in nosys:
        md.append(f"| {g} | {c['name']} | {c['result']} | {esc(c['detail'])} |")
    md += ["", "## Every check", "", "| Group | Check | Result | Missing calls | Detail |", "|---|---|---|---|---|"]
    for g, c in rows:
        sc = ", ".join(names.get(n, str(n)) for n in c["syscalls"])
        md.append(f"| {g} | {c['name']} | {c['result']} | {sc} | {esc(c['detail'])} |")
    os.makedirs(out_dir, exist_ok=True)
    with open(os.path.join(out_dir, "report.md"), "w") as f:
        f.write("\n".join(md) + "\n")
    with open(os.path.join(out_dir, "results.json"), "w") as f:
        json.dump({"passed": passed, "total": total, "groups": results,
                   "missing": [{"nr": n, "name": names.get(n, "?"), "checks": who} for n, who in ranked]}, f, indent=1)
    print(f"compat: {passed} of {total} checks pass")
    for g, cs in results.items():
        print(f"  {g:10} {sum(1 for c in cs if c['result'] == 'pass'):3} / {len(cs)}")
    print("compat: missing system calls, by checks blocked:")
    for n, who in ranked[:15]:
        print(f"  {names.get(n, '?'):20} {n:4} {len(who)}")
    slow = sorted(((c.get("secs", 0), g, c["name"]) for g, c in rows), reverse=True)[:10]
    print("compat: slowest checks:")
    for secs, g, n in slow:
        print(f"  {secs:6.0f} s  {g}: {n}")
    print(f"compat: full report in {os.path.join(out_dir, 'report.md')}")


def esc(s):
    return s.replace("|", "\\|").replace("\n", " ")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--kernel", default="build/bastios.elf")
    ap.add_argument("--disk", default="build/compat/disk.img")
    ap.add_argument("--out", default="build/compat")
    ap.add_argument("--dev-disk", help="the development disk (tcc and make) for dev.txt")
    ap.add_argument("--bastio-disk", help="the Bastio disk (bastioc1, z3, tcc) for bastio.txt")
    ap.add_argument("--alpine-disk", help="the Alpine disk (root file system, apk repository) for alpine.txt")
    ap.add_argument("--alpine-repo", help="the same repository's directory, served at ALPINEURL")
    ap.add_argument("--registry-image", help="the layer list (JSON) of an image in the cache, which the web server serves as a registry for ocipull.sh")
    ap.add_argument("--debian-disk", help="the Debian disk (a glibc root file system) for debian.txt")
    ap.add_argument("--alsa-disk", help="the ALSA disk (Ubuntu's alsa-utils and glibc) for alsa.txt")
    ap.add_argument("--db-disk", help="the database disk (Ubuntu's MariaDB, with glibc) for db.txt")
    ap.add_argument("--server-disk", help="the server disk (Ubuntu's Redis, memcached and nginx, with glibc) for server.txt")
    ap.add_argument("--node-disk", help="the Node disk (the root of the node:alpine image) for node.txt")
    ap.add_argument("--go-disk", help="the Go disk (the Go toolchain of the golang image) for go.txt")
    ap.add_argument("--python-disk", help="the Python disk (the root of the python:alpine image) for python.txt")
    ap.add_argument("--python-wheels", help="the Python packages python.txt installs, served at HOSTURL/wheels/")
    ap.add_argument("--oss-dir", help="the git repositories of real projects (ossrepos.sh), served at HOSTURL/oss")
    ap.add_argument("--tcc-src", help="the tcc checkout alpine.txt's abuild case builds a package from")
    ap.add_argument("--jdk-disk", help="the JDK disk (the JDK of the eclipse-temurin image) for java.txt")
    ap.add_argument("--x11b-disk", help="the second X11 disk (Xvfb and xterm roots, GIMP) for x11b.txt")
    ap.add_argument("--x11-disk", help="the X11 disk (Xvfb and xterm roots, bx11) for x11.txt")
    ap.add_argument("--ruby-disk", help="the Ruby disk (the root of the ruby:alpine image) for ruby.txt")
    ap.add_argument("--rust-disk", help="the Rust disk (the toolchain of the rust image) for rust.txt")
    ap.add_argument("--podman-disk", help="the Podman disk (the root of the podman image) for podman.txt")
    ap.add_argument("--docker-disk", help="the Docker disk (the root of the docker:dind image) for docker.txt")
    ap.add_argument("--gitsuite-tar", help="git's own tests with the build they test (gitsuite.sh), served at HOSTURL/gitsuite.tar, for the gitsuite lane")
    ap.add_argument("--host", metavar="BINDIR", help="run on this machine, programs from BINDIR")
    ap.add_argument("--timeout", type=float, default=60)
    ap.add_argument("--arch", default="x86_64", choices=["x86_64", "aarch64"],
                    help="the guest's processor; aarch64 runs the groups named by --groups, against baseline-aarch64.txt")
    ap.add_argument("--groups", help="comma-separated groups of the first disk to run (programs and busybox, by default all)")
    ap.add_argument("--lanes", help="comma-separated lanes to run (by default all), so that CI can spread them over machines; "
                    "every check of a group these lanes hold is held to the baseline, and no other")
    ap.add_argument("--skip-lanes", help="comma-separated lanes not to run: every other lane runs (a lane added later too)")
    ap.add_argument("--update-baseline", action="store_true")
    ap.add_argument("programs", nargs="*")
    args = ap.parse_args()
    # --lanes and --skip-lanes pick lanes by name, before any disk is copied.
    lane_names = ["main1", "main2", "dev", "bastio", "alpine", "alpine2", "alpine3", "alpine4", "alpine5", "debian", "alsa", "server", "db", "node", "go", "java", "ruby", "x11", "x11b", "rust", "python", "python2", "python3", "podman", "docker", "gitsuite"]
    pick = args.lanes.split(",") if args.lanes else lane_names
    skip = args.skip_lanes.split(",") if args.skip_lanes else []
    unknown = [n for n in pick + skip if n not in lane_names]
    if unknown or ((args.lanes or args.skip_lanes) and args.update_baseline):
        print(f"compat: {'no such lane: ' + ', '.join(unknown) if unknown else 'a part of the lanes cannot rewrite the baseline'}"
              f" (lanes: {', '.join(lane_names)})")
        return 2
    lane_chosen = lambda name: name in pick and name not in skip

    global ARCH
    ARCH = args.arch
    names = syscall_names()
    applets = load_applets(os.path.join(HERE, "applets.txt"))
    apps = load_applets(os.path.join(HERE, "apps.txt"))
    sshc = load_applets(os.path.join(HERE, "ssh.txt"))
    dev = load_applets(os.path.join(HERE, "dev.txt"))
    bastio = load_applets(os.path.join(HERE, "bastio.txt"))
    alpine = load_applets(os.path.join(HERE, "alpine.txt"))
    debian = load_applets(os.path.join(HERE, "debian.txt"))
    alsa = load_applets(os.path.join(HERE, "alsa.txt"))
    server = load_applets(os.path.join(HERE, "server.txt"))
    if args.arch == "aarch64":
        # Redis on arm64 refuses to start if /proc/self/smaps shows no
        # Shared_Dirty page after a fork (a check for an old kernel bug that
        # BastiOS, which reports no shared pages, would fail).
        server = [(n, c.replace("/usr/bin/redis-server --port", "/usr/bin/redis-server --ignore-warnings ARM64-COW-BUG --port"), x) for n, c, x in server]
    db = load_applets(os.path.join(HERE, "db.txt"))
    node = load_applets(os.path.join(HERE, "node.txt"))
    go = load_applets(os.path.join(HERE, "go.txt"))
    python = load_applets(os.path.join(HERE, "python.txt"))
    # The cases run in one guest and build on each other, and the whole took
    # longer than any other lane. python2 runs the unpacking, gcc, the venv
    # and pytest (the cases up to the C extension's), then the binary wheels
    # and the cases after them, which use the venv they install into; python
    # runs the cases before the wheels, after the same set-up.
    py_at = {c[0]: i for i, c in enumerate(python)}
    py_setup = python[:py_at["pip: build a C extension from source (setuptools, gcc) and import it"] + 1]
    py_wheels_at = py_at["pip: binary wheels for musl (numpy, cryptography, lxml, Pillow, PyYAML, greenlet, psutil, orjson, cffi)"]
    # python3 takes the two longest test suites (pytest's own and
    # more-itertools'), which only need the set-up's venv and pytest, so that
    # python2 and python3 each end in about half the time python2 alone took.
    py_slow = {c[0] for c in python if c[0].startswith("pytest: pytest's own test suite")
               or c[0].startswith("pytest: more-itertools' own tests")}
    assert len(py_slow) == 2 and all(py_at[n] > py_wheels_at for n in py_slow)
    python_parts = {"python": python[:py_wheels_at],
                    "python#2": py_setup + [c for c in python[py_wheels_at:] if c[0] not in py_slow],
                    "python#3": py_setup + [c for c in python[py_wheels_at:] if c[0] in py_slow]}
    python_owner = {}
    for k in python_parts:
        for c in python_parts[k]:
            python_owner.setdefault(c[0], k)
    java = load_applets(os.path.join(HERE, "java.txt"))
    ruby = load_applets(os.path.join(HERE, "ruby.txt"))
    x11 = load_applets(os.path.join(HERE, "x11.txt"))
    x11b = load_applets(os.path.join(HERE, "x11b.txt"))
    rust = load_applets(os.path.join(HERE, "rust.txt"))
    podman = load_applets(os.path.join(HERE, "podman.txt"))
    docker = load_applets(os.path.join(HERE, "docker.txt"))
    tty = load_tty(os.path.join(HERE, "tty.txt"))
    alpine_tty = load_tty(os.path.join(HERE, "alpine_tty.txt"))
    os.makedirs(args.out, exist_ok=True)
    log = open(os.path.join(args.out, "serial.log"), "wb")
    web = WebServer(args.tcc_src)
    if args.oss_dir:
        os.symlink(os.path.abspath(args.oss_dir), os.path.join(web.dir, "oss"))
    # Alpine's cases are spread over four lanes, each on a copy of the disk
    # of its own: a lane runs its cases one after another, and under
    # emulation one lane of them all took longer than the rest of the suite.
    # Every lane first runs the cases that unpack the root and install curl
    # (ocipull.sh's), and a lane that needs a package another lane's case
    # installs runs that case too; such a shared case is counted from the
    # lane it belongs to. The group stays alpine.
    #   alpine   the cases up to the install of Neovim, but the container
    #            cases;
    #   alpine2  the container cases: they need nothing else the other cases
    #            install. The bridged-network cases stay where they are: the
    #            package they install brings libraries the other cases
    #            already put on the disk, and without them its download
    #            through the container's network outlasts the case's timeout.
    #            Then Vim's case, which installs what it needs;
    #   alpine3  the install of tmux, cmake and lua-language-server and the
    #            cases after it (they use Neovim and gcc too), but cmake's;
    #   alpine4  cmake's case, after that install, and the programs on the
    #            terminal (alpine_tty.txt: Neovim, gcc, make and tmux);
    #   alpine5  the install of Neovim and the cases after it, up to the
    #            install of tmux, cmake and lua-language-server, but the
    #            container cases and Vim's (Neovim, gcc, gdb and strace).
    # The lanes are cut so that each takes about as long as the others
    # under emulation on aarch64 (CI runs alpine and alpine2 on one runner,
    # alpine5 on a second, alpine3 and alpine4 on a third).
    at = {c[0]: i for i, c in enumerate(alpine)}
    alpine_setup = alpine[:3]
    nvim_gcc = [alpine[at["apk: install neovim over HTTP"]],
                alpine[at["apk: install gcc and the C library's headers over HTTP"]]]
    tools_at = at["apk: install tmux, cmake and lua-language-server over HTTP"]
    nvim_at = at["apk: install neovim over HTTP"]
    containers = [c for c in alpine[3:] if c[0].startswith("container:")
                  and "joins a network namespace" not in c[0]]
    vim = [alpine[at["vim: Alpine's Vim edits a file in Ex mode, and xxd dumps it"]]]
    cmake = [alpine[at["cmake: configure, build and run a C project"]]]
    alpine1 = [c for c in alpine[:nvim_at] if c not in containers + vim]
    alpine5 = alpine_setup + [c for c in alpine[nvim_at:tools_at] if c not in containers + vim]
    alpine2 = alpine_setup + containers + vim
    alpine3 = alpine_setup + nvim_gcc + [c for c in alpine[tools_at:] if c not in containers + cmake]
    alpine4 = alpine_setup + nvim_gcc + [alpine[tools_at]] + cmake
    # Each lane's cases, by the key its results come back under, and the
    # lane each case belongs to.
    alpine_parts = {"alpine": alpine1, "alpine#2": alpine2, "alpine#5": alpine5, "alpine#3": alpine3, "alpine#4": alpine4}
    alpine_owner = {}
    for k in ["alpine", "alpine#2", "alpine#5", "alpine#3", "alpine#4"]:
        for c in alpine_parts[k]:
            alpine_owner.setdefault(c[0], k)
    alpine_lanes = ["alpine", "alpine2", "alpine3", "alpine4", "alpine5"]
    if args.registry_image and any(map(lane_chosen, alpine_lanes)):
        web.add_registry(args.registry_image)
    env = Host(os.path.abspath(args.host), web) if args.host else None
    bb = os.path.join(os.path.abspath(args.host), "busybox") if args.host else BB
    t0 = time.time()
    results = {}

    def on_main_disk():
        """The groups the first disk holds, as (name, what, run) with run
        taking a guest."""
        g = [(prog, prog, lambda e, p=prog: run_program(e, p, args.timeout)) for prog in args.programs]
        g.append(("busybox", "busybox applets", lambda e: [run_applet(e, n, c, x, 30, bb) for n, c, x in applets]))
        g.append(("apps", "real programs", lambda e: [run_applet(e, n, c, x, 60, bb) for n, c, x in apps
                                                       if ARCH == "x86_64" or n.split(":")[0] in AARCH64_APPS]))
        if not args.host:
            g.append(("ssh", "logging in over SSH", lambda e: [run_applet(e, n, c, x, 60, bb) for n, c, x in sshc]))
        g.append(("tty", "programs on the terminal", lambda e: [run_tty(e, n, p, k, c, x, 30, bb) for n, p, k, c, x in tty
                                                       if ARCH == "x86_64" or n.split(":")[0] not in AARCH64_TTY_SKIP]))
        if args.groups:
            keep = args.groups.split(",")
            g = [x for x in g if x[0] in keep or (x[0] in args.programs and "progs" in keep)]
        return g

    def lane(name, disk, groups, mem="256M"):
        """Boots a guest from disk and runs groups on it, one after another.
        Returns their results and the guest's serial output."""
        out = io.BytesIO()
        g = Guest(args.kernel, disk, out, web, arch=args.arch, mem=mem, sound=(name == "alsa"))
        t_lane = time.time()
        try:
            g.boot()
            res = {}
            for k, what, run in groups:
                print(f"compat: {what}", flush=True)
                res[k] = run(g)
            return res, out.getvalue()
        finally:
            g.stop()
            print(f"compat: lane {name} took {time.time() - t_lane:.0f} s", flush=True)

    def applets_lane(cases, timeout):
        return lambda e: [run_applet(e, n, c, x, timeout, bb) for n, c, x in cases]

    main_groups = on_main_disk()
    order = [k for k, _, _ in main_groups]
    if args.host:
        env.boot()
        try:
            for k, what, run in main_groups:
                print(f"compat: {what}", flush=True)
                results[k] = run(env)
        finally:
            env.stop()
            log.close()
            web.shutdown()
        report(results, names, args.out, time.time() - t0)
        return 0

    # Every lane is a guest booted from a disk of its own, running its
    # groups one after another. tcc and make are on a disk of their own (the
    # C runtime needs most of a directory), the Bastio compiler, Z3 and tcc
    # fill a third, and Alpine a fourth. With JOBS above 1 (the default is the number of
    # CPUs) the lanes run at the same time, and the first disk's groups are
    # split over two guests, the second on a copy of that disk: the guests
    # share nothing but the host's web server. Each lane's checks run in the
    # same order as before, and the serial logs are written in lane order.
    jobs = max(1, int(os.environ.get("JOBS") or os.cpu_count() or 1))
    scratch = tempfile.mkdtemp(prefix="compat-")
    if jobs > 1:
        cut = order.index("apps") + 1 if "ssh" in order else len(order)
        copy = os.path.join(scratch, "disk.img")
        if lane_chosen("main2") and main_groups[cut:]:
            disk_copy(args.disk, copy)
        lanes = [("main1", args.disk, main_groups[:cut]), ("main2", copy, main_groups[cut:])]
    else:
        lanes = [("main1", args.disk, main_groups)]
    if args.dev_disk and lane_chosen("dev"):
        lanes.append(("dev", args.dev_disk, [("dev", "building C (tcc, make)", applets_lane(dev, 60))]))
    if args.bastio_disk and lane_chosen("bastio"):
        lanes.append(("bastio", args.bastio_disk, [("bastio", "the Bastio compiler (bastioc1, z3, tcc)", applets_lane(bastio, 900))]))
    if args.alpine_disk and any(map(lane_chosen, alpine_lanes)):
        # Alpine's root and its packages. The cases change the disk (they
        # unpack and install), so they get a copy and every run starts from
        # the same disk.
        if args.alpine_repo:
            os.makedirs(os.path.join(web.dir, "alpine"), exist_ok=True)
            os.symlink(os.path.abspath(args.alpine_repo), os.path.join(web.dir, "alpine", args.arch))
        # 384M: a runc started inside a runc container is two Go runtimes
        # and two roots unpacked on the disk; at 256M a thread of one of
        # them now and then could not be made.
        if lane_chosen("alpine"):
            disk = os.path.join(args.out, "alpine-run.img")
            disk_copy(args.alpine_disk, disk)
            lanes.append(("alpine", disk, [("alpine", "Alpine Linux (apk)", applets_lane(alpine1, 300))], "384M"))
        if lane_chosen("alpine2"):
            disk = os.path.join(args.out, "alpine-run2.img")
            disk_copy(args.alpine_disk, disk)
            lanes.append(("alpine2", disk, [("alpine#2", "containers in Alpine", applets_lane(alpine2, 300))], "384M"))
        # alpine3 has 1G: gopls loads the Go standard library for a hover, and
        # at 384M the kernel now and then killed it (Neovim printed "Killed"),
        # and the Python pool that ran next with it.
        if lane_chosen("alpine3"):
            disk = os.path.join(args.out, "alpine-run3.img")
            disk_copy(args.alpine_disk, disk)
            lanes.append(("alpine3", disk, [("alpine#3", "tools and languages in Alpine", applets_lane(alpine3, 300))], "1G"))
        if lane_chosen("alpine4"):
            disk = os.path.join(args.out, "alpine-run4.img")
            disk_copy(args.alpine_disk, disk)
            lanes.append(("alpine4", disk, [("alpine#4", "Alpine Linux for the terminal", applets_lane(alpine4, 300)),
                                            ("alpine-tty", "programs on the terminal in Alpine",
                                             lambda e: [run_tty(e, n, p, k, c, x, 60, bb) for n, p, k, c, x in alpine_tty])],
                          "384M"))
        if lane_chosen("alpine5"):
            disk = os.path.join(args.out, "alpine-run5.img")
            disk_copy(args.alpine_disk, disk)
            lanes.append(("alpine5", disk, [("alpine#5", "Neovim, gcc and the debuggers in Alpine", applets_lane(alpine5, 300))], "384M"))
    if args.alpine_disk and args.gitsuite_tar and lane_chosen("gitsuite"):
        # git's t/ in Alpine's root: the tests it lists (gitsuite.txt), on a
        # copy of the Alpine disk. perl comes from the repository the web
        # server serves; some tests run perl scripts. 1G: a test makes
        # repositories of its own, and many processes.
        os.symlink(os.path.abspath(args.gitsuite_tar), os.path.join(web.dir, "gitsuite.tar"))
        if not os.path.exists(os.path.join(web.dir, "alpine")):
            os.makedirs(os.path.join(web.dir, "alpine"), exist_ok=True)
            if args.alpine_repo:
                os.symlink(os.path.abspath(args.alpine_repo), os.path.join(web.dir, "alpine", args.arch))
        disk = os.path.join(args.out, "gitsuite-run.img")
        disk_copy(args.alpine_disk, disk)
        gtests = [l.split()[0] for l in open(os.path.join(HERE, "gitsuite.txt")) if l.strip() and not l.startswith("#")]
        unpack = alpine[0]
        setup_cmds = [
            (unpack[1], "the unpacking of the root"),
            ("bb chroot /disk/a /sbin/apk add --allow-untrusted -q --no-progress -X GITSUITE_REPO perl >/dev/null 2>&1; "
             "cd /disk/a && bb wget -q -O /disk/gitsuite.tar GITSUITE_TAR && bb tar -xf /disk/gitsuite.tar && "
             "bb mkdir -p /disk/a/tmp && bb chmod 1777 /disk/a/tmp && bb rm /disk/gitsuite.tar && echo setup ok", "the unpacking of git's tests"),
        ]
        def gitsuite_group(e):
            cmds = [(c.replace("ALPINEURL", e.hosturl + "/alpine").replace("GITSUITE_REPO", e.hosturl + "/alpine")
                      .replace("GITSUITE_TAR", e.hosturl + "/gitsuite.tar"), n) for c, n in setup_cmds]
            cmds[0] = (cmds[0][0] + "; echo setup ok", cmds[0][1])
            return run_gitsuite(e, gtests, cmds, bb)
        lanes.append(("gitsuite", disk, [("gitsuite", "git's own tests", gitsuite_group)], "1G"))
    if args.debian_disk and lane_chosen("debian"):
        # Debian's root, glibc's programs: unpacked on a copy, as above.
        disk = os.path.join(args.out, "debian-run.img")
        disk_copy(args.debian_disk, disk)
        lanes.append(("debian", disk, [("debian", "Debian (glibc)", applets_lane(debian, 300))]))
    if args.alsa_disk and lane_chosen("alsa") and args.arch == "x86_64":
        # Ubuntu's sound utilities (glibc) playing on the guest's sound card.
        disk = os.path.join(args.out, "alsa-run.img")
        disk_copy(args.alsa_disk, disk)
        lanes.append(("alsa", disk, [("alsa", "Sound (alsa-utils)", applets_lane(alsa, 120))]))
    if args.server_disk and lane_chosen("server"):
        # Ubuntu's Redis, memcached and nginx (glibc), reached over loopback.
        disk = os.path.join(args.out, "server-run.img")
        disk_copy(args.server_disk, disk)
        lanes.append(("server", disk, [("server", "Servers (Redis, memcached, nginx)", applets_lane(server, 300))]))
    if args.db_disk and lane_chosen("db"):
        disk = os.path.join(args.out, "db-run.img")
        disk_copy(args.db_disk, disk)
        lanes.append(("db", disk, [("db", "Databases (MariaDB)", applets_lane(db, 300))], "1G"))
    if args.node_disk and lane_chosen("node"):
        # V8 reserves a large range of address space and wants more memory
        # than the other lanes; the cases write the disk, so on a copy.
        disk = os.path.join(args.out, "node-run.img")
        disk_copy(args.node_disk, disk)
        lanes.append(("node", disk, [("node", "Node.js (V8)", applets_lane(node, 300))], "1G"))
    if args.go_disk and lane_chosen("go"):
        # The compiler and the linker are large static programs and the
        # runtime maps address space freely; the cases write the disk.
        disk = os.path.join(args.out, "go-run.img")
        disk_copy(args.go_disk, disk)
        lanes.append(("go", disk, [("go", "Go toolchain", applets_lane(go, 600))], "1G"))
    if args.python_disk and (lane_chosen("python") or lane_chosen("python2") or lane_chosen("python3")):
        # Compilers and test suites on the emulated processor take a while;
        # the cases write the disk. The packages pip installs come from the
        # host's web server.
        if args.python_wheels:
            os.symlink(os.path.abspath(args.python_wheels), os.path.join(web.dir, "wheels"))
        os.symlink(os.path.join(HERE, "pyprogs"), os.path.join(web.dir, "pyprogs"))
        if args.alpine_repo and not os.path.exists(os.path.join(web.dir, "alpine")):
            os.makedirs(os.path.join(web.dir, "alpine"), exist_ok=True)
            os.symlink(os.path.abspath(args.alpine_repo), os.path.join(web.dir, "alpine", args.arch))
        for lane_name, key, what in (("python", "python", "Python development"), ("python2", "python#2", "Python development, the packages with extension modules"), ("python3", "python#3", "Python development, the longest test suites")):
            if lane_chosen(lane_name):
                disk = os.path.join(args.out, f"{lane_name}-run.img")
                disk_copy(args.python_disk, disk)
                lanes.append((lane_name, disk, [(key, what, applets_lane(python_parts[key], 900))], "1G"))
    if args.jdk_disk and lane_chosen("java"):
        # The cases unpack a root of about 400 MB onto the disk: a copy.
        disk = os.path.join(args.out, "jdk-run.img")
        disk_copy(args.jdk_disk, disk)
        lanes.append(("java", disk, [("java", "JDK", applets_lane(java, 900))], "2G"))
    if args.ruby_disk and lane_chosen("ruby"):
        # The cases unpack a root of about 250 MB onto the disk: a copy.
        disk = os.path.join(args.out, "ruby-run.img")
        disk_copy(args.ruby_disk, disk)
        os.symlink(os.path.join(HERE, "rbprogs"), os.path.join(web.dir, "rbprogs"))
        lanes.append(("ruby", disk, [("ruby", "Ruby", applets_lane(ruby, 900))], "1G"))
    if args.x11_disk and lane_chosen("x11"):
        # The cases unpack two roots of about 60 MB onto the disk: a copy.
        disk = os.path.join(args.out, "x11-run.img")
        disk_copy(args.x11_disk, disk)
        lanes.append(("x11", disk, [("x11", "X11", applets_lane(x11, 900))], "1G"))
    if args.x11b_disk and lane_chosen("x11b"):
        # The second X11 disk: the server and client roots again, and GIMP's.
        disk = os.path.join(args.out, "x11b-run.img")
        disk_copy(args.x11b_disk, disk)
        lanes.append(("x11b", disk, [("x11b", "X11 (second disk)", applets_lane(x11b, 900))], "2G"))
    if args.rust_disk and lane_chosen("rust"):
        # rustc is a large dynamic program, and the cases unpack a root
        # of about a gigabyte onto the disk: a copy.
        disk = os.path.join(args.out, "rust-run.img")
        disk_copy(args.rust_disk, disk)
        lanes.append(("rust", disk, [("rust", "Rust toolchain", applets_lane(rust, 900))], "2G"))
    if args.podman_disk and lane_chosen("podman"):
        # The cases unpack a root of about a hundred megabytes: a copy.
        disk = os.path.join(args.out, "podman-run.img")
        disk_copy(args.podman_disk, disk)
        lanes.append(("podman", disk, [("podman", "Podman", applets_lane(podman, 600))], "2G"))
    if args.docker_disk and lane_chosen("docker"):
        # The cases unpack a root of about three hundred megabytes: a copy.
        disk = os.path.join(args.out, "docker-run.img")
        disk_copy(args.docker_disk, disk)
        lanes.append(("docker", disk, [("docker", "Docker", applets_lane(docker, 600))], "2G"))
    lanes = [l for l in lanes if l[2] and lane_chosen(l[0])]
    # The groups the chosen lanes hold, whatever becomes of them: a lane that
    # dies part way loses its checks, it does not drop them.
    held = {k for l in lanes for k, _, _ in l[2]}
    if args.groups:  # only the groups asked for are held to the baseline
        held &= set(args.groups.split(","))
    # With some of the Alpine lanes left out, the cases none of the chosen
    # ones runs are not held to the baseline.
    alpine_left = set()
    if held & set(alpine_parts):
        ran = {c[0] for k, cs in alpine_parts.items() if k in held for c in cs}
        held.add("alpine")
        alpine_left = {"alpine: " + c[0] for c in alpine if c[0] not in ran}
    python_left = set()
    if held & set(python_parts):
        ran = {c[0] for k, cs in python_parts.items() if k in held for c in cs}
        held.add("python")
        python_left = {"python: " + c[0] for c in python if c[0] not in ran}
    if not lanes:
        print("compat: no lane to run (is each chosen lane's disk given?)")
        return 2
    print(f"compat: lanes {', '.join(l[0] for l in lanes)}", flush=True)
    # Write out the copies just made before any guest reads a disk: a host
    # still flushing hundreds of MiB can hold up a virtio request for longer
    # than the kernel waits (DQ_TICKS), which it takes for a dead disk, and
    # tar then stops at the first block that did not come.
    os.sync()
    try:
        with concurrent.futures.ThreadPoolExecutor(len(lanes) if jobs > 1 else 1) as pool:
            done = list(pool.map(lambda l: lane(*l), lanes))
        for res, out in done:
            results.update(res)
            log.write(out)
    finally:
        log.close()
        web.shutdown()
        shutil.rmtree(scratch, ignore_errors=True)
    if set(results) & set(alpine_parts):
        # One group again, in the order of alpine.txt; a case more than one
        # lane runs is counted from the lane it belongs to, or else from the
        # first lane that ran it.
        merged = {}
        for k in alpine_parts:
            for c in results.pop(k, []):
                if c["name"] not in merged or alpine_owner.get(c["name"]) == k:
                    merged[c["name"]] = c
        results["alpine"] = sorted(merged.values(), key=lambda c: at.get(c["name"], len(at)))
    if set(results) & set(python_parts):
        # One group again, in the order of python.txt; the set-up cases that
        # both lanes run are counted from the lane that holds them first.
        merged = {}
        for k in python_parts:
            for c in results.pop(k, []):
                if c["name"] not in merged or python_owner.get(c["name"]) == k:
                    merged[c["name"]] = c
        results["python"] = sorted(merged.values(), key=lambda c: py_at.get(c["name"], len(py_at)))
    results = {k: results[k] for k in order + ["dev", "bastio", "alpine", "alpine-tty", "debian", "alsa", "server", "db", "node", "go", "java", "ruby", "x11", "x11b", "rust", "python", "podman", "docker", "gitsuite"] if k in results}
    report(results, names, args.out, time.time() - t0)

    ids = [f"{g}: {c['name']}" for g, cs in results.items() for c in cs if c["result"] == "pass"]
    base = os.path.join(HERE, "baseline.txt" if args.arch == "x86_64" else f"baseline-{args.arch}.txt")
    if args.host:
        return 0
    if args.update_baseline:
        with open(base, "w") as f:
            f.write("# Checks that pass on BastiOS (make compat-baseline rewrites this).\n"
                    "# make compat fails if one of them stops passing.\n")
            f.write("".join(i + "\n" for i in sorted(ids)))
        print(f"compat: baseline rewritten, {len(ids)} checks")
        return 0
    if os.path.exists(base):
        want = [l.strip() for l in open(base) if l.strip() and not l.startswith("#")]
        lost = sorted(i for i in set(want) - set(ids) - alpine_left - python_left
                      if not (args.lanes or args.skip_lanes or args.groups) or i.split(": ", 1)[0] in held)
        fresh = sorted(set(ids) - set(want))
        if fresh and not lost:
            print(f"compat: {len(fresh)} passing checks are not in {os.path.basename(base)} yet:")
            for i in fresh:
                print("  + " + i)
        if lost:
            print("compat: REGRESSION, these checks passed before:")
            why = {f"{g}: {c['name']}": c.get("detail", "") for g, cs in results.items() for c in cs if c["result"] != "pass"}
            for i in lost:
                print("  " + i)
                if why.get(i):
                    print("    " + why[i][:700].replace("\n", "\n    "))   # what the check saw, for a log that has no report
            return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
