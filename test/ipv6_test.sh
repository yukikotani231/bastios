#!/usr/bin/env bash
# IPv6 (src/net6.bastio) against a network this script plays. QEMU's user
# network cannot be used here: it needs IPv6 on the host. The card is joined
# to this script instead (QEMU's `dgram` netdev, as in tcp_test.sh), which
# is a router (it answers router solicitations with the prefix
# 2001:db8:1::/64), a host on the link at fe80::2 and 2001:db8:1::2 (UDP
# echo on port 7, a small TCP server on port 80), and a host behind the
# router at 2001:db8:99::5 (UDP echo). A Linux program on a disk
# (test/ipv6probe.c) uses AF_INET6 sockets in the guest; the script pings
# the guest and asks for its MAC.
#
#   NIC=name   the QEMU card (default: virtio-net-pci; e1000 also works)
set -u
cd "$(dirname "$0")/.."
KERNEL=${KERNEL:-build/bastios.elf}
NIC=${NIC:-virtio-net-pci}
MUSLCC=${MUSLCC:-musl-gcc}
mkdir -p build/ipv6
$MUSLCC -O2 -fPIE -static-pie -o build/ipv6/ipv6probe test/ipv6probe.c || exit 1
test/compat/mkdisk.py build/ipv6/disk.img build/ipv6/ipv6probe >/dev/null || exit 1

python3 - "$KERNEL" "$NIC" build/ipv6/disk.img <<'PY'
import ipaddress, os, select, socket, struct, subprocess, sys, time

kernel, card, disk = sys.argv[1:4]
GUEST_MAC = bytes.fromhex("525400123456")
HOST_MAC = bytes.fromhex("525500000202")
ROUTER_LL = ipaddress.IPv6Address("fe80::2").packed
ON_LINK = ipaddress.IPv6Address("2001:db8:1::2").packed
OFF_LINK = ipaddress.IPv6Address("2001:db8:99::5").packed
NARROW = ipaddress.IPv6Address("2001:db8:98::9").packed      # behind a link that takes 1280 bytes
NAMES = ipaddress.IPv6Address("2001:db8:1::53").packed       # the name server the router advertises
OURS = {ROUTER_LL, ON_LINK, OFF_LINK, NARROW, NAMES}
GUEST_LL = ipaddress.IPv6Address("fe80::5054:ff:fe12:3456").packed
GUEST_GL = ipaddress.IPv6Address("2001:db8:1::5054:ff:fe12:3456").packed
ALL_NODES = ipaddress.IPv6Address("ff02::1").packed

def csum(data):
    if len(data) % 2:
        data += b"\0"
    s = sum(struct.unpack(f"!{len(data) // 2}H", data))
    while s >> 16:
        s = (s & 0xFFFF) + (s >> 16)
    return 0xFFFF - s

def ip6(nh, src, dst, payload, hops=64, at=None):
    """An Ethernet frame to the guest carrying payload (its checksum, at
    offset `at`, filled in)."""
    if at is not None:
        p = bytearray(payload)
        p[at:at + 2] = b"\0\0"
        c = csum(src + dst + struct.pack("!IxxxB", len(p), nh) + bytes(p))
        if c == 0 and nh == 17:
            c = 0xFFFF
        p[at:at + 2] = struct.pack("!H", c)
        payload = bytes(p)
    h = struct.pack("!IHBB", 0x60000000, len(payload), nh, hops) + src + dst
    dmac = GUEST_MAC if dst[0] != 0xFF else b"\x33\x33" + dst[12:]
    return dmac + HOST_MAC + b"\x86\xdd" + h + payload

def ok_sum(nh, src, dst, payload):
    return csum(src + dst + struct.pack("!IxxxB", len(payload), nh) + payload) == 0

class Wire:
    def __init__(self):
        self.sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.sock.bind(("127.0.0.1", 0))
        self.port = self.sock.getsockname()[1]
        s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        s.bind(("127.0.0.1", 0))
        self.guest_port = s.getsockname()[1]
        s.close()
        self.got = []                   # (kind, details) seen from the guest
        self.tcp = {}                   # guest port -> state of a connection to :80
        self.bad = []                   # frames from the guest with a wrong checksum
        self.frags = {}                 # identification -> the parts of a datagram
        self.cli = []                   # TCP segments from the guest to the script's client port

    def send(self, f):
        self.sock.sendto(f, ("127.0.0.1", self.guest_port))

    def poll(self, wait):
        r, _, _ = select.select([self.sock], [], [], wait)
        if r:
            f, _ = self.sock.recvfrom(4096)
            self.handle(f)

    def handle(self, f):
        if len(f) < 54 or f[12:14] != b"\x86\xdd":
            return
        plen, nh, hops = struct.unpack("!HBB", f[18:22])
        src, dst, p = f[22:38], f[38:54], f[54:54 + plen]
        if len(p) != plen:
            self.bad.append("short")
            return
        if nh == 0:                     # hop-by-hop options (an MLD report's router alert)
            nh, n = p[0], 8 + 8 * p[1]
            p = p[n:]
        if nh == 44:                    # a fragment: held until all are there
            self.frag(src, dst, p)
            return
        if dst == NARROW and plen + 40 > 1280:
            big = struct.pack("!BBHI", 2, 0, 0, 1280) + f[14:14 + 1232]
            self.got.append(("too-big", plen))
            self.send(ip6(58, ROUTER_LL, src, big, at=2))
            return
        if not ok_sum(nh, src, dst, p):
            self.bad.append(f"checksum nh={nh}")
            return
        if nh == 58:
            self.icmp(f, src, dst, p, hops)
        elif nh == 17 and dst in OURS and struct.unpack("!H", p[2:4])[0] == 4000:
            self.got.append(("udp-back", src, p[8:]))
        elif nh == 17 and dst in OURS:
            sport, dport = struct.unpack("!HH", p[:4])
            self.got.append(("udp", dst, f[0:6]))
            if dport == 53 and dst == NAMES:
                self.dns(src, sport, p[8:])
            if dport == 9:              # nobody there: port unreachable
                self.send(ip6(58, dst, src, struct.pack("!BBHI", 1, 4, 0, 0) + f[14:14 + 1232], at=2))
            if dport == 7:
                u = struct.pack("!HHHH", 7, sport, len(p), 0) + p[8:]
                self.send(ip6(17, dst, src, u, at=6))
        elif nh == 6 and dst == ON_LINK:
            self.tcp_in(src, p)

    def dns(self, src, sport, q):
        """Every name has the address 2001:db8:1::2, and no IPv4 one."""
        end = q.index(b"\0", 12) + 5
        kind = struct.unpack("!H", q[end - 4:end - 2])[0]
        a = struct.pack("!HHHIH", 0xC00C, 28, 1, 60, 16) + ON_LINK if kind == 28 else b""
        r = q[:2] + struct.pack("!HHHHH", 0x8180, 1, 1 if a else 0, 0, 0) + q[12:end] + a
        self.got.append(("dns", kind))
        self.send(ip6(17, NAMES, src, struct.pack("!HHHH", 53, sport, 8 + len(r), 0) + r, at=6))

    def frag(self, src, dst, p):
        nh, _, off, ident = struct.unpack("!BBHI", p[:8])
        d = self.frags.setdefault(ident, {})
        d[off & ~7] = p[8:]
        if not off & 1:
            d["end"] = (off & ~7) + len(p) - 8
        whole = b"".join(d[k] for k in sorted(k for k in d if k != "end"))
        if len(p) + 40 > 1280:
            self.bad.append("a fragment longer than the path takes")
        if d.get("end") == len(whole):
            if not ok_sum(nh, src, dst, whole):
                self.bad.append("checksum of a datagram in fragments")
                return
            sport, dport = struct.unpack("!HH", whole[:4])
            self.got.append(("fragments", dst, len(whole)))
            u = struct.pack("!HHHH", 7, sport, len(whole), 0) + whole[8:]
            self.send(ip6(17, dst, src, u, at=6))

    def icmp(self, f, src, dst, p, hops):
        kind = p[0]
        if kind == 133:                 # router solicitation
            self.got.append(("rs", src, hops))
            self.ra()
        elif kind == 135 and hops == 255:   # neighbor solicitation
            target = p[8:24]
            self.got.append(("ns", target, f[0:6]))
            if target in (ROUTER_LL, ON_LINK, NAMES):
                na = struct.pack("!BBHI", 136, 0, 0, 0x60000000) + target + bytes([2, 1]) + HOST_MAC
                self.send(ip6(58, target, src, na, hops=255, at=2))
        elif kind == 136:
            self.got.append(("na", p[8:24], p[26:32] if len(p) >= 32 else b"", hops, p[4], dst))
        elif kind == 1:
            self.got.append(("unreach", src, dst, p[1], p[8:]))
        elif kind == 129:
            self.got.append(("echo-reply", src, dst, p[4:]))
        elif kind == 128 and dst in OURS:   # a ping from the guest
            self.got.append(("ping", dst, f[0:6]))
            self.send(ip6(58, dst, src, bytes([129, 0, 0, 0]) + p[4:], at=2))

    def ra(self, prefix="2001:db8:1::", over=None):
        ra = struct.pack("!BBHBBHII", 134, 0, 0, 64, 0, 1800, 0, 0)
        ra += bytes([1, 1]) + HOST_MAC
        ra += struct.pack("!BBHI", 25, 3, 0, 1800) + ipaddress.IPv6Address("2001:db8:1::53").packed   # RDNSS
        ra += struct.pack("!BBBBIII", 3, 4, 64, 0xC0, 86400, 14400, 0) + ipaddress.IPv6Address(prefix).packed
        if over:                        # a prefix that is no longer
            ra += struct.pack("!BBBBIII", 3, 4, 64, 0xC0, 0, 0, 0) + ipaddress.IPv6Address(over).packed
        self.send(ip6(58, ROUTER_LL, ALL_NODES, ra, hops=255, at=2))

    def tcp_in(self, src, p):
        sport, dport, seq, ack, off, flags, wnd = struct.unpack("!HHIIBBH", p[:16])
        data = p[(off >> 4) * 4:]
        if dport != 80:
            self.cli.append((flags, seq, ack, data))
            return
        c = self.tcp.get(sport)
        def seg(fl, s, a, body=b"", opts=b""):
            hl = 20 + len(opts)
            t = struct.pack("!HHIIBBHHH", 80, sport, s, a, (hl // 4) << 4, fl, 65535, 0, 0) + opts + body
            self.send(ip6(6, ON_LINK, src, t, at=16))
        if flags & 2:                   # SYN
            c = self.tcp[sport] = dict(rcv=seq + 1, snd=5000, buf=b"", sent=False, closed=False)
            seg(0x12, 5000, seq + 1, opts=struct.pack("!BBH", 2, 4, 1440))
            c["snd"] = 5001
            return
        if not c:
            return
        if data and seq == c["rcv"]:
            c["buf"] += data
            c["rcv"] += len(data)
        if flags & 1 and seq + len(data) == c["rcv"]:
            c["rcv"] += 1
            c["closed"] = True
        if data or flags & 1:
            seg(0x10, c["snd"], c["rcv"])
        if b"\n" in c["buf"] and not c["sent"]:
            c["sent"] = True
            body = bytes(b"0123456789abcdef"[i % 16] for i in range(3000))
            for i in range(0, 3000, 1000):
                seg(0x18, c["snd"] + i, c["rcv"], body[i:i + 1000])
            seg(0x11, c["snd"] + 3000, c["rcv"])        # FIN
            c["snd"] += 3001
            self.got.append(("tcp-served", sport))

# The ENA card is not in QEMU: it needs the build of tools/qemu-ena.
qemu_bin = "qemu-system-x86_64"
if card == "ena":
    qemu_bin = os.environ.get("QEMU_ENA", "build/qemu-ena/bin/qemu-system-x86_64")

wire = Wire()
qemu = subprocess.Popen(
    [qemu_bin, "-kernel", kernel, "-m", "128M", "-smp", "2",
     "-display", "none", "-no-reboot", "-device", "isa-debug-exit,iobase=0xf4,iosize=0x04",
     "-serial", "stdio", "-monitor", "none",
     "-drive", f"file={disk},format=raw,if=none,id=vd", "-device", "virtio-blk-pci,drive=vd",
     "-netdev", f"dgram,id=n0,local.type=inet,local.host=127.0.0.1,local.port={wire.guest_port},"
                f"remote.type=inet,remote.host=127.0.0.1,remote.port={wire.port}",
     "-device", f"{card},netdev=n0,mac=52:54:00:12:34:56"],
    stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
out = b""
fails = 0

def pump(wait=0.02):
    global out
    wire.poll(wait)
    while True:
        r, _, _ = select.select([qemu.stdout], [], [], 0)
        if not r:
            break
        chunk = qemu.stdout.read1(4096)
        if not chunk:
            break
        out += chunk

def until(cond, secs):
    end = time.time() + secs
    while time.time() < end:
        if cond():
            return True
        pump()
    return cond()

def type_line(line):
    qemu.stdin.write(line.encode() + b"\r")
    qemu.stdin.flush()

def check(ok, what):
    global fails
    print(("ok  " if ok else "FAIL"), what, flush=True)
    fails += not ok

check(until(lambda: b"bastios> " in out, 60), f"boots with its card ({card}) on this script's wire")
check(until(lambda: any(g[0] == "rs" for g in wire.got), 10), "sends a router solicitation")
rs = [g for g in wire.got if g[0] == "rs"]
check(rs and rs[0][1] == GUEST_LL and rs[0][2] == 255, "from its link-local address (EUI-64 of its MAC), hop limit 255")

# The script asks for the guest's MAC, then pings both its addresses.
until(lambda: False, 0.5)
ns = struct.pack("!BBHI", 135, 0, 0, 0) + GUEST_GL + bytes([1, 1]) + HOST_MAC
snm = ipaddress.IPv6Address("ff02::1:ff12:3456").packed
wire.send(ip6(58, ROUTER_LL, snm, ns, hops=255, at=2))
check(until(lambda: any(g[0] == "na" and g[1] == GUEST_GL and g[2] == GUEST_MAC and g[3] == 255 for g in wire.got), 5),
      "answers a neighbor solicitation for its global address with its MAC")
# Duplicate address detection by another node (RFC 4861 7.2.4), once the guest
# is done with its own (a probe for the same address before that is another
# node with the same claim, and the guest would give it up): a solicitation
# from :: for its address is answered to all nodes, Solicited flag clear. One
# with a code other than 0 is ignored (RFC 4861 7.1.1).
until(lambda: False, 1.5)
before = len(wire.got)
dad = struct.pack("!BBHI", 135, 0, 0, 0) + GUEST_LL
wire.send(ip6(58, bytes(16), snm, dad, hops=255, at=2))
check(until(lambda: any(g[0] == "na" and g[1] == GUEST_LL and g[5] == ALL_NODES and g[4] & 0x40 == 0 and g[4] & 0x20
                        for g in wire.got[before:]), 5),
      "answers a duplicate address detection probe to all nodes, Solicited flag clear")
before = len(wire.got)
bad = struct.pack("!BBHI", 135, 1, 0, 0) + GUEST_GL + bytes([1, 1]) + HOST_MAC
wire.send(ip6(58, ROUTER_LL, snm, bad, hops=255, at=2))
until(lambda: False, 1)
check(not any(g[0] == "na" for g in wire.got[before:]), "ignores a neighbor solicitation with a code other than 0")
for name, src, dst in (("global", ON_LINK, GUEST_GL), ("link-local", ROUTER_LL, GUEST_LL)):
    echo = struct.pack("!BBHHH", 128, 0, 0, 0x6262, 1) + b"bastios ipv6 ping"
    wire.send(ip6(58, src, dst, echo, at=2))
    check(until(lambda: any(g[0] == "echo-reply" and g[1] == dst and g[2] == src and g[3] == b"\x62\x62\x00\x01bastios ipv6 ping"
                            for g in wire.got), 5), f"answers a ping to its {name} address")

# Extension headers (RFC 8200 4): a ping that carries a hop-by-hop options
# header is answered, and so is one behind a routing header with no segments
# left; a routing header with segments left is not.
def with_ext(frame, ext, nh):
    """frame (from ip6) with the extension headers ext in front of its payload."""
    hdr = bytearray(frame[14:54])
    hdr[4:6] = struct.pack("!H", struct.unpack("!H", hdr[4:6])[0] + len(ext))
    hdr[6] = nh
    return frame[:14] + bytes(hdr) + ext + frame[54:]
hbh = bytes([58, 0, 1, 4, 0, 0, 0, 0])
rt0 = bytes([58, 0, 0, 0, 0, 0, 0, 0])
rt1 = bytes([58, 0, 0, 1, 0, 0, 0, 0])
for name, ext, nh, want in (("hop-by-hop options", hbh, 0, True), ("a routing header with no segments left", rt0, 43, True),
                            ("a routing header with segments left", rt1, 43, False)):
    echo = struct.pack("!BBHHH", 128, 0, 0, 0x7272 + nh, 1) + b"ext hdr ping"
    before = len(wire.got)
    wire.send(with_ext(ip6(58, ON_LINK, GUEST_GL, echo, at=2), ext, nh))
    got = until(lambda: any(g[0] == "echo-reply" and g[3][:2] == struct.pack("!H", 0x7272 + nh) for g in wire.got[before:]), 3)
    check(got == want, f"a ping behind {name} is {'answered' if want else 'ignored'}")

mark = len(out)
type_line("ash")
until(lambda: b"# " in out[mark:], 20)
mark = len(out)
type_line("cat /etc/resolv.conf")
until(lambda: b"# " in out[mark:], 10)
check(b"nameserver 2001:db8:1:0:0:0:0:53" in out[mark:], "the router advertisement's name server is in /etc/resolv.conf")
mark = len(out)
type_line("/disk/ipv6probe")
done = until(lambda: b"done " in out[mark:], 90)
text = out[mark:].decode(errors="replace").replace("\r", "")
for line in text.split("\n"):
    if line.startswith("ok ") or line.startswith("FAIL "):
        check(line.startswith("ok "), "guest: " + line.split(" ", 1)[1])
check(done and "done 0" in text, "the guest program finished with every check passing")
if not done or os.environ.get("V6DEBUG"):
    print(text[-2000:])
check(any(g[0] == "ns" and g[1] == ON_LINK for g in wire.got), "asked for a neighbor's MAC before sending to it")
off = [g for g in wire.got if g[0] == "udp" and g[1] == OFF_LINK]
check(off and all(g[2] == HOST_MAC for g in off), "sent off-link traffic to the router's MAC")
check(any(g[0] == "tcp-served" for g in wire.got), "TCP reached the server over IPv6")

# The script as a client of the guest's dual-stack servers (9001 UDP, 9002 TCP).
mark = len(out)
type_line("/disk/ipv6probe serve &")
ready = until(lambda: b"ready" in out[mark:], 60)
text = out[mark:].decode(errors="replace").replace("\r", "")
for line in text.split("\n"):
    if line.startswith("ok ") or line.startswith("FAIL "):
        check(line.startswith("ok "), "guest: " + line.split(" ", 1)[1])
check(ready, "the servers are listening")
u = struct.pack("!HHHH", 4000, 9001, 8 + 5, 0) + b"hello"
wire.send(ip6(17, ON_LINK, GUEST_GL, u, at=6))
check(until(lambda: any(g[0] == "udp-back" for g in wire.got), 5), "a dual-stack UDP socket answers an IPv6 peer")
u = struct.pack("!HHHH", 4002, 9999, 8 + 3, 0) + b"abc"
wire.send(ip6(17, ON_LINK, GUEST_GL, u, at=6))
check(until(lambda: any(g[0] == "unreach" and g[1] == GUEST_GL and g[2] == ON_LINK and g[3] == 4
                        and g[4][40:46] == u[:6] for g in wire.got), 5),
      "a datagram to a closed port is answered with destination unreachable (port) quoting it")
# An IPv4 packet from 240.0.0.0/8, where the stack keeps IPv6 peers, is not one
# from such a peer: nobody hears of it.
tok = bytes([0xF0, 0, 0, 1])
v4 = struct.pack("!BBHHHBBH", 0x45, 0, 33, 1, 0, 64, 17, 0) + tok + bytes([10, 0, 2, 15])
v4 = v4[:10] + struct.pack("!H", csum(v4)) + v4[12:]
before = len(wire.got)
wire.send(GUEST_MAC + HOST_MAC + b"\x08\x00" + v4 + struct.pack("!HHHH", 4000, 9001, 13, 0) + b"forge" + bytes(13))
until(lambda: False, 1)
check(not any(g[0] == "udp-back" for g in wire.got[before:]), "an IPv4 packet from 240.0.0.0/8 is not taken for an IPv6 peer's")
def tseg(fl, s, a, body=b""):
    t = struct.pack("!HHIIBBHHH", 4001, 9002, s, a, 5 << 4, fl, 65535, 0, 0) + body
    wire.send(ip6(6, ON_LINK, GUEST_GL, t, at=16))
tseg(0x02, 1000, 0)
check(until(lambda: any(c[0] & 0x12 == 0x12 for c in wire.cli), 5), "a dual-stack listener accepts an IPv6 connection")
syn = [c for c in wire.cli if c[0] & 0x12 == 0x12]
if syn:
    tseg(0x18, 1001, syn[0][1] + 1, b"hi\n")
    until(lambda: any(c[3] for c in wire.cli), 5)
    reply = b"".join(c[3] for c in wire.cli if c[3])
    check(reply == b"peer 2001:db8:1::2 port 4001 own 2001:db8:1:0:5054:ff:fe12:3456\n",
          f"getpeername and getsockname of the accepted connection are IPv6 ({reply!r})")

# A redirect (RFC 4861 8) from the router: 2001:db8:97::4 is on the link after all.
MOVED = ipaddress.IPv6Address("2001:db8:97::4").packed
def ping_moved():
    mark = len(out)
    type_line("/disk/ipv6probe ping 2001:db8:97::4 &")
    until(lambda: b"sent" in out[mark:], 20)
    until(lambda: False, 0.5)
before = len(wire.got)
ping_moved()
check(not any(g[0] == "ns" and g[1] == MOVED for g in wire.got[before:]), "an address behind the router is not asked for on the link")
red = struct.pack("!BBHI", 137, 0, 0, 0) + MOVED + MOVED + bytes([2, 1]) + HOST_MAC
wire.send(ip6(58, ON_LINK, GUEST_GL, red, hops=255, at=2))         # not from the router: ignored
before = len(wire.got)
ping_moved()
check(not any(g[0] == "ns" and g[1] == MOVED for g in wire.got[before:]), "a redirect from another node than the router is ignored")
red = struct.pack("!BBHI", 137, 0, 0, 0) + MOVED + MOVED
wire.send(ip6(58, ROUTER_LL, GUEST_GL, red, hops=255, at=2))
until(lambda: False, 0.3)
before = len(wire.got)
ping_moved()
check(any(g[0] == "ns" and g[1] == MOVED for g in wire.got[before:]), "after the router's redirect it is")

# A router advertisement with another prefix: a netlink listener in the IPv6
# address and route groups hears the old route go, the old address deprecated and the new ones come.
mark = len(out)
type_line("/disk/ipv6probe rtnl &")
ready = until(lambda: b"ready" in out[mark:], 30)
check(ready, "the rtnetlink listener is up")
wire.ra("2001:db8:2::", over="2001:db8:1::")
done = until(lambda: b"done " in out[mark:], 30)
text = out[mark:].decode(errors="replace").replace("\r", "")
for line in text.split("\n"):
    if line.startswith("ok ") or line.startswith("FAIL "):
        check(line.startswith("ok "), "guest: " + line.split(" ", 1)[1])
check(done and "done 0" in text, "the rtnetlink listener finished with every check passing")

ping = [g for g in wire.got if g[0] == "ping" and g[1] == OFF_LINK]
check(ping and all(g[2] == HOST_MAC for g in ping), "sent a ping to an off-link host to the router's MAC")
check(not wire.bad, f"every frame from the guest had a right checksum {wire.bad[:3]}")

qemu.kill()
qemu.wait()
print(f"---- {fails} failed ----")
sys.exit(1 if fails else 0)
PY
