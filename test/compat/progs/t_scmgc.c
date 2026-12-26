/* Descriptors in flight over a unix socket that nobody can receive any more
 * are closed: after a recvmsg whose buffers are bad, when a listener goes
 * with connections it never accepted, and when a socket was sent over
 * itself or two over each other. A pipe's read end tells: a write to the
 * pipe gives EPIPE once the last descriptor of that end is closed.
 * Descriptors somebody can still receive stay open. */
#define _GNU_SOURCE
#include "compat.h"
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>

/* The condition is made true or false first, so that a rerun of one check
 * still takes the steps before it. */
#define LOOK(name, cond) do { \
    int c_ = (cond); \
    if (begin(name)) { if (c_) pass(); else fail("no"); } \
} while (0)

static int send_fds(int s, const int *fds, int n) {
    char c[CMSG_SPACE(16 * sizeof(int))] = { 0 };
    struct iovec v = { "x", 1 };
    struct msghdr m = { .msg_iov = &v, .msg_iovlen = 1, .msg_control = c, .msg_controllen = CMSG_SPACE(n * sizeof(int)) };
    struct cmsghdr *h = CMSG_FIRSTHDR(&m);
    h->cmsg_level = SOL_SOCKET;
    h->cmsg_type = SCM_RIGHTS;
    h->cmsg_len = CMSG_LEN(n * sizeof(int));
    memcpy(CMSG_DATA(h), fds, n * sizeof(int));
    return sendmsg(s, &m, MSG_DONTWAIT) == 1 ? 0 : -1;
}

/* Receives with the given buffers; the descriptors that came in are closed. */
static int recv_fds(int s, void *data, int niov, void *ctl, int len) {
    struct iovec v[2] = { { data, 1 }, { data, 1 } };
    struct msghdr m = { .msg_iov = v, .msg_iovlen = niov, .msg_control = ctl, .msg_controllen = len };
    return recvmsg(s, &m, MSG_DONTWAIT);
}

/* Is the read end of the pipe that w writes to gone (waits a second for it:
 * Linux collects cycles on a worker)? */
static int gone(int w) {
    for (int i = 0; i < 100; i++) {
        if (write(w, "x", 1) == -1 && errno == EPIPE) return 1;
        usleep(10000);
    }
    return 0;
}

static int listener(struct sockaddr_un *a, const char *name) {
    int l = socket(AF_UNIX, SOCK_STREAM, 0);
    memset(a, 0, sizeof *a);
    a->sun_family = AF_UNIX;
    strcpy(a->sun_path + 1, name);
    if (bind(l, (void *)a, sizeof *a) || listen(l, 4)) return -1;
    return l;
}

int main(void) {
    int s[2], t[2], p[2], q[2], l, c;
    char b[4];
    struct sockaddr_un a;
    signal(SIGPIPE, SIG_IGN);
    void *bad = (void *)16;

    socketpair(AF_UNIX, SOCK_STREAM, 0, s);
    pipe(p); pipe(q);
    { int two[2] = { p[0], q[0] }; send_fds(s[0], two, 2); }
    close(p[0]); close(q[0]);
    recv_fds(s[1], b, 1, bad, CMSG_SPACE(2 * sizeof(int)));
    close(s[0]); close(s[1]);
    for (int i = 3; i < 64; i++) if (i != p[1] && i != q[1]) close(i);   /* what the call may have installed */
    LOOK("two descriptors, a bad control buffer: closed", gone(p[1]) && gone(q[1]));
    close(p[1]); close(q[1]);

    socketpair(AF_UNIX, SOCK_SEQPACKET, 0, s);
    pipe(p);
    send_fds(s[0], p, 1);
    close(p[0]);
    LOOK("a datagram into bad buffers is EFAULT", recv_fds(s[1], bad, 2, 0, 0) == -1 && errno == EFAULT);
    close(s[0]); close(s[1]);
    LOOK("  and its descriptor is closed", gone(p[1]));
    close(p[1]);

    l = listener(&a, "scmgc1");
    c = socket(AF_UNIX, SOCK_STREAM, 0);
    connect(c, (void *)&a, sizeof a);
    pipe(p); pipe(q);
    { int two[2] = { p[0], q[0] }; send_fds(c, two, 2); }
    close(p[0]); close(q[0]);
    LOOK("sent to a connection not accepted: open", write(p[1], "x", 1) == 1 && write(q[1], "x", 1) == 1);
    close(l);
    LOOK("  closed with the listener", gone(p[1]) && gone(q[1]));
    close(c); close(p[1]); close(q[1]);

    socketpair(AF_UNIX, SOCK_STREAM, 0, s);
    pipe(p);
    { int two[2] = { s[1], p[0] }; send_fds(s[0], two, 2); }
    close(p[0]); close(s[1]);
    close(s[0]);
    LOOK("a socket sent over itself: closed", gone(p[1]));
    close(p[1]);

    socketpair(AF_UNIX, SOCK_STREAM, 0, s);
    socketpair(AF_UNIX, SOCK_STREAM, 0, t);
    pipe(p); pipe(q);
    { int two[2] = { t[1], p[0] }; send_fds(s[0], two, 2); }
    { int two[2] = { s[1], q[0] }; send_fds(t[0], two, 2); }
    close(p[0]); close(q[0]); close(s[1]); close(t[1]); close(t[0]);
    close(s[0]);
    LOOK("two sockets sent over each other: closed", gone(p[1]) && gone(q[1]));
    close(p[1]); close(q[1]);

    l = listener(&a, "scmgc2");
    c = socket(AF_UNIX, SOCK_STREAM, 0);
    connect(c, (void *)&a, sizeof a);
    pipe(p);
    { int two[2] = { l, p[0] }; send_fds(c, two, 2); }
    close(p[0]); close(l); close(c);
    LOOK("a listener sent to a connection it has not accepted: closed", gone(p[1]));
    close(p[1]);

    /* A chain somebody can still receive: s[1] holds t[1], which holds the pipe. */
    socketpair(AF_UNIX, SOCK_STREAM, 0, s);
    socketpair(AF_UNIX, SOCK_STREAM, 0, t);
    pipe(p);
    send_fds(t[0], p, 1);
    send_fds(s[0], &t[1], 1);
    close(p[0]); close(t[1]); close(t[0]); close(s[0]);
    socketpair(AF_UNIX, SOCK_STREAM, 0, t); close(t[0]); close(t[1]);
    LOOK("a chain that can still be received: open", write(p[1], "x", 1) == 1);
    {
        union { char b[CMSG_SPACE(sizeof(int))]; struct cmsghdr h; } u;
        int in = -1, out = -1;
        if (recv_fds(s[1], b, 1, &u, sizeof u) == 1) memcpy(&in, CMSG_DATA(&u.h), sizeof(int));
        if (in >= 0 && recv_fds(in, b, 1, &u, sizeof u) == 1) memcpy(&out, CMSG_DATA(&u.h), sizeof(int));
        LOOK("  and received", out >= 0 && read(out, b, 1) == 1 && b[0] == 'x');
        close(in); close(out);
    }
    close(s[1]); close(p[1]);

    /* None of this uses up the system's descriptions. */
    if (fork() == 0) {
        int fail = 0;
        setgid(1000); setuid(1000);
        for (int i = 0; i < 600 && !fail; i++) {
            int f[8];
            if (socketpair(AF_UNIX, SOCK_STREAM, 0, s)) { fail = 1; break; }
            for (int j = 0; j < 7; j++) if ((f[j] = open("/dev/null", O_RDONLY)) < 0) fail = 1;
            f[7] = s[1];
            send_fds(s[0], f, 8);
            for (int j = 0; j < 8; j++) close(f[j]);
            close(s[0]);
        }
        _exit(fail);
    }
    int st;
    wait(&st);
    LOOK("600 such sockets, one after another", st == 0);
    return done();
}
