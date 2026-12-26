/* IPv6 inside the machine: what sockets of the two families see of each
 * other on loopback, binding to one address, and the lists in /proc and
 * rtnetlink. The wire side is test/ipv6_test.sh. */
#include "compat.h"
#include <arpa/inet.h>
#include <fcntl.h>
#include <net/if.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <time.h>

static struct sockaddr_in6 a6(const char *a, int port) {
    struct sockaddr_in6 s = {.sin6_family = AF_INET6, .sin6_port = htons(port)};
    inet_pton(AF_INET6, a, &s.sin6_addr);
    return s;
}

static struct sockaddr_in a4(const char *a, int port) {
    struct sockaddr_in s = {.sin_family = AF_INET, .sin_port = htons(port)};
    inet_pton(AF_INET, a, &s.sin_addr);
    return s;
}

/* The address half of socket name `what` (getsockname or getpeername) of s. */
static const char *name6(int s, int (*what)(int, struct sockaddr *, socklen_t *)) {
    static char t[INET6_ADDRSTRLEN];
    struct sockaddr_in6 n = {0};
    socklen_t l = sizeof n;
    if (what(s, (void *)&n, &l) < 0) return "error";
    if (n.sin6_family != AF_INET6 || l != sizeof n) return "not an IPv6 name";
    return inet_ntop(AF_INET6, &n.sin6_addr, t, sizeof t);
}

static int port_of(int s) {
    struct sockaddr_in6 n = {0};
    socklen_t l = sizeof n;
    getsockname(s, (void *)&n, &l);
    return ntohs(n.sin6_port);
}

static int listener(int family, const void *a, socklen_t l, int only) {
    int s = socket(family, SOCK_STREAM, 0);
    if (family == AF_INET6) setsockopt(s, IPPROTO_IPV6, IPV6_V6ONLY, &only, sizeof only);
    if (bind(s, a, l) < 0 || listen(s, 4) < 0) { int e = errno; close(s); errno = e; return -1; }
    return s;
}

static int dial(int family, const void *a, socklen_t l) {
    int s = socket(family, SOCK_STREAM, 0);
    if (connect(s, a, l) < 0) { int e = errno; close(s); errno = e; return -1; }
    return s;
}

static int has(const char *path, const char *text) {
    static char b[65536];
    size_t n = 0;
    int f = open(path, O_RDONLY);
    for (ssize_t r; f >= 0 && n < sizeof b - 1 && (r = read(f, b + n, sizeof b - 1 - n)) > 0;) n += r;
    close(f);
    b[n] = 0;
    return strstr(b, text) != NULL;
}

int main(void) {
    struct sockaddr_in6 v6, from;
    struct sockaddr_in v4;
    socklen_t l;
    char b[64], hex[64];
    int s, c, p, port, ok;

    /* A dual-stack listener, reached over both families. */
    v6 = a6("::", 0);
    s = listener(AF_INET6, &v6, sizeof v6, 0);
    port = port_of(s);
    EXPECT("a listener on :: gets a port", s >= 0 && port != 0);
    v6 = a6("::1", port);
    c = dial(AF_INET6, &v6, sizeof v6);
    p = accept(s, 0, 0);
    EXPECT("it accepts a connection to ::1", c >= 0 && p >= 0);
    EXPECT("whose peer is ::1", strcmp(name6(p, getpeername), "::1") == 0);
    EXPECT("and whose own address is ::1", strcmp(name6(p, getsockname), "::1") == 0);
    close(c); close(p);
    v4 = a4("127.0.0.1", port);
    c = dial(AF_INET, &v4, sizeof v4);
    p = accept(s, 0, 0);
    EXPECT("it accepts a connection to 127.0.0.1", c >= 0 && p >= 0);
    EXPECT("whose peer is ::ffff:127.0.0.1", strcmp(name6(p, getpeername), "::ffff:127.0.0.1") == 0);
    EXPECT("and whose own address is ::ffff:127.0.0.1", strcmp(name6(p, getsockname), "::ffff:127.0.0.1") == 0);
    close(c); close(p);
    v6 = a6("::ffff:127.0.0.1", port);
    c = dial(AF_INET6, &v6, sizeof v6);
    EXPECT("an AF_INET6 socket connects to a mapped address", c >= 0 && strcmp(name6(c, getpeername), "::ffff:127.0.0.1") == 0);
    snprintf(hex, sizeof hex, ":%04X 00000000000000000000000000000000:0000 0A ", port);
    EXPECT("/proc/net/tcp6 lists the listener", has("/proc/net/tcp6", hex));
    close(c); close(s);

    /* Listeners on one address each, with the same port. */
    v6 = a6("::1", 0);
    s = listener(AF_INET6, &v6, sizeof v6, 0);
    port = port_of(s);
    v4 = a4("127.0.0.1", port);
    p = listener(AF_INET, &v4, sizeof v4, 0);
    EXPECT("::1 and 127.0.0.1 are different addresses to bind the same port on", s >= 0 && p >= 0);
    close(p);
    v4 = a4("127.0.0.1", port);
    c = dial(AF_INET, &v4, sizeof v4);
    ok = c < 0 && errno == ECONNREFUSED;
    EXPECT("a listener on ::1 is not reached at 127.0.0.1", ok);
    v6 = a6("::", port);
    p = listener(AF_INET6, &v6, sizeof v6, 0);
    ok = p < 0 && errno == EADDRINUSE;
    EXPECT("a listener on :: cannot have the port of one on ::1", ok);
    close(s);

    /* Datagrams. */
    v6 = a6("::1", 0);
    s = socket(AF_INET6, SOCK_DGRAM, 0);
    bind(s, (void *)&v6, sizeof v6);
    port = port_of(s);
    c = socket(AF_INET6, SOCK_DGRAM, 0);
    v6 = a6("::1", port);
    ok = connect(c, (void *)&v6, sizeof v6) == 0;
    EXPECT("a UDP socket connects to ::1", ok && strcmp(name6(c, getsockname), "::1") == 0);
    send(c, "over six", 8, 0);
    l = sizeof from;
    ok = recvfrom(s, b, sizeof b, 0, (void *)&from, &l) == 8;
    EXPECT("a datagram arrives from ::1", ok && l == sizeof from &&
           IN6_IS_ADDR_LOOPBACK(&from.sin6_addr) && ntohs(from.sin6_port) == port_of(c));
    p = socket(AF_INET6, SOCK_DGRAM, 0);
    v6 = a6("::1", port_of(c));
    sendto(p, "other", 5, 0, (void *)&v6, sizeof v6);
    struct pollfd pf = {.fd = c, .events = POLLIN};
    EXPECT("a connected socket takes no datagram from anyone else", poll(&pf, 1, 100) == 0);
    sendto(s, "back", 4, 0, (void *)&from, sizeof from);
    EXPECT("and the ones from its peer", poll(&pf, 1, 1000) == 1 && recv(c, b, sizeof b, 0) == 4);
    snprintf(hex, sizeof hex, "00000000000000000000000001000000:%04X ", port);
    EXPECT("/proc/net/udp6 lists the socket on ::1", has("/proc/net/udp6", hex));
    struct sockaddr un = {.sa_family = AF_UNSPEC};
    EXPECT("AF_UNSPEC takes the peer away", connect(c, &un, sizeof un) == 0 && send(c, "x", 1, 0) < 0 && errno == EDESTADDRREQ);
    v6 = a6("::1", 1);
    connect(c, (void *)&v6, sizeof v6);
    send(c, "x", 1, 0);
    EXPECT("a datagram nobody takes is ECONNREFUSED", recv(c, b, sizeof b, 0) < 0 && errno == ECONNREFUSED);
    close(c); close(p); close(s);

    /* What the families do not take. */
    s = socket(AF_INET6, SOCK_DGRAM, 0);
    v4 = a4("127.0.0.1", 1);
    EXPECT("an address length too short for sockaddr_in6 is EINVAL", bind(s, (void *)&v4, sizeof v4) < 0 && errno == EINVAL);
    v6 = a6("2001:db8::1", 0);
    EXPECT("binding to an address that is not ours is EADDRNOTAVAIL", bind(s, (void *)&v6, sizeof v6) < 0 && errno == EADDRNOTAVAIL);
    p = socket(AF_INET, SOCK_DGRAM, 0);
    v6 = a6("::1", 1);
    EXPECT("an AF_INET socket refuses an IPv6 address", bind(p, (void *)&v6, sizeof v6) < 0 && errno == EAFNOSUPPORT);
    close(p); close(s);

    /* The C library's resolver, which looks at what can be reached. */
    struct addrinfo hint = {.ai_family = AF_UNSPEC, .ai_socktype = SOCK_STREAM, .ai_flags = AI_NUMERICHOST}, *ai = 0;
    EXPECT("getaddrinfo takes ::1", getaddrinfo("::1", "80", &hint, &ai) == 0 && ai->ai_family == AF_INET6);
    if (ai) freeaddrinfo(ai);
    ai = 0;
    hint.ai_flags = AI_PASSIVE;
    EXPECT("a passive lookup gives an address of each family", getaddrinfo(0, "80", &hint, &ai) == 0 && ai && ai->ai_next &&
           ai->ai_family != ai->ai_next->ai_family);
    if (ai) freeaddrinfo(ai);
    EXPECT("/proc/net/if_inet6 lists ::1", has("/proc/net/if_inet6", "00000000000000000000000000000001 01 80 10 80       lo\n"));
    /* One that a process sends to itself is there for its next poll, which
     * used to sleep out its whole timeout. */
    v6 = a6("::1", 0);
    s = socket(AF_INET6, SOCK_DGRAM, 0);
    ok = bind(s, (void *)&v6, sizeof v6) == 0;
    v6 = a6("::1", port_of(s));
    struct pollfd self = {s, POLLIN, 0};
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    for (int i = 0; i < 4; i++) {
        c = socket(AF_INET6, SOCK_DGRAM, 0);
        ok = ok && sendto(c, "x", 1, 0, (void *)&v6, sizeof v6) == 1 && poll(&self, 1, 2000) == 1 && recv(s, b, sizeof b, 0) == 1;
        close(c);
    }
    clock_gettime(CLOCK_MONOTONIC, &t1);
    EXPECT("poll wakes at once for a datagram the process sent to itself", ok && t1.tv_sec - t0.tv_sec < 2);
    close(s);

    return done();
}
