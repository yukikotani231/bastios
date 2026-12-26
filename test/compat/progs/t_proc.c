/* Processes: fork, exec, wait, exit status, process groups and sessions,
 * identity, limits, system information. */
#include "compat.h"
#include <time.h>
#include <pthread.h>
#include <sys/auxv.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/sysinfo.h>
#include <sys/times.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <dirent.h>
#include <fcntl.h>
#include <sched.h>
#include <sys/eventfd.h>
#include <sys/inotify.h>
#include <sys/mman.h>
#include <string.h>
#include <sys/syscall.h>

/* Reads up to n - 1 bytes of path into b as a string; the count, or -1. */
static int slurp(const char *path, char *b, int n) {
    int fd = open(path, O_RDONLY), r;
    if (fd < 0) return -1;
    r = read(fd, b, n - 1);
    close(fd);
    if (r >= 0) b[r] = 0;
    return r;
}

/* Whether the maps text b has a line with permissions perm whose range
 * covers lo .. hi (neighbours with the same permissions merge into one),
 * and that ends in name if that is not NULL. */
static int maps_has(const char *b, unsigned long lo, unsigned long hi, const char *perm, const char *name) {
    unsigned long a, e;
    char pr[8];
    for (; *b; b++) {
        const char *nl = strchr(b, '\n');
        if (sscanf(b, "%lx-%lx %7s", &a, &e, pr) == 3 && a <= lo && e >= hi && !strncmp(pr, perm, 4)
            && (!name || (nl && nl - b >= (long)strlen(name) && !strncmp(nl - strlen(name), name, strlen(name))))) return 1;
        if (!nl) break;
        b = nl;
    }
    return 0;
}

/* All of path, read in pieces of `piece` bytes, into b as a string (up to
 * n - 1 bytes); the count, or -1. */
static int slurp_all(const char *path, char *b, int n, int piece) {
    int fd = open(path, O_RDONLY), got = 0, r;
    if (fd < 0) return -1;
    while (got < n - 1 && (r = read(fd, b + got, (n - 1 - got) < piece ? (n - 1 - got) : piece)) > 0)
        got += r;
    close(fd);
    b[got] = 0;
    return got;
}

/* The line of maps text b that starts at address a: its end, offset and
 * inode, and its name (empty if none) in nm (of nmlen bytes). */
static int maps_at(const char *b, unsigned long a, unsigned long *e, unsigned long *off, unsigned long *ino, char *nm, int nmlen) {
    for (; *b; b++) {
        unsigned long s;
        unsigned mj, mn;
        char pr[8];
        int used = 0;
        const char *nl = strchr(b, '\n');
        if (sscanf(b, "%lx-%lx %7s %lx %x:%x %lu%n", &s, e, pr, off, &mj, &mn, ino, &used) == 7 && s == a) {
            const char *q = b + used;
            int k = 0;
            while (*q == ' ') q++;
            while (*q && *q != '\n' && k < nmlen - 1) nm[k++] = *q++;
            nm[k] = 0;
            return 1;
        }
        if (!nl) break;
        b = nl;
    }
    return 0;
}

/* Walks the directory at path: every entry must stat, and the files
 * must open for reading. Returns the number of files, or -1. */
static int walk(const char *path, int depth) {
    DIR *d = opendir(path);
    struct dirent *e;
    int n = 0;
    if (!d || depth > 8) return -1;
    while ((e = readdir(d))) {
        char sub[600];
        struct stat sb;
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        snprintf(sub, sizeof sub, "%s/%s", path, e->d_name);
        if (stat(sub, &sb) != 0) { n = -1; break; }
        if (S_ISDIR(sb.st_mode)) {
            int m = walk(sub, depth + 1);
            if (m < 0) { n = -1; break; }
            n += m;
        } else {
            int fd = open(sub, O_RDONLY);
            if (fd < 0) { n = -1; break; }
            close(fd);
            n++;
        }
    }
    closedir(d);
    return n;
}

/* Writes s to a new file at path. */
static int put(const char *path, const char *s) {
    FILE *f = fopen(path, "w");
    return f && fputs(s, f) >= 0 && fclose(f) == 0;
}

/* Field 14 of a stat file: the user time in ticks. */
static int proc_utime(const char *path, unsigned long *u) {
    char b[1024], *p;
    int f = open(path, O_RDONLY);
    ssize_t n = f < 0 ? -1 : read(f, b, sizeof b - 1);
    if (f >= 0) close(f);
    if (n <= 0) return 0;
    b[n] = 0;
    p = strrchr(b, ')');
    return p && sscanf(p + 1, " %*c %*s %*s %*s %*s %*s %*s %*s %*s %*s %*s %lu", u) == 1;
}

/* Uses 300 ms of processor time in user mode. */
static void *burn(void *a) {
    struct timespec t;
    do {
        for (volatile int i = 0; i < 1000000; i++) {
        }
        clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t);
    } while (t.tv_sec == 0 && t.tv_nsec < 300000000);
    return a;
}

int main(int argc, char **argv) {
    if (argc > 1 && strcmp(argv[1], "child") == 0)
        return 7;                                   /* run by the execve check */
    if (argc > 2 && strcmp(argv[1], "exe") == 0) {  /* run by the exe checks: exits 0 if /proc/self/exe is argv[2] */
        char b[256]; ssize_t n = readlink("/proc/self/exe", b, sizeof b - 1);
        if (n > 0) b[n] = 0;
        return n > 0 && strcmp(b, argv[2]) == 0 ? 0 : 1;
    }
    if (argc > 1 && strcmp(argv[1], "env") == 0) {  /* run by the environ check */
        char b[64]; int n = slurp("/proc/self/environ", b, sizeof b);
        return n == 11 && memcmp(b, "A=1\0BB=two\0", 11) == 0 ? 0 : 1;
    }
    if (argc > 1 && strcmp(argv[1], "bang") == 0)   /* run by the "#!" checks */
        return argc == 4 && strcmp(argv[2], "./cp_bang") == 0 && strcmp(argv[3], "a") == 0 ? 8 : 9;
    setup();
    int st = 0;
    pid_t p;

    EXPECT("getpid", getpid() > 0);
    EXPECT("getppid", getppid() > 0);
    EXPECT("fork + exit status", (p = fork()) >= 0 && (p == 0 ? (_exit(5), 0) :
           waitpid(p, &st, 0) == p && WIFEXITED(st) && WEXITSTATUS(st) == 5));
    pid_t me = getpid();
    EXPECT("child's getppid is the parent", (p = fork()) >= 0 && (p == 0 ? (_exit(getppid() == me ? 0 : 1), 0) :
           waitpid(p, &st, 0) == p && WEXITSTATUS(st) == 0));
    EXPECT("fork copies memory", ({ static int v = 1; (p = fork()) >= 0 && (p == 0 ? (v = 2, _exit(v), 0) :
           waitpid(p, &st, 0) == p && WEXITSTATUS(st) == 2 && v == 1); }));
    EXPECT("execve", (p = fork()) >= 0 && (p == 0 ? (execl(argv[0], argv[0], "child", (char *)0), _exit(99), 0) :
           waitpid(p, &st, 0) == p && WEXITSTATUS(st) == 7));
    EXPECT("/proc/self/environ holds the environment execve passed", ({ char *envp[] = {"A=1", "BB=two", 0};
           (p = fork()) >= 0 && (p == 0 ? (execle(argv[0], argv[0], "env", (char *)0, envp), _exit(99), 0) :
           waitpid(p, &st, 0) == p && WEXITSTATUS(st) == 0); }));
    EXPECT("/proc/PID/cwd and root are links: the working directory, and /", ({ char old[256], l[256], pp[64], m[256];
           getcwd(old, sizeof old); int ok = chdir("/tmp") == 0; ssize_t n = readlink("/proc/self/cwd", l, sizeof l - 1); ok = ok && n == 4 && memcmp(l, "/tmp", 4) == 0;
           snprintf(pp, sizeof pp, "/proc/%d/cwd", (int)getpid()); n = readlink(pp, l, sizeof l - 1); ok = ok && n == 4 && memcmp(l, "/tmp", 4) == 0;
           n = readlink("/proc/self/root", m, sizeof m - 1); ok = ok && n == 1 && m[0] == '/'; chdir(old); ok; }));
    EXPECT("execve missing is ENOENT", execl("/no/such", "x", (char *)0) == -1 && errno == ENOENT);
    EXPECT("waitpid WNOHANG", (p = fork()) >= 0 && (p == 0 ? (sleep(1), _exit(0), 0) :
           waitpid(p, &st, WNOHANG) == 0 && waitpid(p, &st, 0) == p));
    EXPECT("wait with no children is ECHILD", wait(&st) == -1 && errno == ECHILD);
    EXPECT("killed child's status", (p = fork()) >= 0 && (p == 0 ? (pause(), _exit(0), 0) :
           kill(p, 9) == 0 && waitpid(p, &st, 0) == p && WIFSIGNALED(st) && WTERMSIG(st) == 9));
    EXPECT("waitid", (p = fork()) >= 0 && (p == 0 ? (_exit(3), 0) : ({ siginfo_t si;
           waitid(P_PID, p, &si, WEXITED) == 0 && si.si_status == 3; })));
    EXPECT("getpgrp", getpgrp() > 0);
    EXPECT("setpgid", (p = fork()) >= 0 && (p == 0 ? (_exit(setpgid(0, 0) == 0 && getpgrp() == getpid() ? 0 : 1), 0) :
           waitpid(p, &st, 0) == p && WEXITSTATUS(st) == 0));
    EXPECT("getsid", getsid(0) > 0);
    EXPECT("setsid in a child", (p = fork()) >= 0 && (p == 0 ? (_exit(setsid() == getpid() ? 0 : 1), 0) :
           waitpid(p, &st, 0) == p && WEXITSTATUS(st) == 0));
    EXPECT("uid/gid", getuid() == geteuid() && getgid() == getegid());
    {
        gid_t g[16];
        EXPECT("getgroups", getgroups(16, g) >= 0);
    }
    EXPECT("setuid to self", setuid(getuid()) == 0);
    {
        struct utsname u;
        EXPECT("uname", uname(&u) == 0 && u.sysname[0] && u.machine[0]);
    }
    {
        struct rlimit r;
        EXPECT("getrlimit", getrlimit(RLIMIT_NOFILE, &r) == 0 && r.rlim_cur > 0);
        EXPECT("setrlimit", getrlimit(RLIMIT_CORE, &r) == 0 && setrlimit(RLIMIT_CORE, &r) == 0);
    }
    {
        struct rusage u;
        EXPECT("getrusage", getrusage(RUSAGE_SELF, &u) == 0);
    }
    {
        struct tms t;
        EXPECT("times", times(&t) != (clock_t)-1);
    }
    {
        struct sysinfo si;
        EXPECT("sysinfo", sysinfo(&si) == 0 && si.totalram > 0);
    }
    EXPECT("umask", (umask(022), umask(022) == 022));
    EXPECT("getpriority", (errno = 0, getpriority(PRIO_PROCESS, 0), errno == 0));
    EXPECT("nice", (errno = 0, nice(0) != -1 || errno == 0));
    EXPECT("sched_yield", sched_yield() == 0);
    {
        char h[65];
        EXPECT("gethostname", gethostname(h, sizeof h) == 0);
    }
    EXPECT("sysconf(_SC_NPROCESSORS_ONLN)", sysconf(_SC_NPROCESSORS_ONLN) >= 1);
    EXPECT("environment", setenv("COMPAT_X", "1", 1) == 0 && getenv("COMPAT_X") && strcmp(getenv("COMPAT_X"), "1") == 0);
    EXPECT("system()", system("exit 4") >= 0 && WEXITSTATUS(system("exit 4")) == 4);
    {
        FILE *f = popen("echo popen", "r");
        char b[16] = "";
        EXPECT("popen", f && fgets(b, sizeof b, f) && strcmp(b, "popen\n") == 0 && pclose(f) == 0);
    }
    {
        /* ps opens /proc/PID/stat, then reads it; a process that ended in
           between gives ESRCH, not an empty file (BusyBox's ps trusts it). */
        char path[32], b[64];
        int fd = -1;
        EXPECT("/proc/PID/stat of an ended process is ESRCH", (p = fork()) >= 0 && (p == 0 ? (pause(), _exit(0), 0) :
            (snprintf(path, sizeof path, "/proc/%d/stat", p), (fd = open(path, O_RDONLY)) >= 0 &&
             kill(p, SIGKILL) == 0 && waitpid(p, &st, 0) == p &&
             read(fd, b, sizeof b) == -1 && errno == ESRCH && close(fd) == 0)));
    }
    {
        /* A program that polls kill(pid, 0) to see whether a process is gone
           (BusyBox timeout) must not find the id taken again a moment later:
           the next forks number on instead of reusing the id that just ended. */
        int first = -1, again = 0, i, q;
        if ((q = fork()) == 0) _exit(0);
        if (q > 0 && waitpid(q, &st, 0) == q) first = q;
        for (i = 0; i < 16 && first > 0; i++) {
            if ((q = fork()) == 0) _exit(0);
            if (q == first) again = 1;
            if (q > 0) waitpid(q, &st, 0);
        }
        EXPECT("sixteen forks after a process ended do not reuse its id", first > 0 && !again);
    }
    {
        /* A script runs through the interpreter its "#!" line names, with
         * the line's argument and the script's path before the rest. */
        char self[256], line[300];
        ssize_t n = readlink("/proc/self/exe", self, sizeof self - 1);
        self[n > 0 ? n : 0] = 0;
        snprintf(line, sizeof line, "#! %s  bang \necho not here\n", self);
        EXPECT("execve of a #! script", put("cp_bang", line) && chmod("cp_bang", 0755) == 0
            && (p = fork()) >= 0 && (p == 0 ? (execl("./cp_bang", "./cp_bang", "a", (char *)0), _exit(99), 0) :
            waitpid(p, &st, 0) == p && WIFEXITED(st) && WEXITSTATUS(st) == 8));
        EXPECT("#! naming no interpreter is ENOEXEC", put("cp_bang", "#!\n") &&
            execl("./cp_bang", "./cp_bang", (char *)0) == -1 && errno == ENOEXEC);
        EXPECT("#! naming a missing interpreter is ENOENT", put("cp_bang", "#!/no/such/sh\n") &&
            execl("./cp_bang", "./cp_bang", (char *)0) == -1 && errno == ENOENT);
        unlink("cp_bang");
    }
    {
        /* The plain sysctl numbers a program reads for a default, and
         * writes back to the same file. */
        char b[64];
        EXPECT("sysctl somaxconn reads 4096", slurp("/proc/sys/net/core/somaxconn", b, sizeof b) > 0 && strcmp(b, "4096\n") == 0);
        EXPECT("sysctl overcommit_memory reads 0", slurp("/proc/sys/vm/overcommit_memory", b, sizeof b) > 0 && strcmp(b, "0\n") == 0);
        EXPECT("sysctl max_map_count reads 65530", slurp("/proc/sys/vm/max_map_count", b, sizeof b) > 0 && strcmp(b, "65530\n") == 0);
        EXPECT("sysctl cap_last_cap reads 40", slurp("/proc/sys/kernel/cap_last_cap", b, sizeof b) > 0 && strcmp(b, "40\n") == 0);
        EXPECT("sysctl ip_local_port_range has two numbers", slurp("/proc/sys/net/ipv4/ip_local_port_range", b, sizeof b) > 0 && strcmp(b, "32768\t60999\n") == 0);
        EXPECT("writing a sysctl number reads back", put("/proc/sys/vm/swappiness", "10\n") && slurp("/proc/sys/vm/swappiness", b, sizeof b) > 0 && strcmp(b, "10\n") == 0);
        EXPECT("a sysctl number rejects text", ({ int fd = open("/proc/sys/vm/swappiness", O_WRONLY); int r = fd < 0 ? 0 : (write(fd, "x\n", 2) == -1 && errno == EINVAL); if (fd >= 0) close(fd); r; }));
        EXPECT("keys root_maxkeys reads 200 and a larger value reads back", slurp("/proc/sys/kernel/keys/root_maxkeys", b, sizeof b) > 0 && strcmp(b, "200\n") == 0 && put("/proc/sys/kernel/keys/root_maxkeys", "300\n") && slurp("/proc/sys/kernel/keys/root_maxkeys", b, sizeof b) > 0 && strcmp(b, "300\n") == 0 && put("/proc/sys/kernel/keys/root_maxkeys", "200\n"));
        EXPECT("a read-only sysctl is not opened for writing", open("/proc/sys/fs/file-nr", O_WRONLY) == -1);
        EXPECT("a sysctl file is a regular file", ({ struct stat sb; stat("/proc/sys/vm/swappiness", &sb) == 0 && S_ISREG(sb.st_mode) && (sb.st_mode & 0777) == 0644; }));
    }
    {
        /* /proc/sys lists, and everything it lists opens. */
        struct stat sb;
        DIR *d = opendir("/proc");
        struct dirent *e;
        int seen = 0;
        while (d && (e = readdir(d))) if (!strcmp(e->d_name, "sys")) seen = 1;
        if (d) closedir(d);
        EXPECT("/proc lists sys", seen);
        EXPECT("/proc/sys is a directory", stat("/proc/sys", &sb) == 0 && S_ISDIR(sb.st_mode));
        EXPECT("/proc/sys/net/core is a directory", stat("/proc/sys/net/core", &sb) == 0 && S_ISDIR(sb.st_mode));
        EXPECT("a directory under /proc/sys that is not there is ENOENT", stat("/proc/sys/nosuch", &sb) == -1 && errno == ENOENT);
        EXPECT("every file listed under /proc/sys opens", walk("/proc/sys", 0) >= 60);
        d = opendir("/proc/sys/vm");
        seen = 0;
        while (d && (e = readdir(d))) if (!strcmp(e->d_name, "swappiness")) seen = 1;
        if (d) closedir(d);
        EXPECT("/proc/sys/vm lists swappiness", seen);
    }
    {
        /* The /proc/PID files with fixed answers, and oom_score_adj, which
         * is kept per process and inherited. */
        char b[64];
        EXPECT("oom_score reads a number", slurp("/proc/self/oom_score", b, sizeof b) > 0 && b[0] >= '0' && b[0] <= '9');
        EXPECT("oom_score_adj starts at 0", slurp("/proc/self/oom_score_adj", b, sizeof b) > 0 && strcmp(b, "0\n") == 0);
        EXPECT("loginuid is unset", slurp("/proc/self/loginuid", b, sizeof b) > 0 && strcmp(b, "4294967295\n") == 0);
        EXPECT("coredump_filter reads its default", slurp("/proc/self/coredump_filter", b, sizeof b) > 0 && strcmp(b, "00000033\n") == 0);
        EXPECT("cpuset is the root", slurp("/proc/self/cpuset", b, sizeof b) > 0 && strcmp(b, "/\n") == 0);
        EXPECT("oom_score_adj reads back a negative value", put("/proc/self/oom_score_adj", "-500\n") && slurp("/proc/self/oom_score_adj", b, sizeof b) > 0 && strcmp(b, "-500\n") == 0);
        EXPECT("a child inherits oom_score_adj", (p = fork()) >= 0 && (p == 0 ? (_exit(slurp("/proc/self/oom_score_adj", b, sizeof b) > 0 && strcmp(b, "-500\n") == 0 ? 0 : 1), 0) :
            waitpid(p, &st, 0) == p && WIFEXITED(st) && WEXITSTATUS(st) == 0));
        EXPECT("oom_score_adj above 1000 is EINVAL", ({ int fd = open("/proc/self/oom_score_adj", O_WRONLY); int r = fd < 0 ? 0 : (write(fd, "1001\n", 5) == -1 && errno == EINVAL); if (fd >= 0) close(fd); r; }));
        EXPECT("oom_score_adj rejects text", ({ int fd = open("/proc/self/oom_score_adj", O_WRONLY); int r = fd < 0 ? 0 : (write(fd, "x\n", 2) == -1 && errno == EINVAL); if (fd >= 0) close(fd); r; }));
        EXPECT("oom_score_adj can be set back to 0", put("/proc/self/oom_score_adj", "0\n") && slurp("/proc/self/oom_score_adj", b, sizeof b) > 0 && strcmp(b, "0\n") == 0);
        EXPECT("/proc/self lists oom_score_adj", ({ DIR *d = opendir("/proc/self"); struct dirent *e; int seen = 0; while (d && (e = readdir(d))) if (!strcmp(e->d_name, "oom_score_adj")) seen = 1; if (d) closedir(d); seen; }));
    }
    {
        /* /proc/PID/fdinfo: position, flags, mount and inode of each open
         * descriptor, and what its kind adds. */
        char b[400], path[64];
        int f = open("/proc/self/exe", O_RDONLY | O_CLOEXEC), e = eventfd(0, 0), n = inotify_init1(0), w = -1;
        char c5[5];
        uint64_t one = 5;
        EXPECT("fdinfo of a file starts at position 0", f >= 0 && (snprintf(path, sizeof path, "/proc/self/fdinfo/%d", f), slurp(path, b, sizeof b)) > 0 && strncmp(b, "pos:\t0\n", 7) == 0);
        EXPECT("fdinfo follows the position", read(f, c5, 5) == 5 && slurp(path, b, sizeof b) > 0 && strncmp(b, "pos:\t5\n", 7) == 0);
        EXPECT("fdinfo flags carry O_CLOEXEC", strstr(b, "flags:\t02000000\n") != NULL);
        EXPECT("fdinfo has mnt_id and ino", strstr(b, "\nmnt_id:\t") != NULL && strstr(b, "\nino:\t") != NULL);
        EXPECT("an eventfd shows its count", e >= 0 && write(e, &one, 8) == 8 && (snprintf(path, sizeof path, "/proc/self/fdinfo/%d", e), slurp(path, b, sizeof b)) > 0 && strstr(b, "eventfd-count: 0000000000000005\n") != NULL);
        EXPECT("an inotify instance lists its watches", n >= 0 && (w = inotify_add_watch(n, ".", IN_MODIFY | IN_ONESHOT)) > 0 && (snprintf(path, sizeof path, "/proc/self/fdinfo/%d", n), slurp(path, b, sizeof b)) > 0
               && ({ int wd = 0; unsigned ino, sdev, mask; char *q = strstr(b, "inotify wd:"); q && sscanf(q, "inotify wd:%d ino:%x sdev:%x mask:%x", &wd, &ino, &sdev, &mask) == 4 && wd == w && mask == (IN_MODIFY | IN_ONESHOT); }));
        EXPECT("a pidfd shows the process", ({ int pf = syscall(434, getpid(), 0), r = 0; char want[32]; if (pf >= 0) { snprintf(path, sizeof path, "/proc/self/fdinfo/%d", pf); snprintf(want, sizeof want, "Pid:\t%d\n", (int)getpid()); r = slurp(path, b, sizeof b) > 0 && strstr(b, want) != NULL; close(pf); } r; }));
        EXPECT("fdinfo lists the open descriptors", ({ DIR *d = opendir("/proc/self/fdinfo"); struct dirent *de; int seen = 0; char nm[16]; snprintf(nm, sizeof nm, "%d", f); while (d && (de = readdir(d))) if (!strcmp(de->d_name, nm)) seen = 1; if (d) closedir(d); seen; }));
        EXPECT("fdinfo of a closed descriptor does not open", ({ int g = open("/proc/self/stat", O_RDONLY), r = 0; if (g >= 0) { close(g); snprintf(path, sizeof path, "/proc/self/fdinfo/%d", g); r = open(path, O_RDONLY) < 0 && errno == ENOENT; } r; }));
        EXPECT("/proc/self lists fdinfo", ({ DIR *d = opendir("/proc/self"); struct dirent *de; int seen = 0; while (d && (de = readdir(d))) if (!strcmp(de->d_name, "fdinfo")) seen = 1; if (d) closedir(d); seen; }));
        if (f >= 0) close(f);
        if (e >= 0) close(e);
        if (n >= 0) close(n);
    }
    {
        /* /proc/PID/maps: the regions the process really has. */
        static char mb[16384];
        char *a = mmap(NULL, 8 * 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        char *sh = mmap(NULL, 2 * 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
                a[0] = 1;                                    /* touch one page; the rest stay untouched */
        EXPECT("maps lists an anonymous mapping", a != MAP_FAILED && slurp("/proc/self/maps", mb, sizeof mb) > 0
               && maps_has(mb, (unsigned long)a, (unsigned long)a + 8 * 4096, "rw-p", NULL));
        EXPECT("maps lists a shared mapping with s", sh != MAP_FAILED && slurp("/proc/self/maps", mb, sizeof mb) > 0
               && maps_has(mb, (unsigned long)sh, (unsigned long)sh + 2 * 4096, "rw-s", NULL));
        EXPECT("maps drops a mapping when it is unmapped", munmap(a, 8 * 4096) == 0 && slurp("/proc/self/maps", mb, sizeof mb) > 0
               && !maps_has(mb, (unsigned long)a, (unsigned long)a + 1, "rw-p", NULL) && !maps_has(mb, (unsigned long)a, (unsigned long)a + 1, "r-xp", NULL));
        EXPECT("maps shows a PROT_NONE page with no permissions", ({ char *g = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0); int r = 0; if (g != MAP_FAILED && mprotect(g, 4096, PROT_NONE) == 0 && slurp("/proc/self/maps", mb, sizeof mb) > 0) r = maps_has(mb, (unsigned long)g, (unsigned long)g + 4096, "---p", NULL); r; }));
        EXPECT("maps has a [heap] after brk grows", ({ char *b0 = (char *)syscall(SYS_brk, 0); int r = 0; if ((char *)syscall(SYS_brk, b0 + 3 * 4096) == b0 + 3 * 4096) { b0[0] = 1; r = slurp("/proc/self/maps", mb, sizeof mb) > 0 && maps_has(mb, (unsigned long)b0, (unsigned long)b0 + 3 * 4096, "rw-p", "[heap]"); } r; }));
        EXPECT("maps has [stack] and [vdso]", strstr(mb, "[stack]\n") != NULL && strstr(mb, "[vdso]\n") != NULL);
        EXPECT("maps lines end at column 74 for names", ({ char *q = strstr(mb, "[stack]"); q && q[-1] == ' ' && ({ char *l = q; while (l > mb && l[-1] != '\n') l--; (size_t)(q - l) == 73; }); }));
    }
    {
        /* /proc/PID/maps names the files mappings come from, with the
           offset and inode, as debuggers and profilers read them. */
        static char mb[65536];
        char self[256], nm[300];
        const char *fp = "/tmp/t_proc_mapped";
        unsigned long e, off, ino;
        struct stat sb;
        ssize_t sl = readlink("/proc/self/exe", self, sizeof self - 1);
        int fd = open(fp, O_RDWR | O_CREAT | O_TRUNC, 0644);
        char page[4096];
        memset(page, 'm', sizeof page);
        int ok = sl > 0 && fd >= 0 && write(fd, page, 4096) == 4096 && write(fd, page, 4096) == 4096 && write(fd, page, 4096) == 4096 && fstat(fd, &sb) == 0;
        if (sl > 0) self[sl] = 0;
        char *m = ok ? mmap(NULL, 2 * 4096, PROT_READ, MAP_PRIVATE, fd, 4096) : MAP_FAILED;
        if (fd >= 0) close(fd);
        EXPECT("maps names the program's own file at its code", sl > 0 && slurp_all("/proc/self/maps", mb, sizeof mb, 4096) > 0
               && maps_has(mb, (unsigned long)main, (unsigned long)main + 1, "r-xp", self));
        EXPECT("maps names a mapped file, with its offset and inode, after its descriptor is closed", m != MAP_FAILED && slurp_all("/proc/self/maps", mb, sizeof mb, 4096) > 0
               && maps_at(mb, (unsigned long)m, &e, &off, &ino, nm, sizeof nm) && e == (unsigned long)m + 2 * 4096 && off == 4096 && ino == sb.st_ino && !strcmp(nm, fp));
        EXPECT("munmap of a file mapping's first page leaves the rest named, at the next offset", m != MAP_FAILED && munmap(m, 4096) == 0 && slurp_all("/proc/self/maps", mb, sizeof mb, 4096) > 0
               && !maps_at(mb, (unsigned long)m, &e, &off, &ino, nm, sizeof nm)
               && maps_at(mb, (unsigned long)m + 4096, &e, &off, &ino, nm, sizeof nm) && off == 2 * 4096 && !strcmp(nm, fp));
        char *dst = mmap(NULL, 4096, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        char *mv = m != MAP_FAILED && dst != MAP_FAILED ? mremap(m + 4096, 4096, 4096, MREMAP_MAYMOVE | MREMAP_FIXED, dst) : MAP_FAILED;
        EXPECT("mremap moves a file mapping's name with its pages", mv == dst && mv[0] == 'm' && slurp_all("/proc/self/maps", mb, sizeof mb, 4096) > 0
               && maps_at(mb, (unsigned long)mv, &e, &off, &ino, nm, sizeof nm) && off == 2 * 4096 && !strcmp(nm, fp));
        EXPECT("a forked child's maps names the same file", mv == dst && (p = fork()) >= 0 && (p == 0 ? (_exit(slurp_all("/proc/self/maps", mb, sizeof mb, 4096) > 0
               && maps_at(mb, (unsigned long)mv, &e, &off, &ino, nm, sizeof nm) && !strcmp(nm, fp) ? 0 : 1), 0) :
               (waitpid(p, &st, 0) == p && WIFEXITED(st) && WEXITSTATUS(st) == 0)));
        if (mv == dst) munmap(mv, 4096);
        /* Forty mappings of the file's first page, each a line of its own:
           more than one read of 4 KiB holds, so it comes in pieces. */
        char *many[40];
        int nmany = 0;
        fd = open(fp, O_RDONLY);
        while (fd >= 0 && nmany < 40 && (many[nmany] = mmap(NULL, 4096, PROT_READ, MAP_PRIVATE, fd, 0)) != MAP_FAILED)
            nmany++;
        if (fd >= 0) close(fd);
        EXPECT("maps longer than 4 KiB reads whole, in pieces", ({ int n = nmany == 40 ? slurp_all("/proc/self/maps", mb, sizeof mb, 1000) : 0, all = n > 4096 && n > 13 && !strcmp(mb + n - 8, "[stack]\n");
               for (int i = 0; all && i < nmany; i++) all = maps_at(mb, (unsigned long)many[i], &e, &off, &ino, nm, sizeof nm) && off == 0 && !strcmp(nm, fp);
               all; }));
        EXPECT("maps read in pieces while mappings before the place reached go away has whole lines", ({ int g = nmany == 40 ? open("/proc/self/maps", O_RDONLY) : -1, n = 0, r, all = 0;
               if (g >= 0 && (n = read(g, mb, 1500)) > 0) {
                   for (int i = 30; i < 40; i++) { munmap(many[i], 4096); many[i] = MAP_FAILED; }   /* the lowest: listed first */
                   while (n < (int)sizeof mb - 1 && (r = read(g, mb + n, 1000)) > 0) n += r;
                   mb[n] = 0;
                   all = n > 13 && !strcmp(mb + n - 8, "[stack]\n");
                   for (char *l = mb; all && *l; ) { unsigned long s0, e0, o0, i0; unsigned mj, mn; char pr[8]; char *nl = strchr(l, '\n');
                       all = nl && sscanf(l, "%lx-%lx %7s %lx %x:%x %lu", &s0, &e0, pr, &o0, &mj, &mn, &i0) == 7 && s0 < e0; l = nl ? nl + 1 : l; }
               }
               if (g >= 0) close(g);
               all; }));
        for (int i = 0; i < nmany; i++) if (many[i] != MAP_FAILED) munmap(many[i], 4096);
        unlink(fp);
    }
    EXPECT("auxv carries AT_HWCAP and AT_HWCAP2 (a C library's ifuncs read them before it has a thread pointer), AT_PAGESZ, and ends in AT_NULL", ({
           unsigned long av[64]; ssize_t n = slurp("/proc/self/auxv", (char *)av, sizeof av);
           int hw = 0, hw2 = 0, pg = 0, end = 0;
           for (int i = 0; n >= 16 && i + 1 < (int)(n / 8); i += 2) {
               if (av[i] == AT_HWCAP) hw = 1;
               if (av[i] == AT_HWCAP2) hw2 = 1;
               if (av[i] == AT_PAGESZ && av[i + 1] == 4096) pg = 1;
               if (av[i] == AT_NULL) { end = 1; break; }
           }
           hw && hw2 && pg && end; }));
    EXPECT("getauxval finds AT_HWCAP without setting errno", ({ errno = 0; getauxval(AT_HWCAP); errno == 0; }));
    {
        static char st[4096];
        struct { unsigned v, pid; } hdr = { 0x20080522, 0 };
        struct { unsigned e, p, i; } cd[2];
        unsigned long long eff = 0, bnd = 0;
        const char *q;
        int got = slurp("/proc/self/status", st, sizeof st) > 0 && syscall(SYS_capget, &hdr, cd) == 0;
        EXPECT("status has CapInh, CapPrm, CapEff, CapBnd and CapAmb", got && strstr(st, "\nCapInh:\t") && strstr(st, "\nCapPrm:\t") && strstr(st, "\nCapEff:\t") && strstr(st, "\nCapBnd:\t") && strstr(st, "\nCapAmb:\t0000000000000000\n"));
        EXPECT("CapEff is what capget says", got && (q = strstr(st, "\nCapEff:\t")) && sscanf(q + 9, "%llx", &eff) == 1 && eff == (((unsigned long long)cd[1].e << 32) | cd[0].e));
        EXPECT("dropping a capability from the bounding set shows in CapBnd", got && prctl(PR_CAPBSET_DROP, 13) == 0 && slurp("/proc/self/status", st, sizeof st) > 0
               && (q = strstr(st, "\nCapBnd:\t")) && sscanf(q + 9, "%llx", &bnd) == 1 && !(bnd >> 13 & 1) && (bnd >> 12 & 1));
    }
    EXPECT("readlink of /proc/self is the caller's id", ({ char lb[32], want[32]; ssize_t r = readlink("/proc/self", lb, sizeof lb - 1);
           snprintf(want, sizeof want, "%d", (int)getpid()); r > 0 && (lb[r] = 0, strcmp(lb, want) == 0); }));
    EXPECT("a memfd at a three- or four-digit descriptor opens read-only through /proc/self/fd/N", ({
           /* Firefox's parent makes its frozen shared memory this way; past
              descriptor 99 the open used to fail with ENOENT */
           int m = syscall(SYS_memfd_create, "t", 1U), ok = m >= 0 && write(m, "xy", 2) == 2;
           struct rlimit rl; int at[2] = { 137, 1003 };
           if (getrlimit(RLIMIT_NOFILE, &rl) == 0 && rl.rlim_cur < 1004) { rl.rlim_cur = rl.rlim_max; setrlimit(RLIMIT_NOFILE, &rl); }
           if (getrlimit(RLIMIT_NOFILE, &rl) == 0 && rl.rlim_cur < 1004) at[1] = (int)rl.rlim_cur - 1;
           for (int i = 0; i < 2 && ok; i++) {
               char p[40], c = 0; int r;
               ok = dup2(m, at[i]) == at[i];
               snprintf(p, sizeof p, "/proc/self/fd/%d", at[i]);
               r = ok ? open(p, O_RDONLY | O_CLOEXEC) : -1;
               ok = r >= 0 && pread(r, &c, 1, 1) == 1 && c == 'y' && write(r, "z", 1) < 0;
               if (r >= 0) close(r);
               close(at[i]);
           }
           if (m >= 0) close(m);
           ok; }));
    /* pread on a /proc file reads its text from an offset and leaves the position alone
     * (the .NET runtime reads /proc/PID/stat this way). */
    EXPECT("pread reads a /proc file from an offset and keeps the descriptor's position",
           ({ char a[256], b[256], c[8]; int ok = 0, f = open("/proc/self/stat", O_RDONLY);
              if (f >= 0) {
                  ssize_t n = pread(f, a, sizeof a - 1, 0), m = pread(f, c, 4, 2);
                  ssize_t r = read(f, b, 4);
                  ok = n > 8 && m == 4 && r == 4 && memcmp(c, a + 2, 4) == 0 && memcmp(b, a, 4) == 0;
                  close(f);
              }
              ok; }));
    /* A program that keeps a /proc file open reads it again after a seek to the start. */
    EXPECT("lseek to the start of a /proc file reads it again",
           ({
               static const char *const names[] = {"/proc/meminfo", "/proc/stat", "/proc/net/tcp", "/proc/net/tcp6",
                                                   "/proc/net/dev", "/proc/self/maps", "/proc/self/status"};
               int ok = 1;
               for (unsigned i = 0; i < sizeof names / sizeof names[0]; i++) {
                   char a[8], b[4096];
                   int f = open(names[i], O_RDONLY);
                   int one = f >= 0 && read(f, a, 4) == 4;
                   while (one && read(f, b, sizeof b) > 0) {
                   }
                   ok = ok && one && lseek(f, 0, SEEK_SET) == 0 && read(f, b, 4) == 4 && memcmp(a, b, 4) == 0;
                   if (f >= 0) close(f);
               }
               ok;
           }));
    EXPECT("lseek inside a /proc file moves the position",
           ({
               char a[16], b[16];
               int f = open("/proc/net/tcp", O_RDONLY);
               int ok = f >= 0 && read(f, a, 10) == 10 && lseek(f, -4, SEEK_CUR) == 6 && read(f, b, 4) == 4 &&
                        memcmp(a + 6, b, 4) == 0 && lseek(f, 2, SEEK_SET) == 2 && read(f, b, 4) == 4 && memcmp(a + 2, b, 4) == 0;
               if (f >= 0) close(f);
               ok;
           }));
    /* The times in /proc/PID/stat are the whole process's: ps and top read them. */
    EXPECT("utime in /proc/self/stat counts the time of another thread",
           ({
               pthread_t t;
               unsigned long u = 0, v = 0;
               int ok = proc_utime("/proc/self/stat", &u) && pthread_create(&t, NULL, burn, NULL) == 0;
               if (ok) pthread_join(t, NULL);
               ok && proc_utime("/proc/self/stat", &v) && v >= u + 15 && v < u + 500;
           }));
    /* A reader that preads a file in pieces until it returns 0 (gdb does with /proc/PID/maps)
     * gets to the end: pread never hands out the same text for every offset. */
    EXPECT("pread of /proc/self/maps in pieces ends",
           ({ char b[128]; int ok = 0, f = open("/proc/self/maps", O_RDONLY);
              if (f >= 0) {
                  off_t off = 0; ssize_t n = 0; int i;
                  for (i = 0; i < 4000 && (n = pread(f, b, sizeof b, off)) > 0; i++) off += n;
                  ok = i < 4000 && n <= 0;
                  close(f);
              }
              ok; }));
    if (begin("the auxiliary vector names the program file (AT_EXECFN)")) {
        /* Rust's standard library reads it at start-up (getauxval(AT_EXECFN) = 31) and takes its length. */
        const char *fn = (const char *)getauxval(AT_EXECFN);
        if (!fn) fail("AT_EXECFN is missing");
        else if (strlen(fn) < 5 || strstr(fn, "t_proc") == NULL) fail("AT_EXECFN is \"%s\"", fn);
        else pass();
    }
    if (begin("/proc/self/exe of a program run through a hard link names that link")) {
        char me[256]; ssize_t n = readlink("/proc/self/exe", me, sizeof me - 1);
        int st = -1, ok = 0;
        if (n > 0) {
            me[n] = 0;
            char hl[300];
            snprintf(hl, sizeof hl, "%s_hl", me);       /* next to the program: the same file system */
            unlink(hl);
            ok = link(me, hl) == 0;
            if (ok) {
                pid_t c = fork();
                if (c == 0) { execl(hl, "t_proc_hl", "exe", hl, (char *)0); _exit(91); }
                waitpid(c, &st, 0);
                unlink(hl);
            }
        }
        if (ok && WIFEXITED(st) && WEXITSTATUS(st) == 0) pass(); else fail("link %d, status %d", ok, st);
    }
    return done();
}
