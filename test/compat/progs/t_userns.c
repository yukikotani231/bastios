/* What an unprivileged user needs for a rootless container (runc, crun):
 * a user namespace the user maps itself into, the mounts and capabilities
 * its root has there, and a few smaller things that runc leans on:
 * chown of its own pipes, a hard descriptor limit above the table's size,
 * /dev/full, and /proc/self/fd/N of a file in a tmpfs it mounted. */
#define _GNU_SOURCE
#include "compat.h"
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <net/if.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/statfs.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <sys/wait.h>

#define NOBODY 65534
#define MNT "/tmp/userns_t"

static int in_child(int (*f)(void)) {
    pid_t c = fork();
    if (c == 0) _exit(f() ? 0 : 1);
    int st; return waitpid(c, &st, 0) == c && WIFEXITED(st) && WEXITSTATUS(st) == 0;
}

static int as_nobody(void) {
    return setresgid(NOBODY, NOBODY, NOBODY) == 0 && setresuid(NOBODY, NOBODY, NOBODY) == 0;
}

static int write_str(const char *path, const char *s, size_t n) {
    int f = open(path, O_WRONLY);
    if (f < 0) return -1;
    int r = write(f, s, n);
    close(f);
    return r;
}

/* The way crun opens them, and a shell's > does: O_CREAT and O_TRUNC on a
 * file that is already there. */
static int write_trunc(const char *path, const char *s, size_t n) {
    int f = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0700);
    if (f < 0) return -1;
    int r = write(f, s, n);
    close(f);
    return r;
}

/* Runs f as nobody in a child that has its own user namespace, mapped the
 * way runc maps a rootless container: this process (the parent, in the
 * first namespace) writes "0 65534 1" to the child's uid_map and gid_map
 * after "deny" to setgroups, counting a NUL at the end of the text. The
 * child then becomes root there, with f as what it does next. */
static int in_userns(int (*f)(void), int mntns) {
    int up[2], down[2];
    if (pipe(up) || pipe(down)) return 0;
    pid_t c = fork();
    if (c == 0) {
        char b;
        if (!as_nobody() || unshare(CLONE_NEWUSER) != 0) _exit(10);
        if (write(up[1], "x", 1) != 1 || read(down[0], &b, 1) != 1) _exit(11);
        if (setresuid(0, 0, 0) != 0 || setresgid(0, 0, 0) != 0) _exit(12);
        if (mntns && unshare(CLONE_NEWNS) != 0) _exit(13);
        _exit(f() ? 0 : 1);
    }
    char b, path[64], map[32];
    if (read(up[0], &b, 1) != 1) return 0;
    snprintf(path, sizeof path, "/proc/%d/setgroups", c);
    int ok = write_str(path, "deny", 4) == 4;
    int n = snprintf(map, sizeof map, "0 %d 1\n", NOBODY) + 1;      /* the NUL counts, as runc's length does */
    snprintf(path, sizeof path, "/proc/%d/uid_map", c);
    ok = ok && write_str(path, map, n) == n;
    snprintf(path, sizeof path, "/proc/%d/gid_map", c);
    ok = ok && write_str(path, map, n) == n;
    ok = ok && write(down[1], "y", 1) == 1;
    int st;
    return waitpid(c, &st, 0) == c && ok && WIFEXITED(st) && WEXITSTATUS(st) == 0;
}

/* crun unshares the user namespace in the process that later maps it, so
 * the file it opens for writing belongs to the caller itself, in the
 * namespace the caller just made. */
static int map_own_after_unshare(void) {
    if (!as_nobody() || unshare(CLONE_NEWUSER) != 0) return 0;
    char map[32];
    int n = snprintf(map, sizeof map, "0 %d 1\n", NOBODY);
    return write_trunc("/proc/self/setgroups", "deny", 4) == 4 && write_trunc("/proc/self/uid_map", map, n) == n
        && write_trunc("/proc/self/gid_map", map, n) == n;
}

/* A user namespace inside one: its map names ids of the namespace around
 * it (an id that one does not map is refused), and reads back the same way
 * while the host ids stay what permissions use. */
static int nested_userns(void) {
    if (!map_own_after_unshare() || getuid() != 0) return 0;
    if (unshare(CLONE_NEWUSER) != 0) return 0;
    if (write_trunc("/proc/self/setgroups", "deny", 4) != 4) return 0;
    if (write_trunc("/proc/self/uid_map", "0 5 1\n", 6) != -1 || errno != EPERM) return 0;
    if (write_trunc("/proc/self/uid_map", "7 0 1\n", 6) != 6) return 0;
    if (write_trunc("/proc/self/gid_map", "7 0 1\n", 6) != 6) return 0;
    char t[64];
    int f = open("/proc/self/uid_map", O_RDONLY);
    int n = f < 0 ? -1 : read(f, t, sizeof t - 1);
    if (f >= 0) close(f);
    if (n <= 0) return 0;
    t[n] = 0;
    return getuid() == 7 && strstr(t, "         7          0          1") != NULL;
}

/* The root of a user namespace has the capabilities over the namespaces of
 * the user namespaces made inside it: it joins the UTS and network
 * namespaces a child user namespace made and sets the hostname there. */
static int parent_over_child_namespaces(void) {
    int up[2], down[2];
    if (pipe(up) || pipe(down)) return 0;
    pid_t c = fork();
    if (c == 0) {
        char b, name[64];
        if (unshare(CLONE_NEWUSER) != 0) _exit(10);
        if (write_trunc("/proc/self/setgroups", "deny", 4) != 4) _exit(11);
        if (write_trunc("/proc/self/uid_map", "0 0 1\n", 6) != 6) _exit(12);
        if (write_trunc("/proc/self/gid_map", "0 0 1\n", 6) != 6) _exit(13);
        if (unshare(CLONE_NEWUTS | CLONE_NEWNET) != 0) _exit(14);
        if (sethostname("inner", 5) != 0) _exit(15);
        if (write(up[1], "x", 1) != 1 || read(down[0], &b, 1) != 1) _exit(16);
        _exit(0);
    }
    char b;
    int ok = read(up[0], &b, 1) == 1;
    char path[64];
    snprintf(path, sizeof path, "/proc/%d/ns/uts", (int)c);
    int fu = open(path, O_RDONLY);
    snprintf(path, sizeof path, "/proc/%d/ns/net", (int)c);
    int fn = open(path, O_RDONLY);
    ok = ok && fu >= 0 && fn >= 0;
    pid_t j = ok ? fork() : -1;
    if (j == 0) {
        char name[64];
        if (setns(fu, CLONE_NEWUTS) != 0) _exit(1);
        if (gethostname(name, sizeof name) != 0 || strcmp(name, "inner") != 0) _exit(2);
        if (sethostname("outer2", 6) != 0) _exit(3);
        if (setns(fn, CLONE_NEWNET) != 0) _exit(4);
        _exit(0);
    }
    int jst = 0;
    ok = ok && j > 0 && waitpid(j, &jst, 0) == j && WIFEXITED(jst) && WEXITSTATUS(jst) == 0;
    if (!ok && j > 0 && WIFEXITED(jst)) errno = 1000 + WEXITSTATUS(jst);
    ok = write(down[1], "y", 1) == 1 && ok;
    int st = 0;
    ok = waitpid(c, &st, 0) == c && WIFEXITED(st) && WEXITSTATUS(st) == 0 && ok;
    if (fu >= 0) close(fu);
    if (fn >= 0) close(fn);
    return ok;
}

/* And the reverse: a user namespace made inside another has no capability
 * over the UTS, mount and network namespaces of the one around it, even
 * when its root is the only one there. */
static int child_not_over_parent_namespaces(void) {
    if (unshare(CLONE_NEWUTS | CLONE_NEWNS | CLONE_NEWNET) != 0) return 0;
    mkdir("/tmp/ud_cm", 0755);
    pid_t c = fork();
    if (c == 0) {
        if (unshare(CLONE_NEWUSER) != 0) _exit(10);
        if (write_trunc("/proc/self/setgroups", "deny", 4) != 4) _exit(11);
        if (write_trunc("/proc/self/uid_map", "0 0 1\n", 6) != 6) _exit(12);
        if (write_trunc("/proc/self/gid_map", "0 0 1\n", 6) != 6) _exit(13);
        if (sethostname("x", 1) != -1 || errno != EPERM) _exit(1);
        if (mount("t", "/tmp/ud_cm", "tmpfs", 0, 0) != -1 || errno != EPERM) _exit(2);
        _exit(0);
    }
    int st = 0;
    int ok = waitpid(c, &st, 0) == c && WIFEXITED(st) && WEXITSTATUS(st) == 0;
    if (!ok && WIFEXITED(st)) errno = 1000 + WEXITSTATUS(st);
    rmdir("/tmp/ud_cm");
    return ok;
}

/* ps prints the owner of /proc/PID: in a user namespace that maps the
 * caller to 0, the directory and the files in it read as owned by 0, not as
 * the host user the overflow id stands for. */
static int proc_owner_mapped(void) {
    const char *paths[] = {"/proc/self", "/proc/self/status", "/proc/self/stat", "/proc/self/cmdline", "/proc/self/fd", "/proc/self/exe"};
    for (int i = 0; i < 6; i++) {
        struct stat st;
        if (stat(paths[i], &st) != 0) { printf("stat %s %d\n", paths[i], errno), fflush(stdout); return 0; }
        if (st.st_uid != 0 || st.st_gid != 0) { printf("%s owner %u:%u\n", paths[i], st.st_uid, st.st_gid), fflush(stdout); return 0; }
    }
    return 1;
}

/* After pivot_root, on a directory of the disk, runc's check that a directory descriptor reads back as
 * the path it opened (/proc/self/fd/N names the path from the new root). */
static char pivot_dir[256];

static int fdlink_after_pivot(void) {
    int pd = open("/proc/self/fd", O_RDONLY | O_DIRECTORY);
    if (pd < 0 || mount(pivot_dir, pivot_dir, 0, MS_BIND | MS_REC, 0) != 0) return 0;
    if (chdir(pivot_dir) != 0) return 0;
    mkdir("proc", 0755);                     /* while the old /proc is in sight: without one, a new one is refused */
    if (mount("proc", "proc", "proc", 0, 0) != 0) { printf("proc %d\n", errno); return 0; }
    if (syscall(SYS_pivot_root, ".", ".") != 0) return 0;
    if (umount2(".", MNT_DETACH) != 0 || chdir("/") != 0) return 0;
    mkdir("/m", 0755);
    mkdir("/b", 0755);
    if (mkdir("/sub/q", 0755) != 0) { printf("mkdir sub/q %d\n", errno); return 0; }
    if (mount("t", "/m", "tmpfs", 0, 0) != 0) { printf("tmpfs m %d\n", errno); return 0; }
    mkdir("/m/p", 0755);
    if (mount("/sub/q", "/b", 0, MS_BIND, 0) != 0) { printf("bind b %d\n", errno); return 0; }
    mkdir("/sub/pts", 0755);
    if (mount("devpts", "/sub/pts", "devpts", 0, 0) != 0) { printf("devpts %d\n", errno); return 0; }
    close(open("/sub/f1", O_CREAT | O_WRONLY, 0644));
    close(open("/m/f2", O_CREAT | O_WRONLY, 0644));
    const char *names[9] = {"/", "/sub", "/m", "/m/p", "/b", "/b", "/sub/pts", "/sub/f1", "/m/f2"};
    for (int i = 0; i < 9; i++) {
        int fd = i < 7 ? open(names[i], O_PATH | O_DIRECTORY | O_CLOEXEC) : open(names[i], O_RDONLY);
        char num[16], got[64];
        snprintf(num, sizeof num, "%d", fd);
        ssize_t n = fd < 0 ? -1 : readlinkat(pd, num, got, sizeof got - 1);
        if (n < 0) { printf("readlink %s %d\n", names[i], errno); return 0; }
        got[n] = 0;
        if (strcmp(got, names[i]) != 0) {
            printf("fd of %s reads %s\n", names[i], got);
            return 0;
        }
    }
    /* Mounting on a file through its descriptor (runc's way to bind devices into a container) */
    int tf = open("/m/f2", O_PATH | O_CLOEXEC);
    char tp[64];
    snprintf(tp, sizeof tp, "/proc/self/fd/%d", tf);
    if (tf < 0 || mount("/sub/f1", tp, 0, MS_BIND, 0) != 0) {
        printf("bind onto %s: errno %d\n", tp, errno);
        return 0;
    }
    return 1;
}

/* Root of a user namespace goes back into a mount, UTS, IPC or network
 * namespace that it made (runc's way into a container), and not into the first
 * mount or IPC one. */
static int setns_own_kinds(void) {
    int m = open("/proc/self/ns/mnt", O_RDONLY);
    int first = open("/proc/1/ns/mnt", O_RDONLY);
    int first_ipc = open("/proc/1/ns/ipc", O_RDONLY);
    if (unshare(CLONE_NEWUTS | CLONE_NEWNET | CLONE_NEWIPC) != 0) return 0;
    int u = open("/proc/self/ns/uts", O_RDONLY);
    int n = open("/proc/self/ns/net", O_RDONLY);
    int i = open("/proc/self/ns/ipc", O_RDONLY);
    if (m < 0 || first < 0 || first_ipc < 0 || u < 0 || n < 0 || i < 0) return 0;
    if (setns(first, CLONE_NEWNS) != -1 || errno != EPERM) return 0;
    if (setns(first_ipc, CLONE_NEWIPC) != -1 || errno != EPERM) return 0;
    pid_t c = fork();
    if (c == 0) {
        if (unshare(CLONE_NEWNS | CLONE_NEWUTS | CLONE_NEWNET | CLONE_NEWIPC) != 0) _exit(1);
        if (setns(m, CLONE_NEWNS) != 0 || setns(u, CLONE_NEWUTS) != 0 || setns(n, CLONE_NEWNET) != 0 || setns(i, CLONE_NEWIPC) != 0) _exit(2);
        _exit(0);
    }
    int st;
    return waitpid(c, &st, 0) == c && WIFEXITED(st) && WEXITSTATUS(st) == 0;
}

/* A user without CAP_SYS_ADMIN is refused setns, even into the namespaces it
 * is already in (LTP setns01 relies on it). */
static int setns_unprivileged(void) {
    if (!as_nobody()) return 0;
    const char *names[] = {"mnt", "uts", "ipc", "net", "pid"};
    int types[] = {CLONE_NEWNS, CLONE_NEWUTS, CLONE_NEWIPC, CLONE_NEWNET, CLONE_NEWPID};
    for (int i = 0; i < 5; i++) {
        char path[32];
        snprintf(path, sizeof path, "/proc/self/ns/%s", names[i]);
        int f = open(path, O_RDONLY);
        if (f < 0 || setns(f, types[i]) != -1 || errno != EPERM) return 0;
        close(f);
    }
    return 1;
}

/* The root of a user namespace joins the mount namespace of a process in a
 * user namespace it made (runc's remapping thread joins the container's). */
static int setns_child_mntns(void) {
    int up[2], down[2];
    if (pipe(up) || pipe(down)) return 0;
    pid_t c = fork();
    if (c == 0) {
        char b;
        if (unshare(CLONE_NEWUSER) != 0) _exit(10);
        if (write(up[1], "x", 1) != 1 || read(down[0], &b, 1) != 1) _exit(11);
        if (setresuid(0, 0, 0) != 0 || unshare(CLONE_NEWNS) != 0) _exit(12);
        if (write(up[1], "y", 1) != 1 || read(down[0], &b, 1) != 1) _exit(13);
        _exit(0);
    }
    char b, path[64];
    if (read(up[0], &b, 1) != 1) return 0;
    snprintf(path, sizeof path, "/proc/%d/setgroups", c);
    int ok = write_str(path, "deny", 4) == 4;
    snprintf(path, sizeof path, "/proc/%d/uid_map", c);
    ok = ok && write_str(path, "0 0 1\n", 6) == 6;
    snprintf(path, sizeof path, "/proc/%d/gid_map", c);
    ok = ok && write_str(path, "0 0 1\n", 6) == 6;
    ok = ok && write(down[1], "y", 1) == 1 && read(up[0], &b, 1) == 1;
    snprintf(path, sizeof path, "/proc/%d/ns/mnt", c);
    int f = open(path, O_RDONLY);
    ok = ok && f >= 0 && setns(f, CLONE_NEWNS) == 0;
    int err = errno;
    write(down[1], "z", 1);
    int st;
    waitpid(c, &st, 0);
    errno = err;
    return ok;
}

/* The root of a user namespace joins a PID namespace it made, so that its
 * children start there (crun exec's way into a container); a user outside
 * is refused. */
static int pidns_join_by_owner(void) {
    int up[2], down[2], gdown[2];
    if (pipe(up) || pipe(down) || pipe(gdown)) return 0;
    pid_t c = fork();
    if (c == 0) {
        char b;
        if (!as_nobody() || unshare(CLONE_NEWUSER) != 0) _exit(10);
        char map[32];
        int n = snprintf(map, sizeof map, "0 %d 1\n", NOBODY);
        if (write_trunc("/proc/self/setgroups", "deny", 4) != 4 || write_trunc("/proc/self/uid_map", map, n) != n
            || write_trunc("/proc/self/gid_map", map, n) != n) _exit(11);
        if (unshare(CLONE_NEWPID) != 0) _exit(12);
        int rd[2];
        if (pipe(rd)) _exit(13);
        pid_t g = fork();
        if (g == 0) {
            if (getpid() != 1) _exit(1);
            if (write(rd[1], "x", 1) != 1 || read(gdown[0], &b, 1) != 1) _exit(2);
            _exit(0);
        }
        if (g < 0 || read(rd[0], &b, 1) != 1) _exit(14);
        if (write(up[1], &g, sizeof g) != sizeof g || read(down[0], &b, 1) != 1) _exit(15);
        char path[64];
        snprintf(path, sizeof path, "/proc/%d/ns/pid", (int)g);
        int f = open(path, O_RDONLY);
        if (f < 0 || setns(f, CLONE_NEWPID) != 0) _exit(16);
        pid_t h = fork();
        if (h == 0) _exit(getpid() == 2 ? 0 : 1);
        int st;
        if (h < 0 || waitpid(h, &st, 0) != h || !WIFEXITED(st) || WEXITSTATUS(st) != 0) _exit(17);
        if (write(gdown[1], "z", 1) != 1) _exit(18);
        _exit(0);
    }
    pid_t g;
    char path[64];
    int ok = as_nobody() && read(up[0], &g, sizeof g) == sizeof g;
    snprintf(path, sizeof path, "/proc/%d/ns/pid", (int)g);
    int f = ok ? open(path, O_RDONLY) : -1;
    ok = ok && f >= 0 && setns(f, CLONE_NEWPID) == -1 && errno == EPERM;
    ok = ok && write(down[1], "y", 1) == 1;
    int st;
    return waitpid(c, &st, 0) == c && ok && WIFEXITED(st) && WEXITSTATUS(st) == 0;
}

/* The user who made a user namespace joins it again with setns (rootless
 * podman's way back into the namespace its pause process holds), and is
 * root there, but cannot go to the first one. */
static int join_userns(void) {
    int up[2], down[2];
    if (pipe(up) || pipe(down)) return 0;
    pid_t c = fork();
    if (c == 0) {
        char b;
        if (!as_nobody() || unshare(CLONE_NEWUSER) != 0) _exit(10);
        char map[32];
        int n = snprintf(map, sizeof map, "0 %d 1\n", NOBODY);
        if (write_trunc("/proc/self/setgroups", "deny", 4) != 4 || write_trunc("/proc/self/uid_map", map, n) != n
            || write_trunc("/proc/self/gid_map", map, n) != n) _exit(11);
        if (write(up[1], "x", 1) != 1 || read(down[0], &b, 1) != 1) _exit(12);
        _exit(0);
    }
    char b, path[64];
    int ok = as_nobody() && read(up[0], &b, 1) == 1;
    snprintf(path, sizeof path, "/proc/%d/ns/user", c);
    int f = open(path, O_RDONLY);
    int first = open("/proc/1/ns/user", O_RDONLY);
    ok = ok && f >= 0 && first >= 0 && getuid() == NOBODY;
    ok = ok && setns(f, CLONE_NEWUSER) == 0 && getuid() == 0;
    ok = ok && setns(first, CLONE_NEWUSER) == -1 && errno == EPERM;
    ok = ok && write(down[1], "y", 1) == 1;
    int st;
    return waitpid(c, &st, 0) == c && ok && WIFEXITED(st) && WEXITSTATUS(st) == 0;
}

/* The root of a user namespace that made its own network namespace brings
 * its loopback up (crun does at start), but not in the first one. */
static int lo_up(void) {
    int s = socket(AF_INET, SOCK_DGRAM, 0);
    struct ifreq r;
    memset(&r, 0, sizeof r);
    strcpy(r.ifr_name, "lo");
    r.ifr_flags = IFF_UP;
    int e = ioctl(s, SIOCSIFFLAGS, &r);
    close(s);
    return e;
}
static int lo_up_in_own_netns(void) { return unshare(CLONE_NEWNET) == 0 && lo_up() == 0; }
static int lo_up_in_first_netns(void) { return lo_up() == -1 && errno == EPERM; }

/* A network namespace made by a process in the first user namespace: the
 * root of a user namespace made inside it does not own it. */
static int lo_up_in_foreign_netns(void) {
    return unshare(CLONE_NEWNET) == 0 && in_userns(lo_up_in_first_netns, 0);
}

static int no_mounts_without_ns(void);

/* Likewise a mount namespace, and a UTS namespace, that a process of the
 * first user namespace made: the root of a user namespace made inside it
 * owns neither. */
static int mount_in_foreign_mntns(void) {
    return unshare(CLONE_NEWNS) == 0 && in_userns(no_mounts_without_ns, 0);
}
static int hostname_denied(void) {
    return sethostname("x", 1) == -1 && errno == EPERM;
}
static int hostname_in_foreign_utsns(void) {
    return unshare(CLONE_NEWUTS) == 0 && in_userns(hostname_denied, 0);
}

/* statfs of /proc/self/fd/N is the file system of the file N holds. */
static int statfs_fd_link(void) {
    int f = open("/tmp", O_PATH | O_DIRECTORY);
    char p[40];
    struct statfs a, b;
    snprintf(p, sizeof p, "/proc/self/fd/%d", f);
    int ok = f >= 0 && statfs(p, &a) == 0 && fstatfs(f, &b) == 0 && a.f_type == b.f_type;
    close(f);
    return ok;
}

static int own_pipe(void) {
    int p[2];
    if (!as_nobody() || pipe(p)) return 0;
    if (fchown(p[0], NOBODY, NOBODY) != 0) return 0;                /* to itself: nothing to change */
    if (fchown(p[0], -1, -1) != 0) return 0;
    return fchown(p[0], 0, 0) == -1 && errno == EPERM;              /* to anyone else is root's */
}

static int hard_nofile(void) {
    struct rlimit r = {1024, 1024}, got;
    if (!as_nobody() || setrlimit(RLIMIT_NOFILE, &r) != 0) return 0;
    return getrlimit(RLIMIT_NOFILE, &got) == 0 && got.rlim_max == 1024;
}

static int dev_full(void) {
    char b[4] = {1, 1, 1, 1};
    struct stat st;
    int f = open("/dev/full", O_RDWR);
    if (f < 0 || fstat(f, &st) != 0 || major(st.st_rdev) != 1 || minor(st.st_rdev) != 7) return 0;
    return read(f, b, 4) == 4 && !b[0] && !b[3] && write(f, "x", 1) == -1 && errno == ENOSPC;
}

/* The ids a call that takes one argument leaves in the other registers
 * must not matter. */
static int ids_with_junk(void) {
    long junk1 = 0x123456789L, junk2 = 0xabcdefL;
    return syscall(SYS_setgid, 0L, junk1, junk2) == 0 && syscall(SYS_setuid, 0L, junk1, junk2) == 0
        && getuid() == 0 && getgid() == 0;
}

static int map_text(void) {
    char buf[64];
    int f = open("/proc/self/uid_map", O_RDONLY);
    int n = f < 0 ? -1 : read(f, buf, sizeof buf - 1);
    if (n <= 0) return 0;
    buf[n] = 0;
    long a, b, c;
    return sscanf(buf, "%ld %ld %ld", &a, &b, &c) == 3 && a == 0 && b == NOBODY && c == 1 && getuid() == 0;
}

static int mounts_in_own_ns(void) {
    char link[128], want[] = MNT "/f";
    if (mount("t", MNT, "tmpfs", 0, 0) != 0) return 0;
    int f = open(want, O_CREAT | O_RDWR, 0600);
    if (f < 0 || write(f, "in", 2) != 2) return 0;
    struct stat st;
    if (fstat(f, &st) != 0 || st.st_uid != 0) return 0;              /* its own: root there */
    char p[32];
    snprintf(p, sizeof p, "/proc/self/fd/%d", f);
    int n = readlink(p, link, sizeof link - 1);
    if (n != (int)strlen(want)) return 0;
    link[n] = 0;
    if (strcmp(link, want) != 0) return 0;                           /* the name it has in the namespace */
    if (mount(MNT, MNT, 0, MS_BIND, 0) != 0) return 0;
    return umount2(MNT, 0) == 0;
}

static int no_mounts_without_ns(void) {
    return mount("t", MNT, "tmpfs", 0, 0) == -1 && errno == EPERM;
}

static int caps_there(void) {
    struct { unsigned v; int pid; } h = {0x20080522, 0};
    struct { unsigned e, p, i; } d[2];
    memset(d, 0, sizeof d);
    if (syscall(SYS_capget, &h, d) != 0 || !d[0].e) return 0;        /* it holds capabilities in its namespace */
    if (prctl(PR_CAPBSET_DROP, 21 /* CAP_SYS_ADMIN */, 0, 0, 0) != 0) return 0;
    memset(d, 0, sizeof d);
    d[0].e = d[0].p = 1u << 7;                                       /* CAP_SETUID only */
    return syscall(SYS_capset, &h, d) == 0 && prctl(PR_CAPBSET_READ, 21, 0, 0, 0) == 0;
}

/* What an inner container runtime does inside a rootless container: a user
 * namespace of its own, mapped to the root around it, and a mount namespace
 * where it mounts. */
static int nested_mounts(void) {
    if (unshare(CLONE_NEWUSER) != 0) return 0;
    if (write_trunc("/proc/self/setgroups", "deny", 4) != 4 || write_trunc("/proc/self/uid_map", "0 0 1\n", 6) != 6
        || write_trunc("/proc/self/gid_map", "0 0 1\n", 6) != 6) return 0;
    if (getuid() != 0 || unshare(CLONE_NEWNS) != 0) return 0;
    return mounts_in_own_ns();
}

static int caps_not_outside(void) {
    return as_nobody() && mount("t", MNT, "tmpfs", 0, 0) == -1 && errno == EPERM;
}

int main(void) {
    setup();
    mkdir(MNT, 0755);
    if (getcwd(pivot_dir, sizeof pivot_dir - 8)) {
        strcat(pivot_dir, "/ud_pv");
        mkdir(pivot_dir, 0777);
        chmod(pivot_dir, 0777);
        char sub[300];
        snprintf(sub, sizeof sub, "%s/sub", pivot_dir);
        mkdir(sub, 0777);
        chmod(sub, 0777);
    }
    EXPECT("a process may chown its own pipe to itself, not to others", in_child(own_pipe));
    EXPECT("an unprivileged process may raise its hard descriptor limit", in_child(hard_nofile));
    EXPECT("/dev/full reads zeros and writes ENOSPC", dev_full());
    EXPECT("the first ids of a user namespace are set from one register", in_userns(ids_with_junk, 0));
    EXPECT("uid_map takes text that ends in a NUL", in_userns(map_text, 0));
    EXPECT("a process maps the user namespace it has just made itself", in_child(map_own_after_unshare));
    EXPECT("a user namespace is made inside another and mapped through it", in_child(nested_userns));
    EXPECT("whoever made a user namespace joins it with setns, and not the first one", in_child(join_userns));
    EXPECT("the root of a user namespace joins a PID namespace it made and its children start there, an outsider cannot", in_child(pidns_join_by_owner));
    EXPECT("an unprivileged user cannot setns, not even into the namespaces it is in", in_child(setns_unprivileged));
    EXPECT("root of a user namespace joins the mount, UTS, IPC and network namespaces it made, not the first mount or IPC one", in_userns(setns_own_kinds, 1));
    EXPECT("and the mount namespace of a process in a user namespace it made", in_userns(setns_child_mntns, 0));
    EXPECT("the root of a user namespace joins the UTS and network namespaces a user namespace inside it made", in_userns(parent_over_child_namespaces, 0));
    EXPECT("and a user namespace inside has none over the UTS and mount namespaces of the one around it", in_userns(child_not_over_parent_namespaces, 0));
    EXPECT("/proc/PID and the files in it belong to the mapped user of their process", in_userns(proc_owner_mapped, 0));
    EXPECT("a directory descriptor reads back from the new root after pivot_root", in_userns(fdlink_after_pivot, 1));
    EXPECT("the root of a user namespace brings loopback up in a network namespace of its own", in_userns(lo_up_in_own_netns, 0));
    EXPECT("and not in the first one", in_userns(lo_up_in_first_netns, 0));
    EXPECT("nor in one that another user namespace made", in_child(lo_up_in_foreign_netns));
    EXPECT("nor mounts in a mount namespace that another user namespace made", in_child(mount_in_foreign_mntns));
    EXPECT("nor sets the hostname of a UTS namespace that another user namespace made", in_child(hostname_in_foreign_utsns));
    EXPECT("statfs of /proc/self/fd/N answers for the file N holds", statfs_fd_link());
    EXPECT("the root of a user namespace mounts in a mount namespace of its own", in_userns(mounts_in_own_ns, 1));
    EXPECT("and not without one", in_userns(no_mounts_without_ns, 0));
    EXPECT("the root of a user namespace gives up capabilities", in_userns(caps_there, 0));
    EXPECT("a user namespace made inside one mounts in a mount namespace of its own", in_userns(nested_mounts, 0));
    EXPECT("an unprivileged user mounts nothing", in_child(caps_not_outside));
    char sub[300];
    snprintf(sub, sizeof sub, "%s/sub", pivot_dir);
    rmdir(sub);
    rmdir(pivot_dir);
    return done();
}
