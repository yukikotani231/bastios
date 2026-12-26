/* Netlink messages keep their datagram boundaries: one recv gives one answer,
 * however many requests one send carried, except that the messages of a dump
 * may share a datagram. Go's netlink package (github.com/mdlayher/netlink),
 * and with it Tailscale and nftables' Go library, asks for the length of the
 * next datagram first (MSG_PEEK | MSG_TRUNC with no buffer) and waits for one
 * datagram per acknowledgement. */
#include "compat.h"
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/uio.h>

#define NLMSG_ERROR 2
#define NLMSG_DONE 3
#define NLM_F_REQUEST 1
#define NLM_F_MULTI 2
#define NLM_F_ACK 4
#define NLM_F_DUMP 0x300
#define RTM_GETLINK 18

struct nladdr { unsigned short family, pad; unsigned pid, groups; };
struct nlh { unsigned len; unsigned short type, flags; unsigned seq, pid; };
struct req { struct nlh h; unsigned char ifi[16]; };

static struct req ask(int type, int flags, unsigned seq) {
    struct req r;
    memset(&r, 0, sizeof r);
    r.h.len = sizeof r;
    r.h.type = type;
    r.h.flags = NLM_F_REQUEST | flags;
    r.h.seq = seq;
    return r;
}

/* recvmsg with one buffer: the return value, and msg_flags in *mf. */
static ssize_t rmsg(int s, void *b, size_t n, int flags, int *mf) {
    struct nladdr from;
    struct iovec v = {b, n};
    struct msghdr m;
    memset(&m, 0, sizeof m);
    m.msg_name = &from;
    m.msg_namelen = sizeof from;
    m.msg_iov = &v;
    m.msg_iovlen = 1;
    ssize_t r = recvmsg(s, &m, flags);
    *mf = m.msg_flags;
    return r;
}

int main(void) {
    setup();
    static unsigned char b[65536], c[65536];
    struct nlh *h = (struct nlh *)b;
    int mf = 0;
    int s = socket(AF_NETLINK, SOCK_RAW, 0);
    struct timeval tv = {5, 0};
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    struct nladdr sa = {AF_NETLINK, 0, 0, 0};
    bind(s, (struct sockaddr *)&sa, sizeof sa);

    /* RTM_BASE + 1000 is no request: each is answered with an NLMSG_ERROR. */
    struct req three[3] = {ask(1016, NLM_F_ACK, 1), ask(1016, NLM_F_ACK, 2), ask(1016, NLM_F_ACK, 3)};
    EXPECT("three requests in one send", send(s, three, sizeof three, 0) == sizeof three);
    ssize_t want = 0;
    EXPECT("a peek with no buffer and MSG_TRUNC tells the length of the first answer",
           (want = rmsg(s, NULL, 0, MSG_PEEK | MSG_TRUNC, &mf)) >= 36 && want < 72 && (mf & MSG_TRUNC));
    EXPECT("a buffer of that length takes it whole",
           rmsg(s, b, want, 0, &mf) == want && h->len == (unsigned)want && h->type == NLMSG_ERROR && h->seq == 1 && !(mf & MSG_TRUNC));
    EXPECT("a large buffer takes the second answer only",
           recv(s, b, sizeof b, 0) == want && h->type == NLMSG_ERROR && h->seq == 2);
    EXPECT("recv with MSG_TRUNC tells the length of the third",
           recv(s, c, 1, MSG_PEEK | MSG_TRUNC) == want);
    EXPECT("a buffer too small for it gets its start and MSG_TRUNC",
           rmsg(s, b, 16, 0, &mf) == 16 && h->seq == 3 && (mf & MSG_TRUNC));
    EXPECT("and the rest of it is gone",
           recv(s, b, sizeof b, MSG_DONTWAIT) == -1 && errno == EAGAIN);

    /* A dump, read as Go does: the length, then a buffer for it. */
    struct req d = ask(RTM_GETLINK, NLM_F_DUMP, 9);
    int links = 0, end = 0, bad = 0;
    send(s, &d, sizeof d, 0);
    for (int i = 0; i < 100 && !end && !bad; i++) {
        ssize_t n = rmsg(s, NULL, 0, MSG_PEEK | MSG_TRUNC, &mf);
        if (n <= 0 || n > (ssize_t)sizeof b || rmsg(s, b, n, 0, &mf) != n || (mf & MSG_TRUNC)) {
            bad = 1;
            break;
        }
        for (ssize_t at = 0; at + 16 <= n;) {
            struct nlh *m = (struct nlh *)(b + at);
            if (m->len < 16 || at + (ssize_t)m->len > n || m->seq != 9 || !(m->flags & NLM_F_MULTI)) {
                bad = 1;
                break;
            }
            links += m->type == 16;
            end |= m->type == NLMSG_DONE;
            at += (m->len + 3) & ~3u;
        }
    }
    EXPECT("a dump read that way is whole, up to NLMSG_DONE", !bad && end && links >= 1);
    EXPECT("nothing is left after it", recv(s, b, sizeof b, MSG_DONTWAIT) == -1 && errno == EAGAIN);
    return done();
}
