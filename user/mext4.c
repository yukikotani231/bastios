/* Checks a mounted ext4 image (test/ext4img.py makes the images).
 *
 *   mext4 tree IMG DIR      mount IMG (type TYPE, default ext4) on DIR, check the tree
 *                           test/ext4img.py put in it, then unmount
 *   mext4 refuse IMG DIR    the mount must fail with EINVAL
 *   mext4 write IMG DIR     mount IMG read-write (type TYPE), make, change and remove
 *                           files of every kind, and find them after a new mount too
 *   mext4 fuzz IMG DIR N [SEED] [rw]  mount N mutated copies of IMG (and write to them)
 *
 * The tree: small (11 bytes, mode 0640, two names with dir/hard), big
 * (700000 bytes of a pattern), sparse (3 MiB, zero but for ten bytes at
 * 2 MiB), zero (empty), short and long (symbolic links), pipe, empty/,
 * dir/ with 300 files f000.. whose contents are their numbers, one with a
 * 200-byte name, sub/deep, and lost+found.
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

static int bad;

static void check(int ok, const char *what)
{
    if (!ok) {
        printf("mext4: FAIL %s\n", what);
        bad++;
    }
}

static int slurp(const char *path, unsigned char **out, long *len)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0)
        return -1;
    struct stat st;
    fstat(fd, &st);
    unsigned char *b = malloc(st.st_size + 1);
    long n = 0, r;
    while (n < st.st_size && (r = read(fd, b + n, st.st_size - n)) > 0)
        n += r;
    close(fd);
    *out = b;
    *len = n;
    return n == st.st_size ? 0 : -1;
}

static void path(char *buf, const char *dir, const char *name)
{
    snprintf(buf, 1024, "%s/%s", dir, name);
}

static void tree(const char *d)
{
    char p[1024], t[1024];
    unsigned char *b;
    long n;
    struct stat st, st2;

    path(p, d, "small");
    check(slurp(p, &b, &n) == 0 && n == 11 && memcmp(b, "hello ext4\n", 11) == 0, "small contents");
    check(stat(p, &st) == 0 && (st.st_mode & 07777) == 0640 && S_ISREG(st.st_mode), "small mode");
    path(t, d, "dir/hard");
    check(stat(t, &st2) == 0 && st2.st_ino == st.st_ino && st.st_nlink == 2, "hard link shares the file");

    path(p, d, "big");
    int ok = slurp(p, &b, &n) == 0 && n == 700000;
    for (long i = 0; ok && i < n; i++)
        ok = b[i] == (unsigned char)((i * 7 + i / 251) % 256);
    check(ok, "big contents");

    path(p, d, "sparse");
    ok = slurp(p, &b, &n) == 0 && n == (3 << 20);
    for (long i = 0; ok && i < n; i++) {
        long k = i - (2 << 20);
        unsigned char want = (k >= 0 && k < 10) ? "tail-data\n"[k] : 0;
        ok = b[i] == want;
    }
    check(ok, "sparse contents");

    path(p, d, "zero");
    check(stat(p, &st) == 0 && st.st_size == 0 && S_ISREG(st.st_mode), "zero");
    path(p, d, "short");
    long l = readlink(p, t, sizeof t);
    check(l == 5 && memcmp(t, "small", 5) == 0, "short link");
    path(p, d, "long");
    l = readlink(p, t, sizeof t);
    check(l == 86 && memcmp(t, "dir/sub/x", 9) == 0 && memcmp(t + l - 8, "/../deep", 8) == 0, "long link");
    path(p, d, "pipe");
    check(stat(p, &st) == 0 && S_ISFIFO(st.st_mode), "pipe");
    path(p, d, "empty");
    check(stat(p, &st) == 0 && S_ISDIR(st.st_mode), "empty is a directory");
    path(p, d, "lost+found");
    check(stat(p, &st) == 0 && S_ISDIR(st.st_mode), "lost+found");
    path(p, d, "dir/sub/deep");
    check(slurp(p, &b, &n) == 0 && n == 10 && memcmp(b, "deep file\n", 10) == 0, "deep");

    for (int i = 0; i < 300; i++) {
        char nm[32], want[16];
        snprintf(nm, sizeof nm, "dir/f%03d", i);
        path(p, d, nm);
        int w = snprintf(want, sizeof want, "%d\n", i);
        if (!(slurp(p, &b, &n) == 0 && n == w && memcmp(b, want, w) == 0)) {
            check(0, "numbered file");
            break;
        }
    }
    char longp[512];
    memcpy(longp, "dir/", 4);
    memset(longp + 4, 'n', 200);
    longp[204] = 0;
    path(p, d, longp);
    check(slurp(p, &b, &n) == 0 && n == 10 && memcmp(b, "long name\n", 10) == 0, "200-byte name");

    path(p, d, "dir");
    DIR *dp = opendir(p);
    int count = 0;
    struct dirent *e;
    while (dp && (e = readdir(dp)))
        if (strcmp(e->d_name, ".") && strcmp(e->d_name, ".."))
            count++;
    if (dp)
        closedir(dp);
    check(count == 303, "dir has 303 entries");
    path(p, d, "empty");
    dp = opendir(p);
    count = 0;
    while (dp && (e = readdir(dp)))
        if (strcmp(e->d_name, ".") && strcmp(e->d_name, ".."))
            count++;
    if (dp)
        closedir(dp);
    check(count == 0, "empty has nothing");

    char mounts[4096];
    int mfd = open("/proc/self/mounts", O_RDONLY);
    long mn = mfd < 0 ? 0 : read(mfd, mounts, sizeof mounts - 1);
    mounts[mn > 0 ? mn : 0] = 0;
    if (mfd >= 0)
        close(mfd);
    check(strstr(mounts, " ext4 ro,") != NULL, "/proc/self/mounts shows an ext4 mount");

    /* Read-only: every way of changing it fails with EROFS. */
    path(p, d, "new");
    check(open(p, O_WRONLY | O_CREAT, 0644) < 0 && errno == EROFS, "create is refused");
    path(p, d, "small");
    check(open(p, O_WRONLY) < 0 && errno == EROFS, "open for writing is refused");
    check(unlink(p) < 0 && errno == EROFS, "unlink is refused");
    path(p, d, "newdir");
    check(mkdir(p, 0755) < 0 && errno == EROFS, "mkdir is refused");
    path(t, d, "small2");
    path(p, d, "small");
    check(rename(p, t) < 0 && errno == EROFS, "rename is refused");
}

/* The byte at offset i of a file made with key k. */
static unsigned char pat(int k, long i)
{
    return i * 7 + i / 251 + k * 31;
}

/* Writes n bytes of pattern k at offset at of an open file. */
static int put(int fd, int k, long at, long n)
{
    static unsigned char b[40000];
    while (n > 0) {
        long m = n < (long)sizeof b ? n : (long)sizeof b;
        for (long i = 0; i < m; i++)
            b[i] = pat(k, at + i);
        if (pwrite(fd, b, m, at) != m)
            return -1;
        at += m;
        n -= m;
    }
    return 0;
}

static int mk(const char *d, const char *name, int k, long n)
{
    char p[1024];
    path(p, d, name);
    int fd = open(p, O_RDWR | O_CREAT | O_TRUNC, 0644);
    int r = fd < 0 ? -1 : put(fd, k, 0, n);
    if (fd >= 0 && close(fd) != 0)
        r = -1;
    return r;
}

/* Is the file n bytes long, with pattern k up to `to` and from `from`, and
 * zeros between? */
static int is(const char *d, const char *name, int k, long n, long to, long from)
{
    char p[1024];
    unsigned char *b;
    long l;
    path(p, d, name);
    if (slurp(p, &b, &l) != 0)
        return 0;
    int ok = l == n;
    for (long i = 0; ok && i < n; i++)
        ok = b[i] == (i < to || i >= from ? pat(k, i) : 0);
    free(b);
    return ok;
}

static int entries(const char *d, const char *name)
{
    char p[1024];
    path(p, d, name);
    DIR *dp = opendir(p);
    int n = 0;
    while (dp && readdir(dp))
        n++;
    if (dp)
        closedir(dp);
    return n - 2;
}

#define MANY 300

/* Changes the tree; what is left of it is checked by written(). */
static void writes(const char *d)
{
    char p[1024], t[1024];
    struct stat st;
    int fd;

    check(mk(d, "one", 1, 1) == 0 && mk(d, "mid", 2, 70001) == 0 && mk(d, "large", 3, 1500000) == 0, "create");
    path(p, d, "app");
    for (int i = 0; i < 50; i++) {
        fd = open(p, O_WRONLY | O_CREAT | O_APPEND, 0600);
        check(put(fd, 4, i * 777, 777) == 0, "append");
        close(fd);
    }
    /* A hole, a file cut and grown again, and one with its middle removed. */
    path(p, d, "hole");
    fd = open(p, O_RDWR | O_CREAT, 0644);
    check(put(fd, 5, 0, 10) == 0 && put(fd, 5, 5000000, 5000) == 0, "write behind a hole");
    close(fd);
    check(mk(d, "cut", 6, 100000) == 0, "a file to cut");
    path(p, d, "cut");
    check(truncate(p, 12345) == 0 && truncate(p, 50000) == 0, "truncate");
    /* A store through a shared mapping. */
    check(mk(d, "map", 0, 20000) == 0, "a file to map");
    path(p, d, "map");
    fd = open(p, O_RDWR);
    unsigned char *m = mmap(0, 20000, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (m == MAP_FAILED) {
        check(0, "shared mapping");
    } else {
        for (long i = 0; i < 20000; i++)
            m[i] = pat(7, i);
        check(msync(m, 20000, MS_SYNC) == 0, "msync");
        munmap(m, 20000);
    }
    close(fd);

    /* Names: many in one directory, half of them removed; every kind of node. */
    path(p, d, "many");
    check(mkdir(p, 0755) == 0, "mkdir");
    for (int i = 0; i < MANY; i++) {
        snprintf(t, sizeof t, "many/a_rather_long_name_%04d", i);
        if (mk(d, t, i, i % 7 * 100) != 0) {
            check(0, "a file of many");
            break;
        }
    }
    for (int i = 0; i < MANY; i += 2) {
        snprintf(t, sizeof t, "%s/many/a_rather_long_name_%04d", d, i);
        if (unlink(t) != 0) {
            check(0, "remove one of many");
            break;
        }
    }
    path(t, d, "sl");
    check(symlink("mid", t) == 0, "symlink");
    path(t, d, "ll");
    memset(p, 'y', 200);
    p[200] = 0;
    check(symlink(p, t) == 0, "long symlink");
    path(p, d, "mid");
    path(t, d, "many/hard");
    check(link(p, t) == 0, "link");
    path(t, d, "ff");
    check(mkfifo(t, 0622) == 0 && chmod(t, 0622) == 0, "mkfifo");
    path(t, d, "one");
    struct timespec ts[2] = { { 1000000000, 0 }, { 1234567890, 0 } };
    check(chmod(t, 04711) == 0 && chown(t, 1234, 70000) == 0 && chmod(t, 04711) == 0 && utimensat(AT_FDCWD, t, ts, 0) == 0, "chmod, chown, utimensat");

    /* Renames: over a file, a directory into another, over an empty one. */
    check(mk(d, "new", 8, 9000) == 0 && mk(d, "old", 9, 90000) == 0, "files to rename");
    path(p, d, "new");
    path(t, d, "old");
    check(rename(p, t) == 0, "rename over a file");
    path(p, d, "d1");
    path(t, d, "d1/in");
    check(mkdir(p, 0700) == 0 && mkdir(t, 0700) == 0 && mk(d, "d1/in/f", 10, 5) == 0, "nested directories");
    path(t, d, "empty");
    check(rename(p, t) == 0, "rename over an empty directory");
    path(p, d, "empty/in");
    path(t, d, "many/in");
    check(rename(p, t) == 0, "rename a directory into another");
    path(p, d, "many");
    path(t, d, "many/in/many");
    check(rename(p, t) < 0 && errno == EINVAL, "a directory does not go into itself");
    check(rmdir(p) < 0 && errno == ENOTEMPTY, "rmdir of a directory in use");
    path(p, d, "empty");
    check(rmdir(p) == 0 && stat(p, &st) < 0 && errno == ENOENT, "rmdir");

    /* A file that is open lives on without a name. */
    path(p, d, "gone");
    fd = open(p, O_RDWR | O_CREAT, 0600);
    char c = 0;
    check(put(fd, 11, 0, 30000) == 0 && unlink(p) == 0 && put(fd, 11, 30000, 5) == 0, "write after unlink");
    check(fstat(fd, &st) == 0 && st.st_nlink == 0 && st.st_size == 30005 && pread(fd, &c, 1, 30004) == 1 && (unsigned char)c == pat(11, 30004), "read after unlink");
    check(fsync(fd) == 0, "fsync");
    close(fd);

    /* Full, and room again. */
    struct statvfs a, b;
    check(statvfs(d, &a) == 0, "statvfs");
    path(p, d, "fill");
    fd = open(p, O_WRONLY | O_CREAT, 0600);
    static char big[65536];
    long n;
    while ((n = write(fd, big, sizeof big)) == sizeof big)
        ;
    if (n > 0)
        n = write(fd, big, sizeof big);
    check(n < 0 && errno == ENOSPC, "a full file system says ENOSPC");
    close(fd);
    check(unlink(p) == 0, "remove the big file");
    sync();
    check(statvfs(d, &b) == 0 && a.f_bfree == b.f_bfree && a.f_ffree == b.f_ffree, "its blocks are free again");
}

static void written(const char *d)
{
    char p[1024], t[1024];
    struct stat st, st2;

    check(is(d, "one", 1, 1, 1, 1) && is(d, "mid", 2, 70001, 70001, 0) && is(d, "large", 3, 1500000, 1500000, 0), "created files");
    check(is(d, "app", 4, 50 * 777, 50 * 777, 0), "appended file");
    check(is(d, "hole", 5, 5005000, 10, 5000000), "the hole reads as zeros");
    check(is(d, "cut", 6, 50000, 12345, 50000), "what was cut reads as zeros");
    check(is(d, "map", 7, 20000, 20000, 0), "the stores through the mapping");
    check(entries(d, "many") == MANY / 2 + 2, "the number of files left");
    for (int i = 1; i < MANY; i += 2) {
        snprintf(t, sizeof t, "many/a_rather_long_name_%04d", i);
        if (!is(d, t, i, i % 7 * 100, i % 7 * 100, 0)) {
            check(0, "one of the files left");
            break;
        }
    }
    path(p, d, "sl");
    long l = readlink(p, t, sizeof t);
    check(l == 3 && memcmp(t, "mid", 3) == 0, "symbolic link");
    path(p, d, "ll");
    l = readlink(p, t, sizeof t);
    check(l == 200 && t[0] == 'y' && t[199] == 'y', "long symbolic link");
    path(p, d, "mid");
    path(t, d, "many/hard");
    check(stat(p, &st) == 0 && stat(t, &st2) == 0 && st.st_ino == st2.st_ino && st.st_nlink == 2, "hard link");
    path(p, d, "ff");
    check(stat(p, &st) == 0 && S_ISFIFO(st.st_mode) && (st.st_mode & 07777) == 0622, "fifo");
    path(p, d, "one");
    check(stat(p, &st) == 0 && (st.st_mode & 07777) == 04711 && st.st_uid == 1234 && st.st_gid == 70000 && st.st_mtime == 1234567890, "mode, owner and time");
    check(is(d, "old", 8, 9000, 9000, 0), "the renamed file");
    path(p, d, "new");
    check(stat(p, &st) < 0 && errno == ENOENT, "its old name is gone");
    check(is(d, "many/in/f", 10, 5, 5, 0), "the moved directory");
    path(p, d, "many");
    check(stat(p, &st) == 0 && st.st_nlink == 3, "link count of a directory");
    path(p, d, "gone");
    check(stat(p, &st) < 0 && errno == ENOENT, "the unlinked file is gone");
}

/* Reads what is under dir: every name's stat, link and directory, and the
 * first 256 KiB of each file, until *left names have been seen. Any of it
 * may fail on a damaged image. */
static void walk(const char *dir, int depth, int *left)
{
    DIR *d = opendir(dir);
    struct dirent *e;
    static char buf[65536];
    while (d && *left > 0 && (e = readdir(d))) {
        char p[2048];
        struct stat st;
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, ".."))
            continue;
        --*left;
        snprintf(p, sizeof p, "%s/%s", dir, e->d_name);
        if (lstat(p, &st) != 0)
            continue;
        if (S_ISLNK(st.st_mode)) {
            readlink(p, buf, sizeof buf);
        } else if (S_ISDIR(st.st_mode)) {
            if (depth > 0)
                walk(p, depth - 1, left);
        } else if (S_ISREG(st.st_mode)) {
            int fd = open(p, O_RDONLY);
            for (int i = 0; fd >= 0 && i < 4 && read(fd, buf, sizeof buf) > 0; i++)
                ;
            if (fd >= 0)
                close(fd);
        }
    }
    if (d)
        closedir(d);
}

/* Changes a file system that may be damaged: any of it may fail. */
static void scribble(const char *d, int r)
{
    char p[1024], t[1024];
    for (int i = 0; i < 40; i++) {
        snprintf(p, sizeof p, "s%d", i);
        mk(d, p, i, i * 1000);
        snprintf(p, sizeof p, "%s/dir/f%03d", d, (r * 17 + i * 5) % 300);
        if (i % 3 == 0) {
            snprintf(t, sizeof t, "%s/dir/n%d", d, i);
            rename(p, t);
        } else if (i % 3 == 1) {
            truncate(p, i * 3000);
        } else {
            unlink(p);
        }
    }
    path(p, d, "big");
    truncate(p, 1000);
    path(p, d, "sparse");
    unlink(p);
    path(p, d, "nd");
    mkdir(p, 0755);
    path(t, d, "dir/sub");
    rename(p, t);
    path(p, d, "dir/sub/deep");
    unlink(p);
    rmdir(t);
    sync();
}

/* Mounts mutated copies of IMG on DIR: a few bytes of the first 1 MiB (where an
 * image's metadata is) changed each time, from a fixed seed. A mount may
 * succeed or fail with any error, but must not hang or crash, and what is
 * mounted must unmount and leave the directory empty. With rw, files are made,
 * grown and removed too, which may fail as well. */
static void fuzz(const char *img, const char *dir, int rounds, unsigned seed, int rw)
{
    unsigned char *b;
    long n;
    if (slurp(img, &b, &n) != 0) {
        check(0, "fuzz: read the image");
        return;
    }
    long span = n < (1 << 20) ? n : (1 << 20);
    int mounted = 0;
    unsigned char *w = malloc(n);
    for (int r = 0; r < rounds; r++) {
        memcpy(w, b, n);
        seed = seed * 1103515245u + 12345u;
        int flips = 1 + (seed >> 16) % 8;
        for (int k = 0; k < flips; k++) {
            seed = seed * 1103515245u + 12345u;
            long at = ((seed >> 8) & 0xfffff) % span;
            seed = seed * 1103515245u + 12345u;
            /* Half the time a byte is made 0 or 0xff, which turns counts and
             * offsets into extremes; otherwise it is flipped at random. */
            switch ((seed >> 20) % 3) {
            case 0: w[at] = 0; break;
            case 1: w[at] = 0xff; break;
            default: w[at] ^= 1 << ((seed >> 12) % 8);
            }
        }
        int fd = open("/tmp/fz.img", O_WRONLY | O_CREAT | O_TRUNC, 0600);
        long off = 0;
        while (fd >= 0 && off < n) {
            long m = write(fd, w + off, n - off);
            if (m <= 0)
                break;
            off += m;
        }
        if (fd >= 0)
            close(fd);
        if (off != n) {
            check(0, "fuzz: write the copy");
            break;
        }
        if (mount("/tmp/fz.img", dir, "ext4", rw ? 0 : MS_RDONLY, 0) == 0) {
            mounted++;
            int left = rw ? 60 : 400;
            walk(dir, 6, &left);
            if (rw)
                scribble(dir, r);
            if (umount(dir) != 0) {
                check(0, "fuzz: umount");
                break;
            }
        }
        unlink("/tmp/fz.img");
    }
    printf("mext4: fuzz %d rounds, %d mounted\n", rounds, mounted);
}

int main(int argc, char **argv)
{
    if (argc >= 5 && strcmp(argv[1], "fuzz") == 0) {
        fuzz(argv[2], argv[3], atoi(argv[4]), argc > 5 ? atoi(argv[5]) : 1, argc > 6);
        printf(bad ? "mext4: %d failed\n" : "mext4: clean\n", bad);
        return bad != 0;
    }
    if (argc < 4) {
        printf("usage: mext4 tree|write|refuse IMG DIR [TYPE]\n");
        return 2;
    }
    const char *type = argc > 4 ? argv[4] : "ext4";
    if (strcmp(argv[1], "write") == 0) {
        for (int again = 0; again < 2; again++) {
            if (mount(argv[2], argv[3], type, 0, 0) < 0) {
                printf("mext4: FAIL mount: %s\n", strerror(errno));
                return 1;
            }
            if (!again)
                writes(argv[3]);
            written(argv[3]);
            check(mount(NULL, argv[3], NULL, MS_REMOUNT | MS_RDONLY, 0) == 0 && mk(argv[3], "x", 0, 1) < 0 && errno == EROFS, "remount read-only");
            check(mount(NULL, argv[3], NULL, MS_REMOUNT, 0) == 0 && mk(argv[3], "x", 0, 1) == 0, "remount read-write");
            check(umount(argv[3]) == 0, "umount");
        }
        printf(bad ? "mext4: %d failed\n" : "mext4: clean\n", bad);
        return bad != 0;
    }
    int r = mount(argv[2], argv[3], type, MS_RDONLY, 0);
    if (strcmp(argv[1], "refuse") == 0) {
        check(r < 0 && errno == EINVAL, "the image is refused with EINVAL");
        if (r == 0)
            umount(argv[3]);
    } else {
        if (r < 0) {
            printf("mext4: FAIL mount: %s\n", strerror(errno));
            return 1;
        }
        tree(argv[3]);
        check(umount(argv[3]) == 0, "umount");
        check(rmdir(argv[3]) == 0, "mount point is empty again");
    }
    printf(bad ? "mext4: %d failed\n" : "mext4: clean\n", bad);
    return bad != 0;
}
