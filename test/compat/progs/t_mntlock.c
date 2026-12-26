/* What the owner of a user namespace must not do with the mounts it got from
 * outside: unmount or loosen them, look behind them, send mounts back, or
 * have an overlay write where it may not itself. And what a mount forbids
 * holds for descriptors opened through it. */
#define _GNU_SOURCE
#include "compat.h"
#include <dirent.h>
#include <fcntl.h>
#include <sched.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/syscall.h>
#include <sys/wait.h>

#define NOBODY 65534
#define D "/tmp/mntlock"
#define IS(what, err) ((what) == -1 && errno == (err))

struct mattr { unsigned long long set, clr, prop, userns; };

static int put(const char *path, const char *s) {
    int f = open(path, O_WRONLY);
    if (f < 0) return 0;
    int r = write(f, s, strlen(s)) == (ssize_t)strlen(s);
    close(f);
    return r;
}

static int make(const char *path, mode_t mode, int id) {
    int f = open(path, O_CREAT | O_WRONLY, 0600);
    if (f < 0 || write(f, "x", 1) != 1) return 0;
    return fchown(f, id, id) == 0 && fchmod(f, mode) == 0 && close(f) == 0;
}

static int there(const char *path) { struct stat st; return lstat(path, &st) == 0; }

static int empty(const char *path) {
    DIR *d = opendir(path);
    int n = 0;
    if (!d) return 0;
    while (readdir(d)) n++;
    closedir(d);
    return n == 2;
}

/* f in a child: its exit code, or -1. */
static int code_of(void (*f)(void)) {
    pid_t c = fork();
    if (c == 0) { f(); _exit(97); }
    int st;
    if (waitpid(c, &st, 0) != c || !WIFEXITED(st)) return -1;
    return WEXITSTATUS(st);
}

/* A mount namespace of root's, whose mounts do not reach the first one:
 * D/box/sec is hidden by a tmpfs, and D/ro is D/box, read-only and nosuid. */
static int outside(void) {
    return unshare(CLONE_NEWNS) == 0 && mount(0, "/", 0, MS_REC | MS_PRIVATE, 0) == 0
        && mount("t", D "/box/sec", "tmpfs", 0, 0) == 0 && mount(D "/box", D "/ro", 0, MS_BIND | MS_REC, 0) == 0
        && mount(0, D "/ro", 0, MS_REMOUNT | MS_BIND | MS_RDONLY | MS_NOSUID, 0) == 0;
}

/* nobody, mapped to root in namespaces of its own. */
static int inside(int more) {
    if (setgroups(0, 0) || setresgid(NOBODY, NOBODY, NOBODY) || setresuid(NOBODY, NOBODY, NOBODY)
        || prctl(PR_SET_DUMPABLE, 1) || unshare(CLONE_NEWUSER | CLONE_NEWNS | more)) return 0;
    return put("/proc/self/setgroups", "deny") && put("/proc/self/uid_map", "0 65534 1") && put("/proc/self/gid_map", "0 65534 1");
}

static void need(int ok, int code) { if (!ok) _exit(code); }

static void umount_locked(void) {
    need(outside() && inside(0), 90);
    need(IS(umount2(D "/box/sec", MNT_DETACH), EINVAL), 1);
    need(IS(umount2(D "/ro", MNT_DETACH), EINVAL), 2);
    _exit(there(D "/box/sec/file") ? 3 : 0);
}
static void umount_own(void) {
    need(outside() && inside(0), 90);
    need(mount("t", D "/mnt", "tmpfs", 0, 0) == 0 && make(D "/mnt/a", 0600, 0), 1);
    need(umount(D "/mnt") == 0, 2);
    need(mount(D "/box", D "/mnt", 0, MS_BIND | MS_REC, 0) == 0 && !there(D "/mnt/sec/file"), 3);
    need(IS(umount2(D "/mnt/sec", MNT_DETACH), EINVAL), 4);
    _exit(umount2(D "/mnt", MNT_DETACH) == 0 && !there(D "/mnt/sec") ? 0 : 5);
}
static void remount_locked(void) {
    need(outside() && inside(0), 90);
    need(IS(mount(0, D "/ro", 0, MS_REMOUNT | MS_BIND | MS_NOSUID, 0), EPERM), 1);
    need(IS(mount(0, D "/ro", 0, MS_REMOUNT | MS_BIND | MS_RDONLY, 0), EPERM), 2);
    struct mattr a = { 0, 1, 0, 0 };
    need(IS(syscall(442, AT_FDCWD, D "/ro", 0, &a, sizeof a), EPERM), 3);
    need(mount(0, D "/ro", 0, MS_REMOUNT | MS_BIND | MS_RDONLY | MS_NOSUID | MS_NOEXEC, 0) == 0, 4);
    _exit(mount(0, D "/ro", 0, MS_REMOUNT | MS_BIND | MS_RDONLY | MS_NOSUID, 0) == 0 ? 0 : 5);
}
static void bind_of_ro(void) {
    need(outside() && inside(0), 90);
    need(mount(D "/ro", D "/mnt", 0, MS_BIND | MS_REC, 0) == 0, 1);
    need(IS(open(D "/mnt/pub/new", O_CREAT | O_WRONLY, 0600), EROFS), 2);
    _exit(IS(mount(0, D "/mnt", 0, MS_REMOUNT | MS_BIND | MS_NOSUID, 0), EPERM) ? 0 : 3);
}
static void bind_reveals(void) {
    need(outside() && inside(0), 90);
    need(IS(mount(D "/box", D "/mnt", 0, MS_BIND, 0), EINVAL), 1);
    need(IS(mount(D, D "/mnt", 0, MS_BIND, 0), EINVAL), 2);
    _exit(mount(D "/box/pub", D "/mnt", 0, MS_BIND, 0) == 0 ? 0 : 3);
}
static void clone_reveals(void) {
    need(outside() && inside(0), 90);
    int f = syscall(428, AT_FDCWD, D "/box", 1);
    if (f >= 0 && syscall(429, f, "", AT_FDCWD, D "/mnt", 4) == 0) _exit(1);
    _exit(there(D "/mnt/sec/file") ? 2 : 0);
}
static void clone_rec(void) {
    need(outside() && inside(0), 90);
    struct { unsigned long set, clr, prop, ns; } a = { 1 };              /* MOUNT_ATTR_RDONLY */
    int f = syscall(428, AT_FDCWD, D "/box", 1 | 0x8000);                /* CLONE, AT_RECURSIVE */
    need(f >= 0 && syscall(429, f, "", AT_FDCWD, D "/mnt", 4) == 0, 1);
    need(there(D "/mnt/pub") && there(D "/mnt/sec") && !there(D "/mnt/sec/file"), 2);
    need(umount2(D "/mnt/sec", 0) == -1, 3);
    need(umount2(D "/mnt", MNT_DETACH) == 0, 4);
    f = syscall(428, AT_FDCWD, D "/box", 1 | 0x8000);
    need(syscall(442, f, "", 0x1000 | 0x8000, &a, sizeof a) == 0, 5);     /* AT_EMPTY_PATH, AT_RECURSIVE */
    need(syscall(429, f, "", AT_FDCWD, D "/mnt", 4) == 0, 6);
    _exit(IS(open(D "/mnt/sec/new", O_CREAT | O_WRONLY, 0600), EROFS) ? 0 : 7);
}
static void layer_reveals(void) {
    need(outside() && inside(0), 90);
    if (mount("o", D "/mnt", "overlay", 0, "lowerdir=" D "/box:" D "/low") == 0 && there(D "/mnt/sec/file")) _exit(1);
    _exit(0);
}
static void pivot_reveals(void) {
    need(outside() && inside(0), 90);
    need(mount("t", D "/mnt", "tmpfs", 0, 0) == 0 && mkdir(D "/mnt/old", 0700) == 0, 1);
    need(syscall(SYS_pivot_root, D "/mnt", D "/mnt/old") == 0 && chdir("/") == 0, 2);
    need(there("/old" D "/box/pub") && !there("/old" D "/box/sec/file"), 3);
    need(IS(umount2("/old" D "/box/sec", MNT_DETACH), EINVAL), 4);
    need(IS(open("/old" D "/ro/pub/new", O_CREAT | O_WRONLY, 0600), EROFS), 5);
    need(umount2("/old", MNT_DETACH) == 0 && !there("/old" D), 6);
    _exit(empty("/old") ? 0 : 7);
}
static void proc_reveals(void) {
    need(outside() && mount("t", "/proc/sys", "tmpfs", 0, 0) == 0 && inside(CLONE_NEWPID), 90);
    pid_t c = fork();
    if (c == 0) _exit(IS(mount("p", D "/mnt", "proc", 0, 0), EPERM) ? 0 : 1);
    int st;
    _exit(waitpid(c, &st, 0) == c && WIFEXITED(st) ? WEXITSTATUS(st) : 96);
}
static void proc_whole(void) {
    need(outside() && inside(CLONE_NEWPID), 90);
    pid_t c = fork();
    if (c == 0) _exit(mount("p", D "/mnt", "proc", 0, 0) == 0 && there(D "/mnt/self") ? 0 : 1);
    int st;
    _exit(waitpid(c, &st, 0) == c && WIFEXITED(st) ? WEXITSTATUS(st) : 96);
}

static void propagates(void) {
    int up[2], down[2];
    char b;
    need(outside() && mount("t", D "/mnt", "tmpfs", 0, "mode=777") == 0 && mount(0, D "/mnt", 0, MS_SHARED, 0) == 0
         && mkdir(D "/mnt/a", 0777) == 0 && chmod(D "/mnt/a", 0777) == 0 && mkdir(D "/mnt/b", 0777) == 0
         && pipe(up) == 0 && pipe(down) == 0, 90);
    pid_t c = fork();
    if (c == 0) {
        need(inside(0) && mount("t", D "/mnt/a", "tmpfs", 0, 0) == 0 && make(D "/mnt/a/f", 0600, 0), 1);
        need(write(up[1], "x", 1) == 1 && read(down[0], &b, 1) == 1, 2);
        need(there(D "/mnt/b/g"), 3);                   /* the other way it does */
        need(IS(mount(0, D "/mnt/b", 0, MS_REMOUNT | MS_BIND, 0), EPERM), 4);
        _exit(0);
    }
    close(up[1]);
    need(read(up[0], &b, 1) == 1, 5);
    int seen = there(D "/mnt/a/f");
    need(mount("t", D "/mnt/b", "tmpfs", MS_NOSUID, 0) == 0 && make(D "/mnt/b/g", 0644, 0), 6);
    need(write(down[1], "x", 1) == 1, 7);
    int st;
    need(waitpid(c, &st, 0) == c && WIFEXITED(st), 8);
    _exit(WEXITSTATUS(st) ? WEXITSTATUS(st) : seen ? 9 : 0);
}

static void tmpfs_flags(void) {
    struct statvfs s;
    need(outside() && inside(0) && mount("t", D "/mnt", "tmpfs", MS_NOSUID | MS_NODEV | MS_NOEXEC, 0) == 0, 90);
    _exit(statvfs(D "/mnt", &s) == 0 && (s.f_flag & (ST_NOSUID | ST_NODEV | ST_NOEXEC)) == (ST_NOSUID | ST_NODEV | ST_NOEXEC) ? 0 : 1);
}

/* ---- overlay mounts by the owner of a user namespace */

static int overlay(const char *lower, const char *upper) {
    char o[256];
    snprintf(o, sizeof o, "lowerdir=%s,upperdir=%s,workdir=" D "/work", lower, upper);
    return mount("o", D "/mnt", "overlay", 0, o) == 0;
}

static void ovl_upper_root(void) {              /* the upper layer is a directory of root's */
    need(outside() && inside(0), 90);
    if (!overlay(D "/low", D "/rootdir")) _exit(0);
    int f = open(D "/mnt/mine", O_RDWR);
    if (f >= 0) close(f);
    chmod(D "/mnt/mine", 0777);
    unlink(D "/mnt/mine");
    rename(D "/mnt/mine", D "/mnt/other");
    mkdir(D "/mnt/sub/new", 0755);
    rmdir(D "/mnt/sub");
    _exit(0);
}
static void ovl_upper_own(void) {
    need(outside() && inside(0), 90);
    need(overlay(D "/low", D "/up"), 1);
    int f = open(D "/mnt/mine", O_RDWR);
    need(f >= 0 && write(f, "y", 1) == 1, 2);
    need(there(D "/up/mine") && mkdir(D "/mnt/sub/new", 0755) == 0 && there(D "/up/sub/new"), 3);
    need(unlink(D "/mnt/mine") == 0 && !there(D "/mnt/mine") && there(D "/low/mine"), 4);
    _exit(0);
}
static void ovl_suid(void) {                    /* a set-user-ID file of root's is not copied up */
    need(outside() && inside(0), 90);
    if (!overlay(D "/rootdir2", D "/up")) _exit(0);
    int f = open(D "/mnt/suid", O_RDWR);
    if (f >= 0) _exit(1);
    chmod(D "/mnt/suid", 0777);
    _exit(there(D "/up/suid") ? 2 : 0);
}
static void ovl_upper_ro(void) {
    need(outside() && inside(0), 90);
    _exit(overlay(D "/low", D "/ro/pub") ? 1 : 0);
}
static void ovl_colon(void) {                   /* one layer, not two */
    need(outside() && inside(0), 90);
    if (mount("o", D "/mnt", "overlay", 0, "lowerdir=" D "/link:" D "/low") != 0) _exit(0);
    _exit(there(D "/mnt/mntlock") ? 1 : 0);
}

/* ---- descriptors and names */

static void fd_ro(void) {
    char p[32];
    need(outside(), 90);
    int f = open(D "/ro/pub/file", O_RDONLY), d = open(D "/ro/pub", O_RDONLY | O_DIRECTORY);
    snprintf(p, sizeof p, "/proc/self/fd/%d", f);
    need(f >= 0 && d >= 0 && IS(open(p, O_RDWR), EROFS), 1);
    need(IS(fchmod(f, 0777), EROFS) && IS(fchown(f, 1, 1), EROFS) && IS(fchmod(d, 0777), EROFS), 2);
    need(IS(futimens(f, 0), EROFS) && IS(fchownat(f, "", 1, 1, AT_EMPTY_PATH), EROFS), 3);
    int g = open(p, O_RDONLY);
    need(g >= 0 && IS(fchmod(g, 0777), EROFS), 4);
    int h = open(D "/ro/pub/file", O_PATH);
    snprintf(p, sizeof p, "/proc/self/fd/%d", h);
    _exit(IS(open(p, O_WRONLY), EROFS) ? 0 : 5);
}
static void fd_unlinked(void) {
    char p[32], b;
    int up[2];
    need(make(D "/gone", 0644, 0) && pipe(up) == 0, 90);
    pid_t c = fork();
    if (c == 0) {
        need(setresgid(NOBODY, NOBODY, NOBODY) == 0 && setresuid(NOBODY, NOBODY, NOBODY) == 0 && prctl(PR_SET_DUMPABLE, 1) == 0, 91);
        int f = open(D "/gone", O_RDONLY);
        need(f >= 0 && write(up[1], "x", 1) == 1, 1);
        for (int i = 0; i < 500 && there(D "/gone"); i++) usleep(10000);
        snprintf(p, sizeof p, "/proc/self/fd/%d", f);
        need(!there(D "/gone"), 2);
        need(IS(open(p, O_RDWR), EACCES) && IS(open(p, O_RDONLY | O_TRUNC), EACCES), 3);
        _exit(open(p, O_RDONLY) >= 0 ? 0 : 4);
    }
    int st;
    need(read(up[0], &b, 1) == 1 && unlink(D "/gone") == 0, 5);
    _exit(waitpid(c, &st, 0) == c && WIFEXITED(st) ? WEXITSTATUS(st) : 6);
}

static void noexec(void) {
    need(outside() && mount(0, D "/ro", 0, MS_REMOUNT | MS_BIND | MS_NOEXEC, 0) == 0, 90);
    int f = open(D "/ro/pub/file", O_RDONLY);
    need(f >= 0 && mmap(0, 1, PROT_READ | PROT_EXEC, MAP_PRIVATE, f, 0) == MAP_FAILED && errno == EPERM, 1);
    need(mmap(0, 1, PROT_READ, MAP_PRIVATE, f, 0) != MAP_FAILED, 2);
    char *av[] = { "x", 0 };
    _exit(IS(syscall(SYS_execveat, f, "", av, av + 1, AT_EMPTY_PATH), EACCES) ? 0 : 3);
}
static void busy(void) {
    need(outside() && mount(D "/box/pub/file", D "/low/mine", 0, MS_BIND, 0) == 0, 90);
    need(IS(rmdir(D "/ro"), EBUSY) && IS(rename(D "/ro", D "/ro2"), EBUSY), 1);
    need(IS(unlink(D "/low/mine"), EBUSY) && IS(rename(D "/low/mine", D "/low/x"), EBUSY), 2);
    need(IS(rename(D "/low/other", D "/low/mine"), EBUSY), 3);
    _exit(there(D "/box/pub/file") ? 0 : 4);
}

static int landlock(unsigned long long handled) {
    if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0) return 0;
    int rs = syscall(444, &handled, sizeof handled, 0);
    return rs >= 0 && syscall(446, rs, 0) == 0;
}
static void ll_mount(void) {
    need(outside() && landlock(4), 90);
    need(IS(mount("t", D "/mnt", "tmpfs", 0, 0), EPERM), 1);
    need(IS(mount(D "/box", D "/mnt", 0, MS_BIND | MS_REC, 0), EPERM), 2);
    _exit(IS(umount2(D "/box/sec", MNT_DETACH), EPERM) ? 0 : 3);
}
static void ll_exchange(void) {                 /* making and removing files */
    need(landlock(0x100 | 0x20), 90);
    errno = 0;
    need(syscall(316, AT_FDCWD, D "/low/mine", AT_FDCWD, D "/low/other", 2) == -1 && (errno == EACCES || errno == EXDEV), 1);
    _exit(0);
}

int main(void) {
    setup();
    umask(0);
    const char *dirs[] = { D, D "/box", D "/box/sec", D "/box/pub", D "/ro", D "/mnt", D "/low", D "/low/sub", D "/up", D "/work",
        D "/rootdir", D "/rootdir2", D "/d:tmp" };
    for (unsigned i = 0; i < sizeof dirs / sizeof *dirs; i++) mkdir(dirs[i], 0755);
    chown(D "/box/pub", NOBODY, NOBODY);
    chown(D "/low", NOBODY, NOBODY);
    chown(D "/low/sub", NOBODY, NOBODY);
    chown(D "/up", NOBODY, NOBODY);
    chown(D "/work", NOBODY, NOBODY);
    symlink(D "/d:tmp", D "/link");
    if (!make(D "/box/sec/file", 0644, 0) || !make(D "/box/pub/file", 0755, NOBODY) || !make(D "/low/mine", 0644, NOBODY)
        || !make(D "/low/other", 0644, NOBODY) || !make(D "/rootdir2/suid", 04755, 0)) return 1;

#define CODE(name, f) do { \
    if (begin(name)) { \
        int r_ = code_of(f); \
        if (r_ == 0) pass(); else fail("step %d", r_); \
    } \
} while (0)
    CODE("a mount from outside is not unmounted in a user namespace", umount_locked);
    CODE("a mount of its own is, with what came along on it", umount_own);
    CODE("a read-only or nosuid mount from outside stays so", remount_locked);
    CODE("a bind of a read-only mount is read-only", bind_of_ro);
    CODE("a bind does not show what a mount from outside hides", bind_reveals);
    CODE("nor does a clone of the directory", clone_reveals);
    CODE("a recursive clone brings the mounts along, still locked", clone_rec);
    CODE("nor a layer of an overlay", layer_reveals);
    CODE("nor the old root after pivot_root", pivot_reveals);
    CODE("a masked /proc is not mounted again whole", proc_reveals);
    CODE("one that is not masked is mounted", proc_whole);
    CODE("mounts in a user namespace do not reach the shared mount outside", propagates);
    CODE("a tmpfs keeps nosuid, nodev and noexec", tmpfs_flags);
    if (begin("an overlay does not write into an upper layer of root's")) {
        int r = code_of(ovl_upper_root);
        if (r) fail("step %d", r); else if (!empty(D "/rootdir")) fail("something is there"); else pass();
    }
    CODE("an overlay does not copy up a file of root's", ovl_suid);
    CODE("an upper layer cannot be in a read-only mount", ovl_upper_ro);
    CODE("a ':' behind a link does not split a layer", ovl_colon);
    CODE("an overlay writes into an upper layer of its mounter's", ovl_upper_own);
    CODE("a descriptor from a read-only mount changes nothing", fd_ro);
    CODE("an unlinked file is opened again only as its mode allows", fd_unlinked);
    CODE("a file on a noexec mount is not mapped to run, nor run by descriptor", noexec);
    CODE("a mount point is not removed or renamed", busy);
    CODE("a process under Landlock does not change mounts", ll_mount);
    CODE("nor exchange files it may not remove", ll_exchange);
    return done();
}
