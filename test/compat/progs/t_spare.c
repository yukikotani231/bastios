/* compat-timeout: 240
 * What an ordinary user can use up of the tables all processes share leaves
 * root room to work: with as many files, processes, terminals, sockets,
 * namespaces and so on as the kernel will give user 1000 held open, root
 * still gets one more of the same. And RLIMIT_NPROC counts what clone makes
 * as well as what fork does. */
#define _GNU_SOURCE
#include "compat.h"
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <spawn.h>
#include <sys/epoll.h>
#include <sys/inotify.h>
#include <sys/ipc.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/sem.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/timerfd.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <netinet/in.h>

static int serial;                       /* tells one maker's names from another's */

static int mk_file(void) { return open("/dev/null", O_RDONLY); }
static int mk_unix(void) { int s[2]; return socketpair(AF_UNIX, SOCK_STREAM, 0, s); }
static int mk_name(void) {
    struct sockaddr_un a = { AF_UNIX };
    int s = socket(AF_UNIX, SOCK_STREAM, 0);
    snprintf(a.sun_path + 1, 40, "spare-%d-%d", getpid(), serial++);
    return s < 0 ? -1 : bind(s, (void *)&a, sizeof a) || listen(s, 1) ? -1 : s;
}
static int mk_pty(void) { return open("/dev/ptmx", O_RDWR | O_NOCTTY); }
static int mk_epoll(void) { return epoll_create1(0); }
static int mk_timer(void) { return timerfd_create(CLOCK_MONOTONIC, 0); }
static int mk_inotify(void) { return inotify_init1(0); }
static int mk_uring(void) { unsigned p[30] = { 0 }; return syscall(425, 4, p); }
static int mk_alg(void) { return socket(38, SOCK_SEQPACKET, 0); }
static int mk_netlink(void) { return socket(AF_NETLINK, SOCK_RAW, 0); }
static int mk_udp(void) { return socket(AF_INET, SOCK_DGRAM, 0); }
static int mk_tcp(void) {
    int s = socket(AF_INET, SOCK_STREAM, 0);
    return s < 0 ? -1 : listen(s, 1) ? -1 : s;
}
static int mk_sem(void) { return semget(IPC_PRIVATE, 1, 0600); }
static int mk_key(void) {
    char d[40];
    snprintf(d, sizeof d, "spare:%d:%d", getpid(), serial++);
    return syscall(SYS_add_key, "user", d, "x", 1, -2);
}
static int mk_rules(void) { unsigned long a = 1; return syscall(444, &a, 8, 0); }
static int mk_filter(void) {
    struct { unsigned short c; unsigned char t, f; unsigned k; } in = { 6, 0, 0, 0x7FFF0000 };
    struct { unsigned short n; void *f; } p = { 1, &in };
    prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0);
    return prctl(PR_SET_SECCOMP, 2, &p);
}
static int mk_userns(void) { return unshare(CLONE_NEWUSER); }
static int mk_netns(void) { return unshare(getuid() ? CLONE_NEWUSER | CLONE_NEWNET : CLONE_NEWNET); }
static int mk_proc(void) {
    int p = fork();
    if (p == 0) for (;;) pause();
    return p;
}

/* procs processes of user 1000 each make up to n of the thing and keep them;
 * then root makes one. 0: it could; 1: it could not; 2: user 1000 got none;
 * 3: user 1000 was never refused, so this shows nothing. */
static int hog(int (*make)(void), int procs, int n) {
    int up[2], st;
    int *sum = mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    pipe(up);
    pid_t kids[128];
    for (int i = 0; i < procs; i++) {
        kids[i] = fork();
        if (kids[i] == 0) {
            setpgid(0, 0);
            if (setgid(1000) || setuid(1000)) _exit(1);
            prctl(PR_SET_DUMPABLE, 1);
            signal(SIGCHLD, SIG_IGN);
            int m = 0;
            while (m < n && make() >= 0) m++;
            sum[0] += m;
            sum[1] += m < n;
            write(up[1], "x", 1);
            for (;;) pause();
        }
        char c;
        if (kids[i] > 0) read(up[0], &c, 1);          /* one after another */
    }
    pid_t r = fork();
    if (r == 0) {
        setpgid(0, 0);
        int v = make();
        int bad = v < 0;
        if (make == mk_proc && v > 0) kill(v, SIGKILL);
        if (make == mk_sem && v >= 0) semctl(v, 0, IPC_RMID);
        _exit(bad);
    }
    int ok = r > 0 && waitpid(r, &st, 0) == r && st == 0;
    for (int i = 0; i < procs; i++) if (kids[i] > 0) { kill(-kids[i], SIGKILL); kill(kids[i], SIGKILL); waitpid(kids[i], 0, 0); }
    close(up[0]); close(up[1]);
    printf("(user 1000 got %d, refused %d times)\n", sum[0], sum[1]);
    if (make == mk_sem) for (int i = 0; i < 4096; i++) { struct semid_ds d; int id = semctl(i, 0, SEM_STAT, &d); if (id >= 0 && d.sem_perm.uid == 1000) semctl(id, 0, IPC_RMID); }
    return !ok ? 1 : sum[0] == 0 ? 2 : sum[1] == 0 ? 3 : 0;
}

#define HOG(name, make, procs, n) do { \
    if (begin(name)) { \
        int r_ = hog(make, procs, n); \
        if (r_ == 0) pass(); else fail(r_ == 1 ? "root got none" : r_ == 2 ? "the user got none" : "the user was never refused"); \
    } \
} while (0)

static void *idle(void *a) { pause(); return a; }

/* As user 1001 with RLIMIT_NPROC 4: a thread, a vfork and a fork past it. */
static int limited(void) {
    pid_t p = fork();
    if (p == 0) {
        struct rlimit l = { 4, 4 };
        setgid(1001); setrlimit(RLIMIT_NPROC, &l);
        if (setuid(1001)) _exit(9);
        pthread_t t;
        int n = 0;
        while (n < 10 && pthread_create(&t, 0, idle, 0) == 0) n++;
        if (n != 3) _exit(1);
        pid_t c;
        char *av[] = { "/nothere", 0 };
        if (posix_spawn(&c, "/proc/self/exe", 0, 0, av, 0) != EAGAIN) _exit(2);
        if (fork() != -1 || errno != EAGAIN) _exit(3);
        _exit(0);
    }
    int st;
    waitpid(p, &st, 0);
    return WIFEXITED(st) ? WEXITSTATUS(st) : 99;
}

int main(void) {
    setvbuf(stdout, 0, _IONBF, 0);
    if (begin("RLIMIT_NPROC counts threads, spawn and fork")) { int r = limited(); if (r == 0) pass(); else fail("step %d", r); }
    HOG("seccomp filters", mk_filter, 1, 1000);
    HOG("open files", mk_file, 6, 1000);
    HOG("processes", mk_proc, 1, 2000);
    HOG("socket pairs", mk_unix, 1, 1000);
    HOG("socket names", mk_name, 1, 1000);
    HOG("pseudo-terminals", mk_pty, 1, 1000);
    HOG("epoll instances", mk_epoll, 1, 1000);
    HOG("timers", mk_timer, 1, 1000);
    HOG("inotify instances", mk_inotify, 1, 1000);
    HOG("io_uring rings", mk_uring, 1, 1000);
    HOG("hash sockets", mk_alg, 1, 1000);
    HOG("netlink sockets", mk_netlink, 1, 1000);
    HOG("UDP sockets", mk_udp, 1, 1000);
    HOG("TCP listeners", mk_tcp, 2, 1000);
    HOG("semaphore sets", mk_sem, 1, 5000);
    HOG("keys", mk_key, 1, 1000);
    HOG("Landlock rulesets", mk_rules, 1, 1000);
    HOG("user namespaces", mk_userns, 100, 1);
    HOG("network namespaces", mk_netns, 100, 1);
    return done();
}
