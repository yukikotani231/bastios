/* Overlay mounts in overlayfs's on-disk format, which is what container
 * engines rely on: whiteouts are character devices 0:0, opaque directories
 * carry an attribute, both are honoured in layers made by hand and made by
 * the mount in its upper layer; and mounts of many layers. */
#include "compat.h"
#include <dirent.h>
#include <fcntl.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/wait.h>
#include <sys/xattr.h>

#define D "/tmp/ovl/"
#define LONG "a-directory-name-as-long-as-the-ones-that-container-engines-give-to-their-layers"

static int put(const char *path, const char *text) {
    int f = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (f < 0) return -1;
    int ok = write(f, text, strlen(text)) == (ssize_t)strlen(text);
    return close(f) == 0 && ok ? 0 : -1;
}

/* The file's text is exactly this. */
static int has(const char *path, const char *text) {
    char b[256];
    int f = open(path, O_RDONLY);
    if (f < 0) return 0;
    ssize_t n = read(f, b, sizeof b);
    close(f);
    return n == (ssize_t)strlen(text) && memcmp(b, text, n) == 0;
}

static int gone(const char *path) {
    struct stat st;
    return lstat(path, &st) == -1 && errno == ENOENT;
}

static int whiteout(const char *path) {
    struct stat st;
    return lstat(path, &st) == 0 && S_ISCHR(st.st_mode) && st.st_rdev == makedev(0, 0);
}

static int opaque(const char *path, const char *attr) {
    char v[8];
    return lgetxattr(path, attr, v, sizeof v) == 1 && v[0] == 'y';
}

static int cmp(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }

/* The names in a directory, sorted, are exactly these (a space after each). */
static int lists(const char *path, const char *want) {
    char *v[64], out[1024] = "";
    int n = 0;
    DIR *d = opendir(path);
    if (!d) return 0;
    struct dirent *e;
    while ((e = readdir(d)) && n < 64)
        if (strcmp(e->d_name, ".") && strcmp(e->d_name, "..")) v[n++] = strdup(e->d_name);
    closedir(d);
    qsort(v, n, sizeof *v, cmp);
    for (int i = 0; i < n; i++) {
        strcat(out, v[i]);
        strcat(out, " ");
    }
    if (strcmp(out, want)) printf("%s lists: %s\n", path, out);
    return strcmp(out, want) == 0;
}

static int ovl(const char *opts) { return mount("overlay", D "m", "overlay", 0, opts); }

/* The path /proc says descriptor fd was opened by. */
static int fd_is(int fd, const char *want) {
    char link[64], got[512];
    snprintf(link, sizeof link, "/proc/self/fd/%d", fd);
    ssize_t n = readlink(link, got, sizeof got - 1);
    if (n < 0) return 0;
    got[n] = 0;
    if (strcmp(got, want)) printf("%s: %s, not %s\n", link, got, want);
    return strcmp(got, want) == 0;
}

/* Is the file made or opened at `path` with `flags` known by that name? */
static int named(const char *path, int flags, const char *want) {
    int fd = open(path, flags, 0644);
    int ok = fd >= 0 && fd_is(fd, want);
    close(fd);
    return ok;
}

/* Does a handle on the /proc link of a file opened at `path` read as it too? */
static int link_named(const char *path) {
    char num[16], got[4096];
    int fd = open(path, O_RDONLY), dir = open("/proc/self/fd", O_RDONLY | O_DIRECTORY);
    snprintf(num, sizeof num, "%d", fd);
    int link = openat(dir, num, O_PATH | O_NOFOLLOW);
    ssize_t n = readlinkat(link, "", got, sizeof got - 1);
    got[n < 0 ? 0 : n] = 0;
    close(fd);
    close(dir);
    close(link);
    return strcmp(got, path) == 0;
}

/* Copies this program to `to`. */
static int copy_self(const char *to) {
    char buf[4096];
    int in = open("/proc/self/exe", O_RDONLY), out = open(to, O_WRONLY | O_CREAT | O_TRUNC, 0755);
    ssize_t n = -1;
    while (in >= 0 && out >= 0 && (n = read(in, buf, sizeof buf)) > 0) {
        if (write(out, buf, n) != n) return 0;
    }
    close(in);
    close(out);
    return n == 0;
}

/* Runs the program at `prog` with `root` as its root directory; it finds
 * /proc through an open descriptor and exits with 0 if its /proc/self/exe
 * is `prog`. */
static int exe_in_root(const char *root, const char *prog) {
    pid_t p = fork();
    if (p == 0) {
        char num[16];
        snprintf(num, sizeof num, "%d", open("/proc", O_RDONLY | O_DIRECTORY));
        if (chroot(root) != 0 || chdir("/") != 0) _exit(2);
        execl(prog, "t_ovl", "exe", num, prog, (char *)NULL);
        _exit(3);
    }
    int st = -1;
    return p > 0 && waitpid(p, &st, 0) == p && st == 0;
}

int main(int argc, char **argv) {
    if (argc == 4 && !strcmp(argv[1], "exe")) {
        char got[256];
        ssize_t n = readlinkat(atoi(argv[2]), "self/exe", got, sizeof got - 1);
        return n != (ssize_t)strlen(argv[3]) || memcmp(got, argv[3], n);
    }
    setup();
    umask(022);
    mkdir("/tmp/ovl", 0755);
    /* On a Linux host /tmp may itself be an overlay, which cannot hold an upper layer. */
    if (mount("tmpfs", "/tmp/ovl", "tmpfs", 0, NULL) != 0) printf("no tmpfs: %d\n", errno);
    static const char *dirs[] = { "a", "b", "u", "w", "m", "a/op", "b/op", "b/dir", "b/dir/sub", "b/old", "b/keep", "b/file2dir", "op2", "b/at", "m2", "u3", "w3" };
    for (unsigned i = 0; i < sizeof dirs / sizeof *dirs; i++) {
        char p[64];
        snprintf(p, sizeof p, D "%s", dirs[i]);
        mkdir(p, 0755);
    }
    put(D "b/one", "one\n");
    put(D "b/two", "two\n");
    put(D "b/three", "three\n");
    put(D "b/dir/x", "x\n");
    put(D "b/dir/sub/y", "y\n");
    put(D "b/op/below", "below\n");
    put(D "a/op/above", "above\n");
    put(D "b/old/z", "z\n");
    put(D "b/.wh.name", "plain\n");
    put(D "b/file2dir/in", "in\n");
    put(D "a/file2dir", "a file\n");
    mkfifo(D "b/fifo", 0644);
    put(D "b/at/f", "f\n");
    char buf[16];
    if (setxattr(D "b/at/f", "trusted.color", "blue", 4, 0) != 0) printf("setxattr: %d\n", errno);

    EXPECT("a whiteout is made with mknod", mknod(D "a/one", S_IFCHR, makedev(0, 0)) == 0 && whiteout(D "a/one"));
    EXPECT("a directory is marked opaque", setxattr(D "a/op", "trusted.overlay.opaque", "y", 1, 0) == 0 && opaque(D "a/op", "trusted.overlay.opaque"));
    EXPECT("mount", ovl("lowerdir=" D "a:" D "b,upperdir=" D "u,workdir=" D "w") == 0);
    EXPECT("the workdir gets its work directory", access(D "w/work", F_OK) == 0);
    EXPECT("an upperdir without a workdir is EINVAL", mount("overlay", D "op2", "overlay", 0, "lowerdir=" D "a,upperdir=" D "u") == -1 && errno == EINVAL);
    EXPECT("a whiteout in a lower layer hides the name", gone(D "m/one") && has(D "m/two", "two\n"));
    EXPECT("an opaque directory in a lower layer hides what is below", lists(D "m/op", "above ") && gone(D "m/op/below"));
    EXPECT("a file in place of a directory hides the directory", has(D "m/file2dir", "a file\n") && access(D "m/file2dir/in", F_OK) == -1);
    EXPECT("the merge lists neither whiteouts nor hidden names", lists(D "m", ".wh.name at dir fifo file2dir keep old op three two "));
    EXPECT("a name that starts with .wh. is a name", has(D "m/.wh.name", "plain\n"));
    EXPECT("reading an attribute copies nothing up", getxattr(D "m/two", "user.none", NULL, 0) == -1 && errno == ENODATA && gone(D "u/two"));
    EXPECT("a file copied up keeps its attributes", chmod(D "m/at/f", 0600) == 0 && has(D "u/at/f", "f\n") && getxattr(D "u/at/f", "trusted.color", buf, sizeof buf) == 4 && !memcmp(buf, "blue", 4));
    EXPECT("unlink leaves a whiteout", unlink(D "m/two") == 0 && gone(D "m/two") && whiteout(D "u/two"));
    EXPECT("a call that fails on the name keeps it hidden", chmod(D "m/two", 0600) == -1 && errno == ENOENT && open(D "m/two", O_RDWR) == -1 && errno == ENOENT && whiteout(D "u/two") && gone(D "m/two"));
    EXPECT("a file made over a whiteout", put(D "m/two", "new\n") == 0 && has(D "m/two", "new\n") && has(D "u/two", "new\n"));
    EXPECT("unlinking it again hides the lower one again", unlink(D "m/two") == 0 && gone(D "m/two") && whiteout(D "u/two"));
    EXPECT("rmdir of a merged directory", unlink(D "m/dir/sub/y") == 0 && rmdir(D "m/dir/sub") == 0 && unlink(D "m/dir/x") == 0 && lists(D "m/dir", "") && rmdir(D "m/dir") == 0 && whiteout(D "u/dir") && gone(D "m/dir"));
    EXPECT("a directory made over a whiteout is opaque", mkdir(D "m/dir", 0755) == 0 && lists(D "m/dir", "") && opaque(D "u/dir", "trusted.overlay.opaque") && gone(D "m/dir/sub"));
    EXPECT("and stays opaque after chmod", chmod(D "m/dir", 0700) == 0 && opaque(D "u/dir", "trusted.overlay.opaque") && lists(D "m/dir", ""));
    EXPECT("a new name in it leaves no whiteout when it goes", put(D "m/dir/x", "1") == 0 && unlink(D "m/dir/x") == 0 && gone(D "u/dir/x"));
    EXPECT("rename leaves a whiteout", rename(D "m/three", D "m/four") == 0 && gone(D "m/three") && whiteout(D "u/three") && has(D "m/four", "three\n"));
    EXPECT("rename onto a hidden name", rename(D "m/four", D "m/three") == 0 && has(D "m/three", "three\n") && gone(D "m/four") && gone(D "u/four"));
    EXPECT("a directory renamed onto a hidden name shows only its own", mkdir(D "m/nd", 0755) == 0 && put(D "m/nd/n", "n") == 0 && unlink(D "m/old/z") == 0 && rmdir(D "m/old") == 0 && rename(D "m/nd", D "m/old") == 0 && lists(D "m/old", "n "));
    EXPECT("a symbolic link over a whiteout", unlink(D "m/three") == 0 && symlink("dir", D "m/three") == 0 && lists(D "m/three", ""));
    struct stat st;
    EXPECT("a FIFO of a lower layer is copied up", chmod(D "m/fifo", 0600) == 0 && lstat(D "u/fifo", &st) == 0 && S_ISFIFO(st.st_mode) && (st.st_mode & 0777) == 0600);
    EXPECT("a whiteout cannot be made inside the mount", mknod(D "m/wh", S_IFCHR, makedev(0, 0)) == -1 && errno == EPERM);
    EXPECT("unmount and mount again: the same", umount(D "m") == 0 && ovl("lowerdir=" D "a:" D "b,upperdir=" D "u,workdir=" D "w") == 0 && gone(D "m/one") && gone(D "m/two") && lists(D "m/dir", "") && lists(D "m/old", "n "));
    EXPECT("unmount", umount(D "m") == 0);

    EXPECT("an attribute with another value is no mark", mkdir(D "b/op2", 0755) == 0 && mkdir(D "a/op2", 0755) == 0 && put(D "b/op2/q", "q") == 0 && setxattr(D "a/op2", "trusted.overlay.opaque", "n", 1, 0) == 0 && ovl("lowerdir=" D "a:" D "b") == 0 && lists(D "m/op2", "q ") && umount(D "m") == 0);
    EXPECT("removing the mark shows the lower names", removexattr(D "a/op", "trusted.overlay.opaque") == 0 && ovl("lowerdir=" D "a:" D "b") == 0 && lists(D "m/op", "above below ") && umount(D "m") == 0);

    /* Forty layers, their paths some 4 KB long together: named from the
     * directory they are in, as container engines do. */
    static char opts[8192] = "lowerdir=";
    mkdir(D LONG, 0755);
    int ok = 1;
    for (int i = 0; i < 40; i++) {
        char p[256], t[32];
        snprintf(p, sizeof p, D LONG "/%d", i);
        ok &= mkdir(p, 0755) == 0;
        snprintf(p, sizeof p, D LONG "/%d/common", i);
        snprintf(t, sizeof t, "layer %d\n", i);
        ok &= put(p, t) == 0;
        snprintf(p, sizeof p, D LONG "/%d/f%02d", i, i);
        ok &= put(p, t) == 0;
        snprintf(opts + strlen(opts), 16, "%s%d", i ? ":" : "", i);
    }
    strcat(opts, ",upperdir=" D "u2,workdir=" D "w2");
    mkdir(D "u2", 0755);
    mkdir(D "w2", 0755);
    EXPECT("forty layers with long names", ok && chdir(D LONG) == 0 && ovl(opts) == 0 && chdir("/") == 0);
    EXPECT("the first and the last of them are there", has(D "m/common", "layer 0\n") && has(D "m/f00", "layer 0\n") && has(D "m/f39", "layer 39\n"));
    EXPECT("a file of the last is copied up", put(D "m/f39", "changed\n") == 0 && has(D "u2/f39", "changed\n") && has(D LONG "/39/f39", "layer 39\n"));
    EXPECT("a bind of the mount has them all", mount(D "m", D "m", NULL, MS_BIND, NULL) == 0 && has(D "m/f38", "layer 38\n") && umount(D "m") == 0 && has(D "m/f38", "layer 38\n") && umount(D "m") == 0);
    ok = 1;
    if (begin("three hundred mounts, one after another")) {
        for (int i = 0; i < 300 && ok; i++) {
            ok = chdir(D LONG) == 0 && ovl(opts) == 0 && chdir("/") == 0 && has(D "m/f39", "changed\n") && umount(D "m") == 0;
        }
        if (ok) pass(); else fail("errno %d", errno);
    }
    EXPECT("userxattr: user.overlay.opaque counts, trusted. does not", mkdir(D "c", 0755) == 0 && mkdir(D "c/op", 0755) == 0 && mkdir(D "c/keep", 0755) == 0 && put(D "b/keep/k", "k") == 0 && setxattr(D "c/op", "user.overlay.opaque", "y", 1, 0) == 0 && setxattr(D "c/keep", "trusted.overlay.opaque", "y", 1, 0) == 0 && ovl("userxattr,lowerdir=" D "c:" D "b") == 0 && lists(D "m/op", "") && lists(D "m/keep", "k ") && umount(D "m") == 0);
    /* Two mounts that share a lower layer, as two containers of one image do. */
    EXPECT("two mounts over one layer", copy_self(D "b/at/prog") && ovl("lowerdir=" D "b,upperdir=" D "u3,workdir=" D "w3") == 0 && mount("overlay", D "m2", "overlay", 0, "lowerdir=" D "b:" D "c") == 0);
    EXPECT("an open file is known by its name in the merge", named(D "m/at/f", O_RDONLY, D "m/at/f") && named(D "m2/at/f", O_RDONLY, D "m2/at/f") && named(D "b/at/f", O_RDONLY, D "b/at/f"));
    EXPECT("a handle on its /proc link reads as that name", link_named(D "m/at/f"));
    EXPECT("and so is one just made, and one copied up", named(D "m/at/new", O_WRONLY | O_CREAT, D "m/at/new") && named(D "m/at/f", O_WRONLY, D "m/at/f"));
    EXPECT("a program run in the merge as its root finds itself", exe_in_root(D "m", "/at/prog") && exe_in_root(D "m2", "/at/prog"));
    EXPECT("unmount both", umount(D "m") == 0 && umount(D "m2") == 0);

    if (begin("five hundred mounts at a time")) {
        char p[64];
        int n = 0;
        ok = mkdir(D "n", 0755) == 0;
        for (; n < 500 && ok; n++) {
            snprintf(p, sizeof p, D "n/%d", n);
            ok = mkdir(p, 0755) == 0 && mount(D "a", p, NULL, MS_BIND, NULL) == 0;
        }
        int e = errno;
        ok = ok && has(D "n/0/file2dir", "a file\n") && has(D "n/499/file2dir", "a file\n");
        while (n-- > 0) {
            snprintf(p, sizeof p, D "n/%d", n);
            umount(p);
        }
        if (ok) pass(); else fail("errno %d", e);
    }
    umount("/tmp/ovl");
    return done();
}
