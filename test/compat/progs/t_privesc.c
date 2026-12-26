/* What an unprivileged user must not gain: a set-user-ID program runs with
 * its owner's ids only when nobody unprivileged keeps a hold on it, and one
 * process looks into another only as Linux's ptrace_may_access allows.
 *
 * The program is its own set-user-ID helper: a copy owned by root with mode
 * 4755 runs one of the modes below and answers with its exit code. */
#define _GNU_SOURCE
#include "compat.h"
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <sys/auxv.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/ptrace.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/wait.h>

#define NOBODY 65534
#define DIR_ "/tmp/privesc"
#define SUID DIR_ "/suid"          /* this program, set-user-ID root */
#define PLAIN DIR_ "/plain"        /* and without the bit */
#define SECRET DIR_ "/secret"      /* a file only root reads */

enum { GAINED = 42, NOT = 43 };

static volatile char canary[8] = "canary";

static int helper(int argc, char **argv) {
    const char *m = argv[1];
    if (!strcmp(m, "--secret"))                 /* do I have root's rights? */
        return open(SECRET, O_RDONLY) >= 0 ? GAINED : NOT;
    if (!strcmp(m, "--auxv")) {                 /* AT_SECURE, and do the ids agree with the calls? */
        if (getauxval(AT_UID) != getuid() || getauxval(AT_EUID) != geteuid() || getauxval(AT_GID) != getgid()
            || getauxval(AT_EGID) != getegid()) return 2;
        return getauxval(AT_SECURE) ? 1 : 0;
    }
    if (!strcmp(m, "--pdeath")) {
        int s = -1;
        prctl(PR_GET_PDEATHSIG, &s);
        return s;
    }
    if (!strcmp(m, "--dumpable")) return prctl(PR_GET_DUMPABLE);
    if (!strcmp(m, "--map")) return write(1, "0 0 1\n", 6) == 6 ? GAINED : NOT;
    if (!strcmp(m, "--wait")) {                 /* say so, then wait to be looked at */
        char b;
        if (write(1, "r", 1) != 1) return 1;
        return read(0, &b, 1) < 0;
    }
    return 99;
}

static int as_nobody(void) {
    return setgroups(0, 0) == 0 && setresgid(NOBODY, NOBODY, NOBODY) == 0 && setresuid(NOBODY, NOBODY, NOBODY) == 0;
}

/* A user's own process, as after an execve: changing ids makes it one that
 * even that user may not look into. */
static int as_user(void) { return as_nobody() && prctl(PR_SET_DUMPABLE, 1) == 0; }

static int put(const char *path, const char *s) {
    int f = open(path, O_WRONLY);
    if (f < 0) return 0;
    int r = write(f, s, strlen(s)) == (ssize_t)strlen(s);
    close(f);
    return r;
}

static int copy(const char *to, mode_t mode) {
    int in = open("/proc/self/exe", O_RDONLY), out = open(to, O_CREAT | O_TRUNC | O_WRONLY, 0700);
    static char b[65536];
    ssize_t n;
    if (in < 0 || out < 0) return 0;
    while ((n = read(in, b, sizeof b)) > 0)
        if (write(out, b, n) != n) return 0;
    close(in);
    close(out);
    return n == 0 && chmod(to, mode) == 0;
}

static void run(const char *prog, const char *mode) {
    execl(prog, "privesc", mode, (char *)0);
    _exit(98);
}

/* f in a child: its exit code, or -1. */
static int code_of(void (*f)(void)) {
    pid_t c = fork();
    if (c == 0) { f(); _exit(97); }
    int st;
    if (waitpid(c, &st, 0) != c || !WIFEXITED(st)) return -1;
    return WEXITSTATUS(st);
}

static int own_userns(void) {
    char map[32];
    snprintf(map, sizeof map, "0 %d 1\n", (int)geteuid());
    if (unshare(CLONE_NEWUSER) != 0) return 0;
    return put("/proc/self/setgroups", "deny") && put("/proc/self/uid_map", map) && put("/proc/self/gid_map", map);
}

/* ---- set-user-ID programs */

static void plain_user(void) { if (as_user()) run(SUID, "--secret"); }
static void plain_no_bit(void) { if (as_user()) run(PLAIN, "--secret"); }
static void in_userns(void) { if (as_user() && own_userns()) run(SUID, "--secret"); }
static void unmapped_userns(void) { if (as_user() && unshare(CLONE_NEWUSER) == 0) run(SUID, "--secret"); }

static void su_in_userns(void) {                /* the built-in one, seen from outside while it asks for the password */
    int down[2];
    if (!as_user() || pipe(down)) return;
    pid_t c = fork();
    if (c == 0) {
        dup2(down[0], 0);
        close(down[1]);
        if (own_userns()) execl("/bin/su", "su", (char *)0);
        _exit(1);
    }
    char path[64], cmd[64], b[2048];
    snprintf(path, sizeof path, "/proc/%d/status", (int)c);
    snprintf(cmd, sizeof cmd, "/proc/%d/cmdline", (int)c);
    for (int i = 0; i < 100; i++) {
        usleep(20000);
        int f = open(cmd, O_RDONLY);
        int n = f < 0 ? -1 : read(f, b, sizeof b - 1);
        close(f);
        if (n == 3 && !memcmp(b, "su", 3)) {    /* it runs */
            f = open(path, O_RDONLY);
            n = f < 0 ? 0 : read(f, b, sizeof b - 1);
            close(f);
            b[n > 0 ? n : 0] = 0;
            char *u = strstr(b, "Uid:");
            int r, e;
            if (!u || sscanf(u, "Uid: %d %d", &r, &e) != 2) break;
            kill(c, SIGKILL);
            _exit(e == 0 ? GAINED : NOT);
        }
        if (waitpid(c, 0, WNOHANG) != 0) _exit(NOT);     /* it gave up, without rights to ask with */
    }
}

static void traced(void) {
    if (!as_user()) return;
    pid_t c = fork();
    if (c == 0) {
        ptrace(PTRACE_TRACEME, 0, 0, 0);
        run(SUID, "--secret");
    }
    int st;
    while (waitpid(c, &st, 0) == c && WIFSTOPPED(st)) ptrace(PTRACE_CONT, c, 0, 0);
    _exit(WIFEXITED(st) ? WEXITSTATUS(st) : 96);
}

static void traced_by_root(void) {              /* a tracer that could do it all itself */
    pid_t c = fork();
    if (c == 0) {
        ptrace(PTRACE_TRACEME, 0, 0, 0);
        if (as_user()) run(SUID, "--secret");
        _exit(95);
    }
    int st;
    while (waitpid(c, &st, 0) == c && WIFSTOPPED(st)) ptrace(PTRACE_CONT, c, 0, 0);
    _exit(WIFEXITED(st) ? WEXITSTATUS(st) : 96);
}

static void shared_fs(void) {                   /* the other process could chroot or chdir under it */
    if (!as_user()) return;
    pid_t c = syscall(SYS_clone, CLONE_FS | SIGCHLD, 0, 0, 0, 0);
    if (c == 0) run(SUID, "--secret");
    int st;
    _exit(waitpid(c, &st, 0) == c && WIFEXITED(st) ? WEXITSTATUS(st) : 96);
}

static void auxv_suid(void) { if (as_user()) run(SUID, "--auxv"); }
static void auxv_plain(void) { if (as_user()) run(PLAIN, "--auxv"); }
static void pdeath_suid(void) { if (as_user() && prctl(PR_SET_PDEATHSIG, SIGUSR1) == 0) run(SUID, "--pdeath"); }
static void pdeath_plain(void) { if (as_user() && prctl(PR_SET_PDEATHSIG, SIGUSR1) == 0) run(PLAIN, "--pdeath"); }

static void nosuid_fd(void) {                   /* opened on a nosuid mount, run by its descriptor */
    if (unshare(CLONE_NEWNS) != 0 || mount(DIR_, DIR_ "/m", 0, MS_BIND, 0) != 0
        || mount(0, DIR_ "/m", 0, MS_REMOUNT | MS_BIND | MS_NOSUID, 0) != 0 || !as_user()) return;
    int f = open(DIR_ "/m/suid", O_RDONLY);
    struct stat st;
    if (f < 0 || stat("/", &st) != 0) return;
    char *av[] = { "privesc", "--secret", 0 }, *ev[] = { 0 };
    syscall(SYS_execveat, f, "", av, ev, AT_EMPTY_PATH);
}

/* ---- descriptors from before a set-user-ID program started */

static void maps_before_exec(void) {            /* must not tell its new layout */
    int up[2], down[2];
    char b[256], path[64];
    if (!as_user() || pipe(up) || pipe(down)) return;
    pid_t c = fork();
    if (c == 0) {
        dup2(down[0], 0);
        dup2(up[1], 1);
        close(down[1]);
        if (read(0, b, 1) == 1) run(SUID, "--wait");
        _exit(1);
    }
    const char *files[] = { "maps", "smaps", "environ" };
    int f[3], got = 0;
    for (int i = 0; i < 3; i++) {
        snprintf(path, sizeof path, "/proc/%d/%s", (int)c, files[i]);
        if ((f[i] = open(path, O_RDONLY)) < 0) return;
    }
    if (write(down[1], "x", 1) != 1 || read(up[0], b, 1) != 1) return;
    for (int i = 0; i < 3; i++)
        if (read(f[i], b, sizeof b) > 0) got |= 1 << i;
    close(down[1]);
    _exit(got);
}

static void map_as_stdout(void) {
    int up[2], down[2];
    char b, path[64];
    if (!as_user() || pipe(up) || pipe(down)) return;
    pid_t c = fork();
    if (c == 0) {
        if (unshare(CLONE_NEWUSER) != 0 || write(up[1], "x", 1) != 1) _exit(1);
        close(down[1]);
        _exit(read(down[0], &b, 1) < 0);
    }
    if (read(up[0], &b, 1) != 1) return;
    snprintf(path, sizeof path, "/proc/%d/uid_map", (int)c);
    int f = open(path, O_WRONLY);
    if (f < 0 || dup2(f, 1) != 1) return;
    run(SUID, "--map");
}

/* ---- looking into another process */

struct peer { pid_t pid; int in, out; };

/* A process of nobody's, after f, that waits until its peer is closed. */
static struct peer start(int (*f)(void)) {
    struct peer p = { -1, -1, -1 };
    int up[2], down[2];
    char b;
    if (pipe2(up, O_CLOEXEC) || pipe2(down, O_CLOEXEC)) return p;
    pid_t c = fork();
    if (c == 0) {
        dup2(down[0], 0);
        dup2(up[1], 1);
        close(down[1]);
        if (!f()) _exit(1);
        if (write(1, "r", 1) != 1) _exit(1);
        _exit(read(0, &b, 1) < 0);
    }
    close(up[1]);
    close(down[0]);
    if (read(up[0], &b, 1) != 1) { close(down[1]); waitpid(c, 0, 0); return p; }
    p = (struct peer){ c, up[0], down[1] };
    return p;
}

static void stop(struct peer p) {
    close(p.out);
    close(p.in);
    if (p.pid > 0) waitpid(p.pid, 0, 0);
}

static int just_user(void) { return as_user(); }
static int stays_root(void) { return 1; }
static int undumpable(void) { return as_nobody() && prctl(PR_SET_DUMPABLE, 0) == 0; }
static int dropped_only(void) { return as_nobody(); }
static int runs_suid(void) { if (as_nobody()) execl(SUID, "privesc", "--wait", (char *)0); return 0; }

/* 0 if every way to look into p works, 1 if each is refused, else 2 plus
 * what differed. */
static int looks(pid_t p) {
    char path[64], b[16];
    int n = 0, all = 0;
#define WAY(ok) do { all++; if (ok) n++; } while (0)
    int st;
    int at = ptrace(PTRACE_SEIZE, p, 0, 0) == 0;
    if (at && ptrace(PTRACE_INTERRUPT, p, 0, 0) == 0 && waitpid(p, &st, __WALL) == p) ptrace(PTRACE_DETACH, p, 0, 0);
    WAY(at);
    struct iovec l = { b, 1 }, r = { (void *)canary, 1 };
    WAY(process_vm_readv(p, &l, 1, &r, 1, 0) == 1 || errno != EPERM);
    const char *files[] = { "mem", "maps", "smaps", "environ", "auxv", "fdinfo/0" };
    for (unsigned i = 0; i < sizeof files / sizeof *files; i++) {
        snprintf(path, sizeof path, "/proc/%d/%s", (int)p, files[i]);
        int f = open(path, O_RDONLY);
        WAY(f >= 0 || errno != EACCES);
        if (f >= 0) close(f);
    }
    const char *links[] = { "exe", "cwd", "root", "fd/0", "ns/user" };
    for (unsigned i = 0; i < sizeof links / sizeof *links; i++) {
        snprintf(path, sizeof path, "/proc/%d/%s", (int)p, links[i]);
        WAY(readlink(path, b, sizeof b) > 0);
    }
    return n == all ? 0 : n == 0 ? 1 : 2 + n;
}

static pid_t target;
static void look_user(void) { if (as_user()) _exit(looks(target)); }
static void look_root(void) { _exit(looks(target)); }
static void look_userns(void) { if (as_user() && own_userns()) _exit(looks(target)); }

static void look_landlock(void) {
    unsigned long long handled = 4;             /* reading files */
    if (!as_user() || prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0) return;
    int rs = syscall(444, &handled, sizeof handled, 0);
    if (rs < 0 || syscall(446, rs, 0) != 0) return;
    _exit(ptrace(PTRACE_SEIZE, target, 0, 0) == -1 && errno == EPERM ? 1 : 0);
}

static int look_at(int (*f)(void), void (*g)(void)) {
    struct peer p = start(f);
    if (p.pid < 0) return -2;
    target = p.pid;
    int r = code_of(g);
    stop(p);
    return r;
}

static void own_sandbox_child(void) {           /* the maker of a user namespace is privileged over it */
    int up[2], down[2];
    char b;
    if (!as_user() || pipe(up) || pipe(down)) return;
    pid_t c = fork();
    if (c == 0) {
        if (unshare(CLONE_NEWUSER) != 0 || write(up[1], "x", 1) != 1) _exit(1);
        close(down[1]);
        _exit(read(down[0], &b, 1) < 0);
    }
    if (read(up[0], &b, 1) != 1) return;
    _exit(ptrace(PTRACE_SEIZE, c, 0, 0) == 0 ? 0 : 1);
}

static void dropped_sandbox_child(void) {       /* but not over a program that ran outside it with more rights */
    int up[2], down[2];
    char b;
    if (!as_user() || pipe(up) || pipe(down)) return;
    pid_t c = fork();
    if (c == 0) {
        if (prctl(PR_SET_DUMPABLE, 0) != 0 || unshare(CLONE_NEWUSER) != 0 || write(up[1], "x", 1) != 1) _exit(1);
        close(down[1]);
        _exit(read(down[0], &b, 1) < 0);
    }
    if (read(up[0], &b, 1) != 1) return;
    _exit(ptrace(PTRACE_SEIZE, c, 0, 0) == -1 && errno == EPERM ? 0 : 1);
}

static void dump_get(void) {
    if (prctl(PR_GET_DUMPABLE) != 1 || prctl(PR_SET_DUMPABLE, 0) != 0 || prctl(PR_GET_DUMPABLE) != 0) _exit(1);
    pid_t c = fork();
    if (c == 0) _exit(prctl(PR_GET_DUMPABLE));
    int st;
    if (waitpid(c, &st, 0) != c || st != 0) _exit(2);
    _exit(prctl(PR_SET_DUMPABLE, 2) == -1 && errno == EINVAL ? 0 : 3);
}
static void dump_setuid(void) { _exit(as_nobody() ? prctl(PR_GET_DUMPABLE) : 9); }
static void dump_exec(void) { if (as_nobody()) run(PLAIN, "--dumpable"); }
static void dump_suid(void) { if (as_nobody()) run(SUID, "--dumpable"); }

/* ---- user namespaces */

static void *idle(void *a) { pause(); return a; }

static void threaded_newuser(void) {
    pthread_t t;
    if (!as_user() || pthread_create(&t, 0, idle, 0)) return;
    _exit(unshare(CLONE_NEWUSER) == -1 && errno == EINVAL ? 0 : 1);
}

static void newuser_shared_fs(void) {
    if (!as_user()) return;
    pid_t c = syscall(SYS_clone, CLONE_NEWUSER | CLONE_FS | SIGCHLD, 0, 0, 0, 0);
    if (c == 0) _exit(0);
    _exit(c == -1 && errno == EINVAL ? 0 : 1);
}

static void newuser_leaves_fs(void) {           /* its chroot must not move the process outside */
    if (!as_user()) return;
    pid_t c = syscall(SYS_clone, CLONE_FS | SIGCHLD, 0, 0, 0, 0);
    if (c == 0) _exit(own_userns() && chroot(DIR_ "/m") == 0 ? 0 : 1);
    int st;
    if (waitpid(c, &st, 0) != c || st != 0) return;
    _exit(access(DIR_ "/plain", F_OK) == 0 ? 0 : 1);
}

int main(int argc, char **argv) {
    if (argc > 1 && !strncmp(argv[1], "--", 2)) return helper(argc, argv);
    setup();
    mkdir(DIR_, 0755);
    mkdir(DIR_ "/m", 0777);
    chmod(DIR_ "/m", 0777);
    int f = open(SECRET, O_CREAT | O_WRONLY, 0600);
    if (f < 0 || write(f, "x\n", 2) != 2) return 1;
    close(f);
    if (!copy(SUID, 04755) || !copy(PLAIN, 0755)) return 1;

#define CODE(name, f, want) do { \
    if (begin(name)) { \
        int r_ = code_of(f); \
        if (r_ == (want)) pass(); else fail("%d instead of %d", r_, want); \
    } \
} while (0)
#define LOOK(name, who, how, want) do { \
    if (begin(name)) { \
        int r_ = look_at(who, how); \
        if (r_ == (want)) pass(); else fail("%d instead of %d", r_, want); \
    } \
} while (0)

    CODE("a set-user-ID program has its owner's rights", plain_user, GAINED);
    CODE("the same program without the bit has not", plain_no_bit, NOT);
    CODE("a set-user-ID bit is ignored in a user namespace that does not map the owner", in_userns, NOT);
    CODE("and in one with no map at all", unmapped_userns, NOT);
    CODE("su in a user namespace does not become the host's root", su_in_userns, NOT);
    CODE("a traced set-user-ID program gains nothing", traced, NOT);
    CODE("unless its tracer is root", traced_by_root, GAINED);
    CODE("a set-user-ID program that shares its root directory gains nothing", shared_fs, NOT);
    CODE("a file opened on a nosuid mount gains nothing when run by descriptor", nosuid_fd, NOT);
    CODE("AT_SECURE is set and the ids are right for a set-user-ID program", auxv_suid, 1);
    CODE("AT_SECURE is clear and the ids are right for another", auxv_plain, 0);
    CODE("a set-user-ID program loses the parent-death signal", pdeath_suid, 0);
    CODE("another program keeps it", pdeath_plain, SIGUSR1);
    CODE("/proc files opened before a set-user-ID program started do not tell of it", maps_before_exec, 0);
    CODE("a set-user-ID program does not write a uid_map that its caller opened", map_as_stdout, NOT);

    LOOK("a user looks into its own process", just_user, look_user, 0);
    LOOK("but not into root's", stays_root, look_user, 1);
    LOOK("nor into one that is not dumpable", undumpable, look_user, 1);
    LOOK("nor into one that was root's and changed its ids", dropped_only, look_user, 1);
    LOOK("nor into a set-user-ID program", runs_suid, look_user, 1);
    LOOK("root looks into one that is not dumpable", undumpable, look_root, 0);
    LOOK("root of a user namespace does not look into processes outside", just_user, look_userns, 1);
    LOOK("a process under Landlock does not trace one that is not", just_user, look_landlock, 1);
    CODE("a user traces a process in a user namespace it made", own_sandbox_child, 0);
    CODE("unless that was not dumpable when it went there", dropped_sandbox_child, 0);

    CODE("PR_SET_DUMPABLE is kept and inherited", dump_get, 0);
    CODE("changing ids clears dumpable", dump_setuid, 0);
    CODE("execve sets it again", dump_exec, 1);
    CODE("but not for a set-user-ID program", dump_suid, 0);

    CODE("a threaded process cannot unshare its user namespace", threaded_newuser, 0);
    CODE("a new user namespace cannot share the root directory", newuser_shared_fs, 0);
    CODE("unsharing the user namespace unshares the root directory", newuser_leaves_fs, 0);
    unlink(SUID);
    unlink(PLAIN);
    unlink(SECRET);
    rmdir(DIR_ "/m");
    rmdir(DIR_);
    return done();
}
