/* Who may use a device, a terminal or a /proc file, and for what: the
 * access an open asked for is all its descriptor gives, O_PATH gives none,
 * /dev/pts/N belongs to whoever made it, and a terminal's signals reach only
 * the session it controls. Every check is true on Linux (run as root). */
#define _GNU_SOURCE
#include "compat.h"
#include <fcntl.h>
#include <grp.h>
#include <pty.h>
#include <sched.h>
#include <signal.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <sys/xattr.h>
#include <termios.h>

#define NOBODY 65534

/* The errno of a call that failed, 0 for one that did not. */
#define ERR(e) (errno = 0, (e) >= 0 ? 0 : errno)

/* Runs f(arg) in a child, as nobody if `drop`: its result. */
static int in_child(int drop, int (*f)(int), int arg) {
    pid_t c = fork();
    if (c == 0) {
        if (drop && (setgroups(0, 0) || setgid(NOBODY) || setuid(NOBODY))) _exit(100);
        _exit(f(arg));
    }
    int st;
    if (waitpid(c, &st, 0) != c) return -1;
    return WIFEXITED(st) ? WEXITSTATUS(st) : 200;
}

static int sysctl_write(int unused) {
    char was[64] = "", now[64] = "";
    int f = open("/proc/sys/kernel/hostname", O_RDONLY);
    if (f < 0) return 1;
    int n = read(f, was, sizeof was - 1);
    if (n <= 0) return 2;
    if (ERR(write(f, "taken\n", 6)) != EBADF) return 3;
    struct iovec v = {"taken\n", 6};
    if (ERR(writev(f, &v, 1)) != EBADF) return 4;
    close(f);
    f = open("/proc/sys/kernel/hostname", O_RDONLY);
    read(f, now, sizeof now - 1);
    return strcmp(was, now) ? 5 : 0;
}

static int mem_write(int unused) {
    static volatile int x = 1;
    int y = 2, f = open("/proc/self/mem", O_RDONLY);
    if (f < 0) return 1;
    if (ERR(pwrite(f, &y, sizeof y, (off_t)(long)&x)) != EBADF || x != 1) return 2;
    return 0;
}

static int one_way(int unused) {
    char c;
    int r = open("/dev/null", O_RDONLY), w = open("/dev/zero", O_WRONLY);
    if (r < 0 || w < 0) return 1;
    if (ERR(write(r, "x", 1)) != EBADF) return 2;
    if (ERR(read(w, &c, 1)) != EBADF) return 3;
    if ((fcntl(r, F_GETFL) & O_ACCMODE) != O_RDONLY || (fcntl(w, F_GETFL) & O_ACCMODE) != O_WRONLY) return 4;
    return 0;
}

static int path_only(int unused) {
    static const char *names[] = {"/dev/console", "/dev/zero", "/dev/loop0", 0};
    for (int i = 0; names[i]; i++) {
        char c[8];
        struct stat st;
        struct termios t;
        int f = open(names[i], O_PATH);
        if (f < 0 && errno == ENOENT) continue;
        if (f < 0) return 1 + i * 10;
        if (ERR(read(f, c, 1)) != EBADF) return 2 + i * 10;
        if (ERR(write(f, "x", 1)) != EBADF) return 3 + i * 10;
        if (ERR(ioctl(f, TCGETS, &t)) != EBADF) return 4 + i * 10;
        if (fstat(f, &st) != 0 || S_ISREG(st.st_mode)) return 5 + i * 10;
        close(f);
    }
    return 0;
}

static int shared_devices(int unused) {
    static const char *names[] = {"/dev/null", "/dev/zero", "/dev/full", "/dev/random", "/dev/urandom", 0};
    for (int i = 0; names[i]; i++) {
        struct stat st;
        if (stat(names[i], &st) != 0 || (st.st_mode & 0777) != 0666 || st.st_uid != 0) return 1 + i * 10;
        if (access(names[i], R_OK | W_OK) != 0) return 2 + i * 10;
        int f = open(names[i], O_RDWR);
        if (f < 0) return 3 + i * 10;
        close(f);
    }
    return 0;
}

/* The devices a person at the machine types on, sees and hears: not for
 * others to open. (Any that the machine lacks is skipped.) */
static int private_devices(int unused) {
    static const char *names[] = {"/dev/input/event0", "/dev/input/mice", "/dev/fb0", "/dev/snd/controlC0",
                                  "/dev/snd/pcmC0D0c", "/dev/rtc0", "/dev/ttyUSB0", "/dev/console", "/dev/loop0", 0};
    for (int i = 0; names[i]; i++) {
        struct stat st;
        if (stat(names[i], &st) != 0) continue;
        if (st.st_mode & 0007) return 1 + i * 10;
        int e = ERR(open(names[i], O_RDONLY | O_NONBLOCK));
        if (e != EACCES && e != ENODEV && e != ENXIO) return 2 + i * 10;
    }
    return 0;
}

static char slave[64];

static int open_slave(int unused) { return ERR(open(slave, O_RDWR | O_NOCTTY)); }

static int slave_write_only(int unused) {
    char c;
    int f = open(slave, O_WRONLY | O_NOCTTY | O_NONBLOCK);
    if (f < 0) return 1;
    if (ERR(read(f, &c, 1)) != EBADF) return 2;
    if (ERR(open(slave, O_RDONLY | O_NOCTTY)) != EACCES) return 3;
    return 0;
}

static int slave_chmod(int unused) { return ERR(chmod(slave, 0666)) == EPERM && ERR(chown(slave, NOBODY, -1)) == EPERM ? 0 : 1; }

static int own_pty(int unused) {
    int m = -1, s = -1;
    char name[64];
    struct stat st;
    if (openpty(&m, &s, name, 0, 0) != 0) return 1;
    if (stat(name, &st) != 0 || st.st_uid != NOBODY) return 2;
    if (chmod(name, 0600) != 0 || fstat(s, &st) != 0 || (st.st_mode & 07777) != 0600) return 3;
    int f = open(name, O_RDWR | O_NOCTTY);
    return f < 0 ? 4 : 0;
}

/* A terminal's owner tries to aim its ^C at somebody else's process group. */
static int aim_signal(int victim) {
    int m = -1, s = -1;
    if (openpty(&m, &s, 0, 0, 0) != 0) return 1;
    if (ERR(ioctl(s, TIOCSPGRP, &victim)) != ENOTTY) return 2;
    if (setsid() < 0 || ioctl(s, TIOCSCTTY, 0) != 0) return 3;
    if (ERR(ioctl(s, TIOCSPGRP, &victim)) != EPERM) return 4;
    int none = 4000000;
    if (ERR(ioctl(s, TIOCSPGRP, &none)) != ESRCH) return 5;
    signal(SIGINT, SIG_IGN);
    if (write(m, "\3", 1) != 1) return 6;
    usleep(50000);
    return 0;
}

/* A process given another session's terminal tries to make it its own. */
static int steal(int fd) {
    if (ERR(ioctl(fd, TIOCSCTTY, 0)) != EPERM) return 1;       /* leads no session */
    if (setsid() < 0) return 2;
    if (ERR(ioctl(fd, TIOCSCTTY, 0)) != EPERM) return 3;       /* the terminal has one */
    if (ERR(ioctl(fd, TIOCSCTTY, 1)) != EPERM) return 4;       /* and only root may force it */
    return 0;
}

static int no_tty(int unused) {
    for (int i = 0; i < 3; i++) {
        close(i);
        open("/dev/null", O_RDWR);
    }
    if (setsid() < 0) return 1;
    return ERR(open("/dev/tty", O_RDWR)) == ENXIO ? 0 : 2;
}

/* What a container runtime does with /proc/sys and /sys/fs/cgroup: binds
 * them read-only, so that the container's root changes nothing of the host. */
static int read_only_proc(int unused) {
    char p[64];
    if (unshare(CLONE_NEWNS) != 0 || mount("none", "/", 0, MS_REC | MS_PRIVATE, 0) != 0) return 1;
    int before = open("/proc/sys/kernel/hostname", O_RDONLY);
    if (mount("/proc/sys", "/proc/sys", 0, MS_BIND | MS_REC, 0) != 0) return 2;
    if (mount(0, "/proc/sys", 0, MS_BIND | MS_REMOUNT | MS_RDONLY, 0) != 0) return 3;
    if (ERR(open("/proc/sys/kernel/hostname", O_WRONLY)) != EROFS) return 4;
    if (ERR(open("/proc/sys/kernel/core_pattern", O_RDWR)) != EROFS) return 5;
    int f = open("/proc/sys/kernel/hostname", O_RDONLY);
    if (f < 0 || before < 0) return 6;
    snprintf(p, sizeof p, "/proc/self/fd/%d", f);
    if (ERR(open(p, O_WRONLY)) != EROFS) return 7;
    if (chdir("/proc/sys/kernel") != 0 || ERR(open("hostname", O_WRONLY)) != EROFS) return 8;
    return 0;
}

static int read_only_cgroup(int unused) {
    if (access("/sys/fs/cgroup/cgroup.procs", F_OK) != 0) return 0;          /* no cgroup2 here */
    if (unshare(CLONE_NEWNS) != 0 || mount("none", "/", 0, MS_REC | MS_PRIVATE, 0) != 0) return 1;
    if (mount("/sys/fs/cgroup", "/sys/fs/cgroup", 0, MS_BIND, 0) != 0) return 2;
    if (mount(0, "/sys/fs/cgroup", 0, MS_BIND | MS_REMOUNT | MS_RDONLY, 0) != 0) return 3;
    if (ERR(mkdir("/sys/fs/cgroup/dp_x", 0755)) != EROFS) return 4;
    if (ERR(open("/sys/fs/cgroup/cgroup.procs", O_WRONLY)) != EROFS) return 5;
    return 0;
}

/* root that gave up every capability is root in name only. */
static int no_caps(int victim) {
    unsigned h[2] = {0x20080522, 0}, d[6] = {0};
    int f = open("/tmp/dp_c", O_CREAT | O_RDWR, 0644);
    if (f < 0 || syscall(SYS_capset, h, d) != 0) return 1;
    if (ERR(fchown(f, 5, 5)) != EPERM) return 2;
    if (ERR(mknod("/tmp/dp_n", S_IFCHR | 0666, 0x103)) != EPERM) return 3;
    if (ERR(kill(victim, 0)) != EPERM) return 4;
    if (ERR(setgroups(0, 0)) != EPERM) return 5;
    if (ERR(setgid(5)) != EPERM) return 6;
    if (ERR(setuid(5)) != EPERM) return 7;
    return 0;
}

static int xattrs(int unused) {
    char b[64];
    if (ERR(getxattr("/tmp/dp_x", "user.a", b, sizeof b)) != EACCES) return 1;
    if (ERR(getxattr("/tmp/dp_x", "trusted.a", b, sizeof b)) != ENODATA) return 2;
    int n = listxattr("/tmp/dp_x", b, sizeof b);
    if (n < 0 || memmem(b, n, "trusted.", 8)) return 3;
    return 0;
}

static int xattr_security(int unused) {
    int f = open("/tmp/dp_y", O_CREAT | O_RDWR, 0644);
    if (f < 0) return 1;
    int e = ERR(fsetxattr(f, "security.dp", "x", 1, 0));
    unlink("/tmp/dp_y");
    return e == EPERM ? 0 : 2;
}

int main(void) {
    setvbuf(stdout, 0, _IONBF, 0);
    EXPECT("a sysctl opened for reading takes no write from nobody", in_child(1, sysctl_write, 0) == 0);
    EXPECT("nor from root", in_child(0, sysctl_write, 0) == 0);
    EXPECT("nor does /proc/self/mem", in_child(0, mem_write, 0) == 0);
    EXPECT("a device gives the access its open asked for", in_child(1, one_way, 0) == 0);
    EXPECT("an O_PATH descriptor of a device cannot be read, written or set", in_child(1, path_only, 0) == 0);
    EXPECT("null, zero, full and random are everyone's", in_child(1, shared_devices, 0) == 0);
    EXPECT("the console, keyboard, screen, sound and clock are not", in_child(1, private_devices, 0) == 0);

    int m = -1, s = -1;
    if (openpty(&m, &s, slave, 0, 0) != 0) return 1;
    chmod(slave, 0620);
    struct stat st;
    EXPECT("a terminal belongs to whoever made it", stat(slave, &st) == 0 && st.st_uid == 0 && (st.st_mode & 0777) == 0620);
    EXPECT("others do not open it", in_child(1, open_slave, 0) == EACCES);
    EXPECT("nor change its mode or owner", in_child(1, slave_chmod, 0) == 0);
    EXPECT("a mode that lets others write does not let them read", chmod(slave, 0622) == 0 && in_child(1, slave_write_only, 0) == 0);
    EXPECT("root gives it to a user, as an SSH server does", chmod(slave, 0620) == 0 && chown(slave, NOBODY, -1) == 0
           && stat(slave, &st) == 0 && st.st_uid == NOBODY && in_child(1, open_slave, 0) == 0);
    EXPECT("a user's terminal is the user's", in_child(1, own_pty, 0) == 0);

    pid_t v = fork();
    if (v == 0) {
        setpgid(0, 0);
        for (;;) pause();
    }
    setpgid(v, v);
    int r = in_child(1, aim_signal, v), ws;
    EXPECT("a terminal's foreground group is one of its session's", r == 0);
    EXPECT("so its ^C kills nobody else's process", waitpid(v, &ws, WNOHANG) == 0);
    kill(v, SIGKILL);
    waitpid(v, &ws, 0);

    int up[2];
    if (pipe(up) != 0) return 1;
    pid_t h = fork();
    if (h == 0) {
        char ok = 'n';
        close(m);
        if (setsid() > 0 && ioctl(s, TIOCSCTTY, 0) == 0) ok = 'y';
        if (write(up[1], &ok, 1) != 1) _exit(1);
        for (;;) pause();
    }
    char ok = 0;
    if (read(up[0], &ok, 1) != 1) ok = 0;
    EXPECT("nobody takes a terminal from the session that has it", ok == 'y' && in_child(1, steal, s) == 0);
    kill(h, SIGKILL);
    waitpid(h, &ws, 0);
    pid_t g = -1;
    int lost = ERR(ioctl(m, TIOCGSID, &g));
    EXPECT("the terminal is free once its session's leader ended", lost == ENOTTY);
    EXPECT("a session without a terminal has no /dev/tty", in_child(1, no_tty, 0) == 0);

    EXPECT("a read-only /proc/sys is not written", in_child(0, read_only_proc, 0) == 0);
    EXPECT("nor a read-only /sys/fs/cgroup", in_child(0, read_only_cgroup, 0) == 0);
    pid_t o = fork();
    if (o == 0) {
        setuid(NOBODY);
        for (;;) pause();
    }
    usleep(20000);
    EXPECT("root without capabilities changes no owner, id or process", in_child(0, no_caps, o) == 0);
    kill(o, SIGKILL);
    waitpid(o, &ws, 0);
    unlink("/tmp/dp_c");

    int f = open("/tmp/dp_x", O_CREAT | O_RDWR, 0600);
    int set = f >= 0 && fsetxattr(f, "user.a", "1", 1, 0) == 0 && fsetxattr(f, "trusted.a", "2", 1, 0) == 0;
    EXPECT("attributes are as private as their file, trusted ones root's", set && in_child(1, xattrs, 0) == 0);
    EXPECT("and security ones are not for a file's owner to set", in_child(1, xattr_security, 0) == 0);
    unlink("/tmp/dp_x");
    return 0;
}
