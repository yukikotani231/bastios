/* TUN devices (/dev/net/tun) the way user-space VPNs use them: a program
 * makes an interface, reads the packets the kernel routes to it and writes
 * others in, plain ones and ones behind a virtio_net_hdr (wireguard-go's
 * way: a checksum left to the kernel, and TCP segments longer than the
 * MTU). Routes through the device, longest prefix first. All of it happens in a
 * network namespace of its own. The constants are spelled out: the C
 * library's headers lack linux/if_tun.h and linux/netlink.h. */
#define _GNU_SOURCE
#include "compat.h"
#include <arpa/inet.h>
#include <fcntl.h>
#include <net/if.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sched.h>
#include <stdint.h>
#include <sys/epoll.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <sys/wait.h>

#define TUNSETIFF_ 0x400454ca
#define TUNSETPERSIST_ 0x400454cb
#define TUNGETFEATURES_ 0x800454cf
#define TUNSETOFFLOAD_ 0x400454d0
#define TUNGETIFF_ 0x800454d2
#define TUNGETVNETHDRSZ_ 0x800454d7
#define IFF_TUN_ 1
#define IFF_NO_PI_ 0x1000
#define IFF_VNET_HDR_ 0x4000
#define NLM_F_REQUEST 1
#define NLM_F_ACK 4
#define NLM_F_DUMP 0x300
#define NLM_F_REPLACE 0x100
#define NLM_F_EXCL 0x200
#define NLM_F_CREATE 0x400
#define NLMSG_ERROR 2
#define NLMSG_DONE 3
#define RTM_NEWLINK 16
#define RTM_GETLINK 18
#define RTM_NEWADDR 20
#define RTM_NEWROUTE 24
#define RTM_DELROUTE 25
#define RTM_GETROUTE 26

struct nlh { uint32_t len; uint16_t type, flags; uint32_t seq, pid; };
struct nla { uint16_t len, type; };
struct ifinfo { uint8_t family, pad; uint16_t type; int32_t index; uint32_t flags, change; };
struct ifaddrm { uint8_t family, prefixlen, flags, scope; uint32_t index; };
struct rtm { uint8_t family, dst_len, src_len, tos, table, protocol, scope, type; uint32_t flags; };
struct vnet { uint8_t flags, gso; uint16_t hdr_len, gso_size, csum_start, csum_offset; };

static char nb[1024], rbuf[16384];
static struct nlh *h = (void *)nb;
static int nl;                          /* a NETLINK_ROUTE socket */

static void start(int type, int flags, const void *body, int blen) {
    memset(nb, 0, sizeof nb);
    h->len = sizeof *h + blen;
    h->type = type;
    h->flags = flags | NLM_F_REQUEST;
    memcpy(nb + sizeof *h, body, blen);
}
static void put(int type, const void *d, int len) {
    struct nla *a = (void *)(nb + h->len);
    a->type = type;
    a->len = sizeof *a + len;
    memcpy(a + 1, d, len);
    h->len += (a->len + 3) & ~3u;
}
/* Sends the request: 0, or -errno from the answer. */
static int ask(void) {
    if (send(nl, nb, h->len, 0) != (ssize_t)h->len) return -1000;
    if (recv(nl, rbuf, sizeof rbuf, 0) < 16) return -1001;
    struct nlh *r = (void *)rbuf;
    return r->type == NLMSG_ERROR ? *(int *)(rbuf + 16) : 0;
}
static int addr(int index, const char *ip, int plen) {
    struct ifaddrm a = {.family = 2, .prefixlen = plen, .index = index};
    uint32_t v = inet_addr(ip);
    start(RTM_NEWADDR, NLM_F_CREATE | NLM_F_EXCL | NLM_F_ACK, &a, sizeof a);
    put(2, &v, 4);                      /* IFA_LOCAL */
    put(1, &v, 4);                      /* IFA_ADDRESS */
    return ask();
}
/* A route to ip/plen through device index (0: unsaid) and gateway gw (NULL:
 * on the link). */
static int route(int type, int flags, const char *ip, int plen, int index, const char *gw) {
    struct rtm m = {.family = 2, .dst_len = plen, .table = 254, .protocol = 4, .type = 1};
    if (!gw) m.scope = 253;
    if (type == RTM_DELROUTE) m.scope = 255;
    uint32_t v = inet_addr(ip);
    start(type, flags | NLM_F_ACK, &m, sizeof m);
    if (plen) put(1, &v, 4);            /* RTA_DST */
    if (index) put(4, &index, 4);       /* RTA_OIF */
    if (gw) { v = inet_addr(gw); put(5, &v, 4); }   /* RTA_GATEWAY */
    return ask();
}
/* Is there a route to ip/plen out of device index in the dump? */
static int route_listed(const char *ip, int plen, int index) {
    struct rtm m = {.family = 2};
    uint32_t v = inet_addr(ip);
    int hit = 0;
    start(RTM_GETROUTE, NLM_F_DUMP, &m, sizeof m);
    if (send(nl, nb, h->len, 0) < 0) return -1;
    for (;;) {
        int n = recv(nl, rbuf, sizeof rbuf, 0);
        if (n < 16) return -1;
        for (int at = 0; at + 16 <= n;) {
            struct nlh *r = (void *)(rbuf + at);
            if (r->type == NLMSG_DONE) return hit;
            struct rtm *t = (void *)(r + 1);
            int dst = 0, oif = 0;
            for (int o = 28; o + 4 <= (int)r->len;) {
                struct nla *a = (void *)(rbuf + at + o);
                if (a->len < 4) break;
                if (a->type == 1) memcpy(&dst, a + 1, 4);
                if (a->type == 4) memcpy(&oif, a + 1, 4);
                o += (a->len + 3) & ~3;
            }
            if (t->table == 254 && t->dst_len == plen && (uint32_t)dst == v && oif == index) hit = 1;
            at += (r->len + 3) & ~3;
        }
    }
}
/* The device type and flags of link index. */
static int link_type(int index, unsigned *flags) {
    struct ifinfo i = {.index = index};
    start(RTM_GETLINK, 0, &i, sizeof i);
    if (ask() != 0) return -1;
    struct ifinfo *r = (void *)(rbuf + 16);
    *flags = r->flags;
    return r->type;
}

static int ctl;                         /* any socket, for the interface ioctls */
static int tun_open(const char *name, int flags, char out[IFNAMSIZ]) {
    int fd = open("/dev/net/tun", O_RDWR | O_CLOEXEC);
    if (fd < 0) return -1;
    struct ifreq r = {0};
    strcpy(r.ifr_name, name);
    r.ifr_flags = flags;
    if (ioctl(fd, TUNSETIFF_, &r) != 0) {
        int e = errno;
        close(fd);
        errno = e;
        return -1;
    }
    if (out) strcpy(out, r.ifr_name);
    return fd;
}
static int updown(const char *name, int up) {
    struct ifreq r = {0};
    strcpy(r.ifr_name, name);
    if (ioctl(ctl, SIOCGIFFLAGS, &r) != 0) return -1;
    r.ifr_flags = up ? r.ifr_flags | IFF_UP : r.ifr_flags & ~IFF_UP;
    return ioctl(ctl, SIOCSIFFLAGS, &r);
}
static int mtu(const char *name, int set) {
    struct ifreq r = {0};
    strcpy(r.ifr_name, name);
    r.ifr_mtu = set;
    if (ioctl(ctl, set ? SIOCSIFMTU : SIOCGIFMTU, &r) != 0) return -errno;
    return set ? 0 : r.ifr_mtu;
}

static unsigned sum(const void *p, int n, unsigned s) {
    const uint8_t *b = p;
    for (int i = 0; i + 1 < n; i += 2) s += b[i] << 8 | b[i + 1];
    if (n & 1) s += b[n - 1] << 8;
    while (s >> 16) s = (s & 65535) + (s >> 16);
    return s;
}
static void w16(uint8_t *p, unsigned v) { p[0] = v >> 8; p[1] = v; }
static void w32(uint8_t *p, unsigned v) { w16(p, v >> 16); w16(p + 2, v); }
static unsigned r16(const uint8_t *p) { return p[0] << 8 | p[1]; }
static unsigned r32(const uint8_t *p) { return r16(p) << 16 | r16(p + 2); }
/* The sum of the pseudo-header of the packet at p, for l bytes of proto. */
static unsigned pseudo(const uint8_t *p, int l) { return sum(p + 12, 8, p[9] + l); }

/* An IPv4 header at p for tot bytes in all. */
static void ip4(uint8_t *p, int tot, int proto, const char *src, const char *dst) {
    memset(p, 0, 20);
    p[0] = 0x45;
    w16(p + 2, tot);
    p[8] = 64;
    p[9] = proto;
    uint32_t v = inet_addr(src);
    memcpy(p + 12, &v, 4);
    v = inet_addr(dst);
    memcpy(p + 16, &v, 4);
    w16(p + 10, 65535 - sum(p, 20, 0));
}
/* A UDP packet at p with the n bytes at d; its length. */
static int udp4(uint8_t *p, const char *src, int sp, const char *dst, int dp, const void *d, int n) {
    ip4(p, 28 + n, 17, src, dst);
    w16(p + 20, sp);
    w16(p + 22, dp);
    w16(p + 24, 8 + n);
    w16(p + 26, 0);
    memcpy(p + 28, d, n);
    w16(p + 26, 65535 - sum(p + 20, 8 + n, pseudo(p, 8 + n)));
    return 28 + n;
}
/* A TCP segment at p with n bytes of data already at p + 40; its length. */
static int tcp4(uint8_t *p, const char *src, int sp, const char *dst, int dp, unsigned seq, unsigned ack, int flags, int n) {
    ip4(p, 40 + n, 6, src, dst);
    memset(p + 20, 0, 20);
    w16(p + 20, sp);
    w16(p + 22, dp);
    w32(p + 24, seq);
    w32(p + 28, ack);
    p[32] = 5 << 4;
    p[33] = flags;
    w16(p + 34, 65535);
    w16(p + 36, 65535 - sum(p + 20, 20 + n, pseudo(p, 20 + n)));
    return 40 + n;
}
/* Is the packet of n bytes whole, with both checksums right? */
static int sound(const uint8_t *p, int n) {
    if (n < 20 || p[0] != 0x45 || (int)r16(p + 2) != n || sum(p, 20, 0) != 65535) return 0;
    if (p[9] == 1) return sum(p + 20, n - 20, 0) == 65535;
    return sum(p + 20, n - 20, pseudo(p, n - 20)) == 65535;
}
/* The next IPv4 packet of protocol proto from fd (after skip header bytes)
 * within two seconds: its length, or 0. A host sends others unasked
 * (IPv6 router solicitations, IGMP). */
static int next(int fd, int skip, uint8_t *p, int size, int proto) {
    static uint8_t b[70000];
    for (int k = 0; k < 50; k++) {
        struct pollfd f = {fd, POLLIN, 0};
        if (poll(&f, 1, 2000) != 1) return 0;
        int n = read(fd, b, sizeof b) - skip;
        if (n >= 20 && b[skip] >> 4 == 4 && b[skip + 9] == proto) {
            if (n > size) n = size;
            memcpy(p, b + skip, n);
            return n;
        }
    }
    return 0;
}
static struct sockaddr_in sa(const char *ip, int port) {
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons(port)};
    a.sin_addr.s_addr = inet_addr(ip);
    return a;
}
static int bound(int type, const char *ip, int port) {
    int s = socket(AF_INET, type | SOCK_CLOEXEC, 0);
    struct sockaddr_in a = sa(ip, port);
    struct timeval tv = {5, 0};
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    if (bind(s, (void *)&a, sizeof a) != 0) return -1;
    if (type == SOCK_STREAM && listen(s, 5) != 0) return -1;
    return s;
}
static int sendto_(int s, const char *ip, int port, const void *d, int n) {
    struct sockaddr_in a = sa(ip, port);
    return sendto(s, d, n, 0, (void *)&a, sizeof a);
}
/* Nothing comes in on s within a moment. */
static int quiet(int s) {
    struct pollfd f = {s, POLLIN, 0};
    return poll(&f, 1, 200) == 0;
}

/* The far end of one TCP connection to port 7 of 10.77.0.1, over a device
 * whose packets follow skip header bytes: opens it. The next sequence
 * numbers, ours and theirs, and the MSS it was told. */
static unsigned my_seq, my_ack, my_mss;
static int far_open(int fd, int skip, int sport) {
    uint8_t p[2048] = {0}, q[2048];
    my_seq = 1000;
    int n = tcp4(p + skip, "10.77.0.2", sport, "10.77.0.1", 7, my_seq, 0, 2, 0);
    if (write(fd, p, skip + n) != skip + n) return -1;
    for (int k = 0; k < 10; k++) {
        n = next(fd, skip, q, sizeof q, 6);
        if (n >= 40 && (int)r16(q + 22) == sport && (q[33] & 0x12) == 0x12) break;
        n = 0;
    }
    if (n < 40 || !sound(q, n)) return -2;
    my_mss = 0;
    for (int o = 40; o + 4 <= 20 + (q[32] >> 4) * 4;) {
        if (q[o] == 2) { my_mss = r16(q + o + 2); break; }
        o += q[o] == 1 ? 1 : q[o + 1] ? q[o + 1] : 40;
    }
    my_seq++;
    my_ack = r32(q + 24) + 1;
    memset(p, 0, skip);
    n = tcp4(p + skip, "10.77.0.2", sport, "10.77.0.1", 7, my_seq, my_ack, 0x10, 0);
    return write(fd, p, skip + n) == skip + n ? 0 : -3;
}

int main(void) {
    setup();
    char name[IFNAMSIZ] = "", name2[IFNAMSIZ] = "";
    uint8_t p[2048], q[2048];
    unsigned fl = 0;
    int r = unshare(CLONE_NEWNET);
    EXPECT("a network namespace of its own", r == 0);
    nl = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, 0);
    ctl = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);

    int fd = open("/dev/net/tun", O_RDWR);
    r = fd < 0 ? -1 : ioctl(fd, TUNGETFEATURES_, &fl);
    EXPECT("TUNGETFEATURES has IFF_TUN, IFF_NO_PI and IFF_VNET_HDR", r == 0 && (fl & 0x5001) == 0x5001);
    r = read(fd, p, sizeof p);
    int e = errno;
    EXPECT("a read before TUNSETIFF is EBADFD", r == -1 && e == EBADFD);
    close(fd);
    fd = tun_open("tun%d", IFF_TUN_ | IFF_NO_PI_, name);
    EXPECT("TUNSETIFF makes tun0", fd >= 0 && strcmp(name, "tun0") == 0);
    struct ifreq ir = {0};
    r = ioctl(fd, TUNGETIFF_, &ir);
    EXPECT("TUNGETIFF tells its name and flags", r == 0 && strcmp(ir.ifr_name, "tun0") == 0 && (ir.ifr_flags & 0x5003) == 0x1001);
    r = tun_open("tun0", IFF_TUN_ | IFF_NO_PI_, NULL);
    e = errno;
    EXPECT("a second description of it is EBUSY", r == -1 && e == EBUSY);
    int ix = if_nametoindex("tun0");
    r = link_type(ix, &fl);
    EXPECT("the link has no link-layer type, is point to point and does no ARP",
           r == 65534 && (fl & (IFF_POINTOPOINT | IFF_NOARP | IFF_BROADCAST | IFF_UP)) == (IFF_POINTOPOINT | IFF_NOARP));
    int n = udp4(p, "10.77.0.2", 9, "10.77.0.1", 9, "x", 1);
    r = write(fd, p, n);
    e = errno;
    EXPECT("a write while it is down is EIO", r == -1 && e == EIO);
    r = addr(ix, "10.77.0.1", 24);
    if (r == 0) r = updown("tun0", 1);
    EXPECT("an address, and up", r == 0);
    r = mtu("tun0", 1280);
    EXPECT("SIOCSIFMTU sets the MTU", r == 0 && mtu("tun0", 0) == 1280);
    r = write(fd, p, 0);
    e = errno;
    EXPECT("a write of nothing while it is up is EINVAL", r == -1 && e == EINVAL);

    int u = bound(SOCK_DGRAM, "0.0.0.0", 5000);
    sendto_(u, "10.77.0.2", 9000, "hello", 5);
    n = next(fd, 0, q, sizeof q, 17);
    EXPECT("a datagram sent to its subnet is read, whole and with its checksums",
           sound(q, n) && n == 33 && r32(q + 12) == 0x0A4D0001 && r32(q + 16) == 0x0A4D0002 && r16(q + 20) == 5000 && r16(q + 22) == 9000 && !memcmp(q + 28, "hello", 5));
    n = udp4(p, "10.77.0.2", 9000, "10.77.0.1", 5000, "world!", 6);
    r = write(fd, p, n);
    struct sockaddr_in from = {0};
    socklen_t fromlen = sizeof from;
    int g = recvfrom(u, q, sizeof q, 0, (void *)&from, &fromlen);
    EXPECT("one written is received, from the address in it",
           r == n && g == 6 && !memcmp(q, "world!", 6) && from.sin_addr.s_addr == inet_addr("10.77.0.2") && from.sin_port == htons(9000));
    struct iovec v[3] = {{p, 20}, {p + 20, 8}, {p + 28, 6}};
    r = writev(fd, v, 3);
    g = recv(u, q, sizeof q, 0);
    EXPECT("writev takes its buffers as one packet", r == n && g == 6);
    p[33] ^= 1;
    r = write(fd, p, n);
    EXPECT("one with a wrong UDP checksum is dropped", r == n && quiet(u));

    memset(p, 0, sizeof p);
    ip4(p, 48, 1, "10.77.0.2", "10.77.0.1");
    p[20] = 8;
    w16(p + 24, 77);
    memset(p + 28, 'e', 20);
    w16(p + 22, 65535 - sum(p + 20, 28, 0));
    r = write(fd, p, 48);
    n = next(fd, 0, q, sizeof q, 1);
    EXPECT("a ping written in is answered", r == 48 && n == 48 && sound(q, n) && q[20] == 0 && r16(q + 24) == 77 && r32(q + 16) == 0x0A4D0002);

    r = 0;
    n = udp4(p, "127.0.0.1", 9000, "10.77.0.1", 5000, "a", 1);
    r += write(fd, p, n) == n;
    n = udp4(p, "10.77.0.1", 9000, "10.77.0.1", 5000, "b", 1);
    r += write(fd, p, n) == n;
    n = udp4(p, "10.77.0.2", 9000, "127.0.0.1", 5000, "c", 1);
    r += write(fd, p, n) == n;
    EXPECT("packets from or to 127.0.0.1, or from its own address, are dropped", r == 3 && quiet(u));

    fcntl(fd, F_SETFL, O_NONBLOCK);
    while (read(fd, q, sizeof q) > 0) {}
    r = read(fd, q, sizeof q);
    e = errno;
    EXPECT("O_NONBLOCK reads back, and an empty device is EAGAIN", (fcntl(fd, F_GETFL) & O_NONBLOCK) && r == -1 && e == EAGAIN);
    int ep = epoll_create1(0);
    struct epoll_event ev = {.events = EPOLLIN | EPOLLOUT | EPOLLRDHUP | EPOLLET}, got;
    epoll_ctl(ep, EPOLL_CTL_ADD, fd, &ev);
    int e1 = epoll_wait(ep, &got, 1, 1000) == 1 && got.events == EPOLLOUT;
    int e2 = epoll_wait(ep, &got, 1, 100);
    sendto_(u, "10.77.0.2", 9000, "again", 5);
    int e3 = epoll_wait(ep, &got, 1, 1000) == 1 && (got.events & EPOLLIN);
    int e4 = epoll_wait(ep, &got, 1, 100);
    EXPECT("an edge-triggered entry on it is reported once per packet", e1 && e2 == 0 && e3 && e4 == 0);
    close(ep);
    fcntl(fd, F_SETFL, 0);
    while (!quiet(fd)) r = read(fd, q, sizeof q);
    pid_t c = fork();
    if (c == 0) {
        usleep(300000);
        sendto_(u, "10.77.0.2", 9000, "late", 4);
        _exit(0);
    }
    r = read(fd, q, sizeof q);
    waitpid(c, NULL, 0);
    EXPECT("a blocking read waits for a packet", r == 32 && !memcmp(q + 28, "late", 4));

    /* A datagram longer than the MTU. */
    char big[1400];
    for (int i = 0; i < 1400; i++) big[i] = i * 7;
    int pm = 0;                         /* IP_PMTUDISC_DONT */
    setsockopt(u, IPPROTO_IP, 10, &pm, sizeof pm);
    r = sendto_(u, "10.77.0.2", 9000, big, 1400);
    int n1 = next(fd, 0, p, sizeof p, 17), n2 = next(fd, 0, q, sizeof q, 17);
    EXPECT("a datagram longer than the MTU goes in fragments",
           r == 1400 && n1 > 28 && n1 <= 1280 && n2 > 20 && n1 + n2 == 1400 + 28 + 20 && sum(p, 20, 0) == 65535 && sum(q, 20, 0) == 65535
           && (r16(p + 6) & 0x3fff) == 0x2000 && r16(q + 6) * 8 == (unsigned)n1 - 20 && r16(p + 4) == r16(q + 4)
           && !memcmp(p + 28, big, n1 - 28) && !memcmp(q + 20, big + n1 - 28, n2 - 20));

    /* TCP: this program is the far end. */
    int l = bound(SOCK_STREAM, "10.77.0.1", 7);
    r = far_open(fd, 0, 4000);
    EXPECT("a TCP connection opens, told an MSS that fits the MTU", r == 0 && my_mss == 1240);
    int s = accept(l, NULL, NULL);
    struct timeval tv = {5, 0};
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    memcpy(p + 40, "abcde", 5);
    n = tcp4(p, "10.77.0.2", 4000, "10.77.0.1", 7, my_seq, my_ack, 0x18, 5);
    p[41] ^= 1;
    r = write(fd, p, n);
    int bad = quiet(s);
    p[41] ^= 1;
    r += write(fd, p, n);
    g = recv(s, q, sizeof q, 0);
    EXPECT("a segment with a wrong checksum is dropped, and the right one taken", bad && r == 2 * n && g == 5 && !memcmp(q, "abcde", 5));
    close(s);

    /* Routes. */
    r = route(RTM_NEWROUTE, NLM_F_CREATE | NLM_F_EXCL, "10.99.0.0", 16, ix, NULL);
    while (!quiet(fd)) g = read(fd, q, sizeof q);
    sendto_(u, "10.99.1.2", 9000, "route", 5);
    n = next(fd, 0, q, sizeof q, 17);
    EXPECT("a route sends another subnet's packets to it", r == 0 && n == 33 && r32(q + 16) == 0x0A630102 && r32(q + 12) == 0x0A4D0001);
    r = route(RTM_NEWROUTE, NLM_F_CREATE | NLM_F_EXCL, "10.99.0.0", 16, ix, NULL);
    EXPECT("the same route again is EEXIST", r == -EEXIST);
    r = route(RTM_NEWROUTE, NLM_F_CREATE | NLM_F_REPLACE, "10.99.0.0", 16, ix, NULL);
    EXPECT("unless it is to be replaced", r == 0);
    r = route(RTM_NEWROUTE, NLM_F_CREATE, "10.99.1.0", 16, ix, NULL);
    EXPECT("a prefix with host bits is EINVAL", r == -EINVAL);
    r = route(RTM_NEWROUTE, NLM_F_CREATE, "10.98.0.0", 16, 0, "10.55.0.1");
    EXPECT("a gateway nobody can reach is ENETUNREACH", r == -ENETUNREACH);
    r = route_listed("10.99.0.0", 16, ix);
    EXPECT("a dump lists it", r == 1);
    int fd2 = tun_open("vpn0", IFF_TUN_ | IFF_NO_PI_ | IFF_VNET_HDR_, name2);
    int ix2 = if_nametoindex("vpn0");
    r = fd2 < 0 ? -1 : addr(ix2, "10.88.0.1", 32);
    if (r == 0) r = updown("vpn0", 1);
    if (r == 0) r = route(RTM_NEWROUTE, NLM_F_CREATE, "10.99.1.2", 32, ix2, NULL);
    while (!quiet(fd2)) g = read(fd2, q, sizeof q);
    sendto_(u, "10.99.1.2", 9000, "one", 3);
    sendto_(u, "10.99.1.3", 9000, "more", 4);
    int m1 = next(fd2, 10, p, sizeof p, 17), m2 = next(fd, 0, q, sizeof q, 17);
    EXPECT("the longest prefix wins", r == 0 && m1 == 31 && r32(p + 16) == 0x0A630102 && r32(p + 12) == 0x0A580001 && m2 == 32 && r32(q + 16) == 0x0A630103);
    r = route(RTM_DELROUTE, 0, "10.99.1.2", 32, 0, NULL);
    sendto_(u, "10.99.1.2", 9000, "back", 4);
    n = next(fd, 0, q, sizeof q, 17);
    EXPECT("without it the shorter one does", r == 0 && n == 32 && r32(q + 16) == 0x0A630102);
    r = route(RTM_DELROUTE, 0, "10.99.1.2", 32, 0, NULL);
    EXPECT("deleting it again is ESRCH", r == -ESRCH);
    updown("tun0", 0);
    r = route_listed("10.99.0.0", 16, ix);
    EXPECT("a link that goes down takes its routes with it", r == 0);
    close(fd);
    r = if_nametoindex("tun0");
    EXPECT("the interface goes with the last descriptor", r == 0);

    /* With a virtio_net_hdr. */
    memset(&ir, 0, sizeof ir);
    int hz = 0;
    r = ioctl(fd2, TUNGETIFF_, &ir);
    if (r == 0) r = ioctl(fd2, TUNGETVNETHDRSZ_, &hz);
    if (r == 0) r = ioctl(fd2, TUNSETOFFLOAD_, 7);   /* CSUM, TSO4, TSO6 */
    EXPECT("a device with IFF_VNET_HDR and offloads", r == 0 && (ir.ifr_flags & 0x5003) == 0x5001 && hz == 10);
    if (addr(ix2, "10.77.0.1", 24) != 0) {           /* one address per interface here */
        close(fd2);
        fd2 = tun_open("vpn0", IFF_TUN_ | IFF_NO_PI_ | IFF_VNET_HDR_, name2);
        ix2 = if_nametoindex("vpn0");
        addr(ix2, "10.77.0.1", 24);
        updown("vpn0", 1);
    }
    mtu("vpn0", 1280);
    ioctl(fd2, TUNSETOFFLOAD_, 0);      /* what is read is whole again, so that it can be checked */
    struct vnet vh = {.flags = 1, .csum_start = 20, .csum_offset = 6};
    n = udp4(p, "10.77.0.2", 9000, "10.77.0.1", 5000, "partial", 7);
    w16(p + 26, pseudo(p, 15));
    struct iovec w[3] = {{&vh, 10}, {p, 20}, {p + 20, n - 20}};
    r = writev(fd2, w, 3);
    g = recv(u, q, sizeof q, 0);
    EXPECT("the kernel finishes a checksum left to it", r == n + 10 && g == 7 && !memcmp(q, "partial", 7));
    r = far_open(fd2, 10, 4001);
    s = accept(l, NULL, NULL);
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    static uint8_t gso[40 + 50000], in[60000];
    for (int i = 0; i < 50000; i++) gso[40 + i] = i * 31 >> 3;
    n = tcp4(gso, "10.77.0.2", 4001, "10.77.0.1", 7, my_seq, my_ack, 0x18, 50000);
    w16(gso + 36, pseudo(gso, 20 + 50000));
    struct vnet gh = {.flags = 1, .gso = 1, .hdr_len = 40, .gso_size = 1240, .csum_start = 20, .csum_offset = 16};
    struct iovec x[3] = {{&gh, 10}, {gso, 40}, {gso + 40, 50000}};
    int wr = writev(fd2, x, 3);
    int have = 0;
    while (have < 50000 && (g = recv(s, in + have, sizeof in - have, 0)) > 0) have += g;
    EXPECT("a TCP segment of 50000 bytes is cut up and received whole", r == 0 && wr == n + 10 && have == 50000 && !memcmp(in, gso + 40, 50000));
    my_seq += 50000;
    /* Read back what the server sends, acknowledging it. */
    pid_t snd = fork();
    if (snd == 0) {
        int k = 0;
        while (k < 50000 && (g = send(s, gso + 40 + k, 50000 - k, 0)) > 0) k += g;
        _exit(k == 50000 ? 0 : 1);
    }
    have = 0;
    int ok = 1;
    while (have < 50000 && ok) {
        n = next(fd2, 10, q, sizeof q, 6);
        if (n == 0) break;
        int hl = 20 + (q[32] >> 4) * 4, dl = n - hl;
        if (n > 1280) ok = 0;
        if (dl > 0 && r32(q + 24) == my_ack) {
            memcpy(in + have, q + hl, dl);
            have += dl;
            my_ack += dl;
            uint8_t a[50] = {0};
            int an = tcp4(a + 10, "10.77.0.2", 4001, "10.77.0.1", 7, my_seq, my_ack, 0x10, 0);
            if (write(fd2, a, 10 + an) != 10 + an) ok = 0;
        }
    }
    int st = -1;
    waitpid(snd, &st, 0);
    EXPECT("50000 bytes sent through it arrive in segments that fit", ok && have == 50000 && st == 0 && !memcmp(in, gso + 40, 50000));
    close(s);

    /* Persistence. */
    r = ioctl(fd2, TUNSETPERSIST_, 1);
    close(fd2);
    int there = if_nametoindex("vpn0");
    fd2 = tun_open("vpn0", IFF_TUN_ | IFF_NO_PI_ | IFF_VNET_HDR_, name2);
    EXPECT("TUNSETPERSIST keeps it, and it can be opened again", r == 0 && there == ix2 && fd2 >= 0);
    r = ioctl(fd2, TUNSETPERSIST_, 0);
    close(fd2);
    there = if_nametoindex("vpn0");
    EXPECT("until it is turned off", r == 0 && there == 0);
    fflush(stdout);
    c = fork();
    if (c == 0) {
        r = open("/dev/net/tun", O_RDWR);
        if (r < 0) _exit(3);
        if (setgid(65534) || setuid(65534)) _exit(2);
        memset(&ir, 0, sizeof ir);
        ir.ifr_flags = IFF_TUN_ | IFF_NO_PI_;
        _exit(ioctl(r, TUNSETIFF_, &ir) == -1 && errno == EPERM ? 0 : 4);
    }
    st = -1;
    waitpid(c, &st, 0);
    EXPECT("making one takes CAP_NET_ADMIN", st == 0);
    return done();
}
