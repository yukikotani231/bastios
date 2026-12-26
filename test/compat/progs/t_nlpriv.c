/* A netlink socket works on the network namespace it was made in, so the
 * right to change things is asked over that one, not over the one the
 * process is in now; and a link reaches another namespace only with the
 * right over it too. */
#define _GNU_SOURCE
#include "compat.h"
#include <arpa/inet.h>
#include <fcntl.h>
#include <net/if.h>
#include <sched.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>

/* From linux/netlink.h, rtnetlink.h and if_link.h, which the C library lacks. */
struct sockaddr_nl { sa_family_t nl_family; unsigned short pad; unsigned nl_pid, nl_groups; };
struct nlmsghdr { unsigned nlmsg_len; unsigned short nlmsg_type, nlmsg_flags; unsigned nlmsg_seq, nlmsg_pid; };
struct nlmsgerr { int error; struct nlmsghdr msg; };
struct ifinfomsg { unsigned char ifi_family, pad; unsigned short ifi_type; int ifi_index; unsigned ifi_flags, ifi_change; };
struct rtattr { unsigned short rta_len, rta_type; };
#define NETLINK_ROUTE 0
#define NLMSG_ERROR 2
#define NLM_F_REQUEST 1
#define NLM_F_ACK 4
#define NLM_F_EXCL 0x200
#define NLM_F_CREATE 0x400
#define NLMSG_ALIGN(n) (((n) + 3) & ~3)
#define NLMSG_LENGTH(n) ((n) + 16)
#define RTA_ALIGN(n) (((n) + 3) & ~3)
#define RTA_LENGTH(n) ((n) + 4)
#define RTA_DATA(a) ((void *)((char *)(a) + 4))
#define RTM_NEWLINK 16
#define IFLA_IFNAME 3
#define IFLA_LINKINFO 18
#define IFLA_NET_NS_PID 19
#define IFLA_INFO_KIND 1
#define IFLA_INFO_DATA 2
#define VETH_INFO_PEER 1

#define NOBODY 65534
#define SUID "/tmp/nlpriv"

struct req { struct nlmsghdr h; struct ifinfomsg i; char a[256]; };

static struct rtattr *attr(struct req *r, int type, const void *d, int n) {
    struct rtattr *a = (struct rtattr *)((char *)r + NLMSG_ALIGN(r->h.nlmsg_len));
    a->rta_type = type;
    a->rta_len = RTA_LENGTH(n);
    if (n) memcpy(RTA_DATA(a), d, n);
    r->h.nlmsg_len = NLMSG_ALIGN(r->h.nlmsg_len) + RTA_ALIGN(a->rta_len);
    return a;
}
static void end(struct req *r, struct rtattr *a) { a->rta_len = (char *)r + r->h.nlmsg_len - (char *)a; }

/* A request for a veth pair; its peer in process pid's namespace if pid. */
static struct req veth(const char *name, const char *peer, int pid) {
    struct req r = { { NLMSG_LENGTH(sizeof(struct ifinfomsg)), RTM_NEWLINK, NLM_F_REQUEST | NLM_F_ACK | NLM_F_CREATE | NLM_F_EXCL, 1, 0 } };
    attr(&r, IFLA_IFNAME, name, strlen(name) + 1);
    struct rtattr *li = attr(&r, IFLA_LINKINFO, 0, 0);
    attr(&r, IFLA_INFO_KIND, "veth", 4);
    struct rtattr *da = attr(&r, IFLA_INFO_DATA, 0, 0), *pe = attr(&r, VETH_INFO_PEER, 0, 0);
    memset((char *)&r + r.h.nlmsg_len, 0, sizeof(struct ifinfomsg));
    r.h.nlmsg_len += sizeof(struct ifinfomsg);
    attr(&r, IFLA_IFNAME, peer, strlen(peer) + 1);
    if (pid) attr(&r, IFLA_NET_NS_PID, &pid, 4);
    end(&r, pe);
    end(&r, da);
    end(&r, li);
    return r;
}

static int answer(int s) {
    struct { struct nlmsghdr h; struct nlmsgerr e; char pad[512]; } b;
    if (recv(s, &b, sizeof b, MSG_DONTWAIT) < (int)(sizeof b.h + 4) || b.h.nlmsg_type != NLMSG_ERROR) return 1;
    return b.e.error;
}

/* The answer to r on socket s: 0 or -errno. */
static int ask(int s, struct req r) {
    struct sockaddr_nl a = { .nl_family = AF_NETLINK };
    if (sendto(s, &r, r.h.nlmsg_len, 0, (void *)&a, sizeof a) != (int)r.h.nlmsg_len) return 2;
    return answer(s);
}
static int route(void) { return socket(AF_NETLINK, SOCK_RAW, NETLINK_ROUTE); }

static int put(const char *path, const char *s) {
    int f = open(path, O_WRONLY);
    int r = f >= 0 && write(f, s, strlen(s)) == (ssize_t)strlen(s);
    close(f);
    return r;
}
static int user(void) {
    return setgroups(0, 0) == 0 && setresgid(NOBODY, NOBODY, NOBODY) == 0 && setresuid(NOBODY, NOBODY, NOBODY) == 0
        && prctl(PR_SET_DUMPABLE, 1) == 0;
}
static int own_ns(int what) {
    return unshare(CLONE_NEWUSER | what) == 0 && put("/proc/self/setgroups", "deny") && put("/proc/self/uid_map", "0 65534 1")
        && put("/proc/self/gid_map", "0 65534 1");
}

static int code_of(void (*f)(void)) {
    pid_t c = fork();
    if (c == 0) { f(); _exit(97); }
    int st;
    if (waitpid(c, &st, 0) != c || !WIFEXITED(st)) return -1;
    return WEXITSTATUS(st);
}
static void need(int ok, int code) { if (!ok) _exit(code); }

static void old_socket(void) {
    need(user(), 90);
    int s = route();
    need(s >= 0 && ask(s, veth("nlp0", "nlp1", 0)) == -EPERM, 1);
    need(own_ns(CLONE_NEWNET), 91);
    _exit(ask(s, veth("nlp0", "nlp1", 0)) == -EPERM ? 0 : 2);
}
static void new_socket(void) {
    need(user() && own_ns(CLONE_NEWNET), 91);
    int s = route();
    _exit(s >= 0 && ask(s, veth("nlp0", "nlp1", 0)) == 0 && if_nametoindex("nlp1") ? 0 : 1);
}
static void nested(void) {                      /* the maker of the outer user namespace still may */
    need(user() && own_ns(CLONE_NEWNET), 91);
    int s = route();
    pid_t c = fork();
    if (c == 0) {
        need(unshare(CLONE_NEWUSER) == 0, 1);
        _exit(ask(s, veth("nlp0", "nlp1", 0)) == -EPERM ? 0 : 2);
    }
    int st;
    need(waitpid(c, &st, 0) == c && WIFEXITED(st), 3);
    _exit(WEXITSTATUS(st) ? WEXITSTATUS(st) : ask(s, veth("nlp0", "nlp1", 0)) == 0 ? 0 : 4);
}
static pid_t outer;
static void peer_out(void) {
    need(user() && own_ns(CLONE_NEWNET), 91);
    int s = route();
    need(ask(s, veth("nlp0", "nlp1", outer)) == -EPERM, 1);
    _exit(if_nametoindex("nlp0") ? 2 : 0);
}
static void move_out(void) {
    need(user() && own_ns(CLONE_NEWNET), 91);
    int s = route();
    need(ask(s, veth("nlp0", "nlp1", 0)) == 0, 1);
    struct req r = { { NLMSG_LENGTH(sizeof(struct ifinfomsg)), RTM_NEWLINK, NLM_F_REQUEST | NLM_F_ACK, 2, 0 } };
    r.i.ifi_index = if_nametoindex("nlp0");
    attr(&r, IFLA_NET_NS_PID, &outer, 4);
    need(ask(s, r) == -EPERM, 2);
    _exit(if_nametoindex("nlp0") ? 0 : 3);
}
static void suid_writes(void) {                 /* a set-user-ID program's output is the socket */
    need(user(), 90);
    int s = route();
    pid_t c = fork();
    if (c == 0) {
        need(dup2(s, 1) == 1, 1);
        execl(SUID, "nlpriv", "--write", (char *)0);
        _exit(98);
    }
    int st;
    need(waitpid(c, &st, 0) == c && WIFEXITED(st) && WEXITSTATUS(st) == 0, 2);
    int e = answer(s);
    _exit(e == -EPERM ? 0 : 3);
}
static void root_writes(void) {
    struct req r = veth("nlp0", "nlp1", 0);
    need(unshare(CLONE_NEWNET) == 0, 90);
    int s = route();
    _exit(write(s, &r, r.h.nlmsg_len) == (ssize_t)r.h.nlmsg_len && answer(s) == 0 ? 0 : 1);
}

static int nf_msg(char *p, int type, int flags, int res, const char *table) {
    memset(p, 0, 64);
    struct nlmsghdr *h = (void *)p;
    h->nlmsg_len = 20;
    h->nlmsg_type = type;
    h->nlmsg_flags = NLM_F_REQUEST | flags;
    p[16] = table ? 2 : 0;                      /* struct nfgenmsg: family ip, version 0, resource id */
    p[18] = res >> 8;
    p[19] = res;
    if (table) {
        struct rtattr *a = (void *)(p + 20);
        a->rta_type = 1;
        a->rta_len = 4 + strlen(table) + 1;
        strcpy(p + 24, table);
        h->nlmsg_len += RTA_ALIGN(a->rta_len);
    }
    return h->nlmsg_len;
}
static void half_batch(void) {
    char b[512];
    struct sockaddr_nl a = { .nl_family = AF_NETLINK };
    need(unshare(CLONE_NEWNET) == 0, 90);
    int s = socket(AF_NETLINK, SOCK_RAW, 12);
    for (int whole = 0; whole < 2; whole++) {
        int n = nf_msg(b, 16, 0, 10, 0);        /* begin a batch of nf_tables */
        n += nf_msg(b + n, 0xA00, NLM_F_CREATE, 0, "nlpriv");
        if (whole) n += nf_msg(b + n, 17, 0, 10, 0);
        need(s >= 0 && sendto(s, b, n, 0, (void *)&a, sizeof a) == n, 1);
        while (recv(s, b, sizeof b, MSG_DONTWAIT) > 0) ;
        n = nf_msg(b, 0xA01, NLM_F_ACK, 0, "nlpriv");
        need(sendto(s, b, n, 0, (void *)&a, sizeof a) == n && recv(s, b, sizeof b, MSG_DONTWAIT) > 0, 2);
        need((((struct nlmsghdr *)b)->nlmsg_type == NLMSG_ERROR) == !whole, 3 + whole);
    }
    _exit(0);
}

int main(int argc, char **argv) {
    if (argc > 1 && !strcmp(argv[1], "--write")) {
        struct req r = veth("nlp0", "nlp1", 0);
        return write(1, &r, r.h.nlmsg_len) != (ssize_t)r.h.nlmsg_len;
    }
    setup();
    outer = getpid();
    int in = open("/proc/self/exe", O_RDONLY), out = open(SUID, O_CREAT | O_TRUNC | O_WRONLY, 0700);
    static char b[65536];
    for (ssize_t n; (n = read(in, b, sizeof b)) > 0;)
        if (write(out, b, n) != n) return 1;
    close(out);
    chmod(SUID, 04755);

#define CODE(name, f) do { \
    if (begin(name)) { \
        int r_ = code_of(f); \
        if (r_ == 0 && !if_nametoindex("nlp0") && !if_nametoindex("nlp1")) pass(); else fail("step %d", r_); \
    } \
} while (0)
    CODE("a socket from outside does not change the network outside", old_socket);
    CODE("one made in a network namespace changes that", new_socket);
    CODE("not for a process in a user namespace below its owner", nested);
    CODE("a veth's peer is not made in a namespace outside", peer_out);
    CODE("nor a link moved there", move_out);
    CODE("a set-user-ID program does not write requests for its caller", suid_writes);
    CODE("root writes requests", root_writes);
    CODE("an nf_tables batch that one send does not end is undone", half_batch);
    unlink(SUID);
    return done();
}
