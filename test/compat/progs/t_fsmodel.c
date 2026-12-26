/* Random file operations checked against a model kept in memory: files and
 * hard links made, written, appended to, cut, renamed over each other and
 * removed, and directories made and removed, over a few names, so names and
 * the slots behind them are used again at once. It does so on the disk
 * (where a change waits in memory for a commit that may come between any
 * two of them) and in /tmp. Every so often it pauses for a commit and then
 * reads the whole tree back. */
#include "compat.h"
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>

#define DIRS 4
#define NAMES 6
#define FILES 64
#define MAXLEN 9000

static struct { int used, len, links; unsigned char b[MAXLEN]; } file[FILES];
static int name[DIRS][NAMES];           /* the file it names plus 1, or 0 */
static int have[DIRS];                  /* directory 0 is the tree's root */
static int last;                        /* the directory made last: half of the work is in it */
static const char *root;
static unsigned long seed;
static char why[200];

static unsigned rnd(unsigned n) {
    seed = seed * 6364136223846793005ul + 1442695040888963407ul;
    return (seed >> 33) % n;
}

static const char *path(char *p, int d, int n) {
    int at = sprintf(p, "%s", root);
    if (d) at += sprintf(p + at, "/d%d", d);
    if (n >= 0) sprintf(p + at, "/n%d", n);
    return p;
}

static void drop(int f) {
    if (--file[f].links == 0) file[f].used = 0;
}

static int bad(const char *what, int d, int n) {
    char p[100];
    snprintf(why, sizeof why, "%s %s: errno %d", what, path(p, d, n), errno);
    return 0;
}

/* The tree is what the model says. */
static int tree_ok(void) {
    static unsigned char b[MAXLEN + 1];
    char p[100];
    for (int d = 0; d < DIRS; d++) {
        DIR *h = opendir(path(p, d, -1));
        if (!!h != have[d]) return bad("directory", d, -1);
        if (!h) continue;
        int seen = 0, want = 0;
        while (readdir(h)) seen++;
        closedir(h);
        for (int n = 0; n < NAMES; n++) want += name[d][n] != 0;
        if (d == 0)
            for (int e = 1; e < DIRS; e++) want += have[e];
        if (seen != want + 2) {
            snprintf(why, sizeof why, "%s lists %d names, want %d", p, seen - 2, want);
            return 0;
        }
        for (int n = 0; n < NAMES; n++) {
            struct stat st;
            int f = name[d][n] - 1, fd = open(path(p, d, n), O_RDONLY);
            if ((fd >= 0) != (f >= 0)) return bad("open", d, n);
            if (fd < 0) continue;
            int got = read(fd, b, sizeof b), r = fstat(fd, &st);
            close(fd);
            if (r || got != file[f].len || st.st_size != file[f].len || memcmp(b, file[f].b, got)) return bad("contents of", d, n);
            if ((int)st.st_nlink != file[f].links) return bad("link count of", d, n);
        }
    }
    return 1;
}

static int step(void) {
    char p[100], q[100];
    int d = rnd(2) ? last : rnd(DIRS), n = rnd(NAMES), e = rnd(DIRS), m = rnd(NAMES), f = name[d][n] - 1, r, want;
    path(p, d, n);
    path(q, e, m);
    switch (rnd(12)) {
    case 0: case 1: case 2: case 3: {   /* write a file whole, or append */
        int app = rnd(3) == 0, len = rnd(4) ? rnd(200) : rnd(3000), was;
        int fd = open(p, O_WRONLY | O_CREAT | (app ? O_APPEND : O_TRUNC), 0644);
        if ((fd >= 0) != have[d]) return bad("create", d, n);
        if (fd < 0) return 1;
        if (f < 0) {
            for (f = 0; file[f].used; f++);
            file[f].used = file[f].links = 1;
            file[f].len = 0;
            name[d][n] = f + 1;
        }
        was = app ? file[f].len : 0;
        if (was + len > MAXLEN) len = MAXLEN - was;
        for (int i = 0; i < len; i++) file[f].b[was + i] = 1 + rnd(255);
        file[f].len = was + len;
        r = write(fd, file[f].b + was, len);
        close(fd);
        return r == len || bad("write", d, n);
    }
    case 4: case 5: case 6:             /* remove */
        if ((unlink(p) == 0) != (f >= 0)) return bad("unlink", d, n);
        if (f >= 0) drop(f), name[d][n] = 0;
        return 1;
    case 7: case 8:                     /* link */
        want = f >= 0 && have[e] && !name[e][m];
        if ((link(p, q) == 0) != want) return bad("link to", e, m);
        if (want) name[e][m] = f + 1, file[f].links++;
        return 1;
    case 9:                             /* rename, over what is there */
        want = f >= 0 && have[e];
        if ((rename(p, q) == 0) != want) return bad("rename to", e, m);
        if (want && name[e][m] != f + 1) {
            if (name[e][m]) drop(name[e][m] - 1);
            name[e][m] = f + 1;
            name[d][n] = 0;
        }
        return 1;
    case 10:                            /* cut or grow */
        if (f < 0) return 1;
        r = rnd(MAXLEN);
        if (truncate(p, r)) return bad("truncate", d, n);
        if (r > file[f].len) memset(file[f].b + file[f].len, 0, r - file[f].len);
        file[f].len = r;
        return 1;
    default:                            /* make a directory, or remove one with all in it */
        d = 1 + rnd(DIRS - 1);
        path(q, d, -1);
        if (!have[d]) {
            if (mkdir(q, 0755)) return bad("mkdir", d, -1);
            have[last = d] = 1;
            return 1;
        }
        for (n = 0; n < NAMES; n++) {
            if (!name[d][n]) continue;
            if (rmdir(q) == 0) return bad("rmdir of a full", d, -1);
            if (unlink(path(p, d, n))) return bad("unlink", d, n);
            drop(name[d][n] - 1);
            name[d][n] = 0;
        }
        if (rmdir(q)) return bad("rmdir", d, -1);
        have[d] = 0;
        return 1;
    }
}

static int run(const char *dir, unsigned long s, int steps) {
    char p[100];
    root = dir;
    seed = s;
    memset(file, 0, sizeof file);
    memset(name, 0, sizeof name);
    memset(have, 0, sizeof have);
    if (mkdir(dir, 0755)) return bad("mkdir", 0, -1);
    have[0] = 1;
    last = 0;
    int ok = 1, i;
    for (i = 0; i < steps && ok; i++) {
        ok = step();
        if (ok && i % 16 == 15) ok = tree_ok();
        if (ok && i % 256 == 255) {
            usleep(150000);             /* past the commit that waits for more writes */
            ok = tree_ok();
        }
    }
    if (!ok) printf("  seed %lu step %d: %s\n", s, i, why);
    for (int d = DIRS - 1; d >= 0; d--) {
        for (int n = 0; n < NAMES; n++) unlink(path(p, d, n));
        rmdir(path(p, d, -1));
    }
    return ok;
}

/* t_fsmodel [DIRECTORY [STEPS [SEEDS]]]: the directory is made, and removed
 * at the end. */
int main(int argc, char **argv) {
    const char *disk = argc > 1 ? argv[1] : access("/disk", W_OK) ? "fsmodel.d" : "/disk/fsmodel.d";
    int steps = argc > 2 ? atoi(argv[2]) : 1500, seeds = argc > 3 ? atoi(argv[3]) : 4;
    setup();
    int ok = 1;
    for (int s = 1; s <= seeds && ok; s++) ok = run(disk, s, steps);
    EXPECT("files on the disk match a model of them", ok);
    EXPECT("files in /tmp match a model of them", run("/tmp/fsmodel.t", 5, steps));
    return done();
}
