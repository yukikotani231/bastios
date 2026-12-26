/* bstboot: updates an installed BastiOS safely (docs/updating.md), against
 * musl.
 *
 *     bstboot                 which slot runs, and what each holds
 *     bstboot update FILE     writes the update (tools/mkupdate.py; `-` is the
 *                             standard input) to the other slot, checks it on
 *                             the disk, and has the next start try it
 *     bstboot confirm         the system that runs works: start it from now on
 *     bstboot rollback        start the other slot again from now on
 *
 * The disk has two system slots. The one that runs is never written. The new
 * system is started at most TRIES times without being confirmed; then the
 * boot loader (boot/limine-ab) goes back to the old one. The order of the
 * writes is what makes a power cut harmless at any point:
 *   1. the boot state says the other slot holds nothing to start;
 *   2. the other slot is written, read back and compared with its SHA-256;
 *   3. the boot state says to try it.
 * The boot state is one sector with a checksum, kept twice, and a change
 * writes the older copy (user/bootstate.h). */
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>
#include "bootstate.h"

#define SYS_bstdisk 20819
enum { BD_SLOT = 6, BD_PART_SIZE, BD_PART_READ, BD_PART_WRITE };
#define STATE 2                                  /* the boot state's partition, after slots 0 and 1 */
#define BLOCK 4096
#define SECTORS 8                                /* in a block */
#define TRIES 3

static int64_t bd(long op, int part, uint64_t sector, void *buf) {
    return syscall(SYS_bstdisk, op, (uint64_t)part << 48 | sector, buf);
}

static void die(const char *what) {
    fprintf(stderr, "bstboot: %s: %s\n", what, strerror(errno));
    exit(1);
}

static void stop(const char *why) {
    fprintf(stderr, "bstboot: %s\n", why);
    exit(1);
}

/* ---------------------------------------------------------------- SHA-256 */

struct sha { uint32_t h[8]; uint64_t n; uint8_t b[64]; };

static uint32_t ror(uint32_t x, int n) { return x >> n | x << (32 - n); }

static void sha_block(struct sha *s, const uint8_t *p) {
    static const uint32_t K[64] = {
        0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
        0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
        0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
        0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
        0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
        0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
        0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
        0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};
    uint32_t w[64], v[8];
    for (int i = 0; i < 16; i++)
        w[i] = (uint32_t)p[4 * i] << 24 | p[4 * i + 1] << 16 | p[4 * i + 2] << 8 | p[4 * i + 3];
    for (int i = 16; i < 64; i++)
        w[i] = w[i - 16] + (ror(w[i - 15], 7) ^ ror(w[i - 15], 18) ^ w[i - 15] >> 3) + w[i - 7]
             + (ror(w[i - 2], 17) ^ ror(w[i - 2], 19) ^ w[i - 2] >> 10);
    memcpy(v, s->h, sizeof v);
    for (int i = 0; i < 64; i++) {
        uint32_t a = v[7] + (ror(v[4], 6) ^ ror(v[4], 11) ^ ror(v[4], 25)) + ((v[4] & v[5]) ^ (~v[4] & v[6])) + K[i] + w[i];
        uint32_t b = (ror(v[0], 2) ^ ror(v[0], 13) ^ ror(v[0], 22)) + ((v[0] & v[1]) ^ (v[0] & v[2]) ^ (v[1] & v[2]));
        memmove(v + 1, v, 7 * sizeof v[0]);
        v[4] += a;
        v[0] = a + b;
    }
    for (int i = 0; i < 8; i++)
        s->h[i] += v[i];
}

static void sha_start(struct sha *s) {
    static const uint32_t H[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    memcpy(s->h, H, sizeof H);
    s->n = 0;
}

/* Whole blocks only (an image is a multiple of 4096 bytes). */
static void sha_add(struct sha *s, const uint8_t *p, size_t n) {
    s->n += n;
    for (; n >= 64; p += 64, n -= 64)
        sha_block(s, p);
}

static void sha_end(struct sha *s, uint8_t out[32]) {
    memset(s->b, 0, 64);
    s->b[0] = 0x80;
    for (int i = 0; i < 8; i++)
        s->b[56 + i] = s->n * 8 >> (56 - 8 * i);
    sha_block(s, s->b);
    for (int i = 0; i < 32; i++)
        out[i] = s->h[i / 4] >> (24 - 8 * (i % 4));
}

/* ---------------------------------------------------------------- the boot state */

static union { uint8_t b[BLOCK]; struct bootstate s; } copy[BS_COPIES];
static int cur;                                  /* the copy that is the state */

static struct bootstate *load(void) {
    for (int i = 0; i < BS_COPIES; i++)
        if (bd(BD_PART_READ, STATE, i * BS_COPY_SECTORS, copy[i].b) != 0) {
            if (errno == ENODEV || errno == ENOSYS)
                stop("this system was not started from an installed disk with system slots");
            if (errno != EIO)
                die("the boot state");
            memset(copy[i].b, 0, BLOCK);         /* a bad sector: the other copy may do */
        }
    cur = bs_pick(&copy[0].s, &copy[1].s);
    if (cur < 0)
        stop("the disk's boot state is damaged");
    return &copy[cur].s;
}

/* Makes *n the state: writes the older copy, and reads it back. */
static void save(const struct bootstate *n) {
    int old = 1 - cur;
    uint8_t back[BLOCK];
    struct bootstate s = *n;
    s.seq = copy[cur].s.seq + 1;
    s.crc = bs_crc(&s);
    memset(copy[old].b, 0, BLOCK);
    copy[old].s = s;
    if (bd(BD_PART_WRITE, STATE, old * BS_COPY_SECTORS, copy[old].b) != 0)
        die("writing the boot state");
    if (bd(BD_PART_READ, STATE, old * BS_COPY_SECTORS, back) != 0)
        die("reading the boot state back");
    if (memcmp(back, copy[old].b, BLOCK) != 0)
        stop("the boot state does not read back as written");
    cur = old;
}

static int running(void) {
    int64_t r = bd(BD_SLOT, 0, 0, 0);
    if (r < 0 && errno == EPERM)
        stop("only root can do this");
    if (r != 1 && r != 2)
        stop("this system was not started from an installed disk with system slots");
    return r - 1;
}

/* ---------------------------------------------------------------- commands */

static int cmd_status(void) {
    int run = running();
    const struct bootstate *s = load();
    for (int i = 0; i < 2; i++) {
        const char *v = s->version[i];
        printf("slot %c: %.*s%s%s", 'a' + i, BS_VERSION_LEN, *v ? v : "empty", i == run ? ", running" : "",
               (uint32_t)i == s->good ? ", known to work" : "");
        if ((uint32_t)i == s->trial && i == run)
            printf(", on trial (bstboot confirm keeps it)");
        else if ((uint32_t)i == s->trial && s->tries)
            printf(", to be tried at the next start");
        else if ((uint32_t)i == s->trial)
            printf(", did not come up");
        printf("\n");
    }
    return 0;
}

struct header {
    char magic[8];
    uint64_t size;
    uint8_t sha[32];
    char version[BS_VERSION_LEN];
    uint8_t zero[512 - 8 - 8 - 32 - BS_VERSION_LEN - 4];
    uint32_t crc;
};
_Static_assert(sizeof(struct header) == 512, "an update's header is one sector");

static void get(int fd, void *buf, size_t n) {
    for (size_t at = 0; at < n;) {
        ssize_t r = read(fd, (char *)buf + at, n - at);
        if (r < 0 && errno == EINTR)
            continue;
        if (r < 0)
            die("reading the update");
        if (r == 0)
            stop("the update ends early; nothing was changed that is in use");
        at += r;
    }
}

static int cmd_update(const char *path) {
    int run = running(), to = 1 - run;
    struct bootstate s = *load();
    if (s.good != (uint32_t)run)
        stop("the running system is still on trial: `bstboot confirm` keeps it, a restart goes back");
    int fd = strcmp(path, "-") == 0 ? 0 : open(path, O_RDONLY);
    if (fd < 0)
        die(path);
    struct header h;
    get(fd, &h, sizeof h);
    /* The CRC is made as the boot state's: over the 508 bytes before it. */
    if (memcmp(h.magic, "BSTUPD01", 8) != 0 || h.crc != bs_crc((const struct bootstate *)&h) || h.version[0] == 0
        || h.version[BS_VERSION_LEN - 1] != 0)
        stop("this is not a BastiOS update");
    int64_t room = bd(BD_PART_SIZE, to, 0, 0);
    if (room < 0)
        die("the other slot");
    if (h.size == 0 || h.size % BLOCK || h.size / 512 > (uint64_t)room)
        stop("the update does not fit in a slot");

    /* From here the slot's old contents are gone: say so first. */
    s.trial = BS_NONE;
    s.tries = 0;
    memset(s.version[to], 0, BS_VERSION_LEN);
    save(&s);

    printf("writing %s to slot %c (%llu KiB)\n", h.version, 'a' + to, (unsigned long long)h.size >> 10);
    fflush(stdout);
    static uint8_t b[BLOCK];
    uint8_t sum[32];
    struct sha sh;
    sha_start(&sh);
    for (uint64_t at = 0; at < h.size; at += BLOCK) {
        get(fd, b, BLOCK);
        sha_add(&sh, b, BLOCK);
        if (bd(BD_PART_WRITE, to, at / 512, b) != 0)
            die("writing the slot");
    }
    sha_end(&sh, sum);
    if (memcmp(sum, h.sha, 32) != 0)
        stop("the update is damaged (its SHA-256 differs); the running system stays");
    sha_start(&sh);
    for (uint64_t at = 0; at < h.size; at += BLOCK) {
        if (bd(BD_PART_READ, to, at / 512, b) != 0)
            die("reading the slot back");
        sha_add(&sh, b, BLOCK);
    }
    sha_end(&sh, sum);
    if (memcmp(sum, h.sha, 32) != 0)
        stop("the slot does not read back as written; the running system stays");

    s.trial = to;
    s.tries = TRIES;
    memcpy(s.version[to], h.version, BS_VERSION_LEN);
    save(&s);
    printf("the next start tries it; `bstboot confirm` there keeps it\n");
    return 0;
}

static int cmd_confirm(void) {
    int run = running();
    struct bootstate s = *load();
    if (s.good == (uint32_t)run && s.trial != (uint32_t)run) {
        printf("slot %c is already the one to start\n", 'a' + run);
        return 0;
    }
    s.good = run;
    s.trial = BS_NONE;
    s.tries = 0;
    save(&s);
    printf("slot %c (%s) starts from now on\n", 'a' + run, s.version[run]);
    return 0;
}

static int cmd_rollback(void) {
    int run = running(), to = 1 - run;
    struct bootstate s = *load();
    if (s.version[to][0] == 0)
        stop("the other slot is empty");
    if (s.trial == (uint32_t)to)
        stop("the other slot was never known to work");
    s.good = to;
    s.trial = BS_NONE;
    s.tries = 0;
    save(&s);
    printf("slot %c (%s) starts from now on; restart to use it\n", 'a' + to, s.version[to]);
    return 0;
}

int main(int argc, char **argv) {
    if (argc == 1 || (argc == 2 && strcmp(argv[1], "status") == 0))
        return cmd_status();
    if (argc == 3 && strcmp(argv[1], "update") == 0)
        return cmd_update(argv[2]);
    if (argc == 2 && strcmp(argv[1], "confirm") == 0)
        return cmd_confirm();
    if (argc == 2 && strcmp(argv[1], "rollback") == 0)
        return cmd_rollback();
    fprintf(stderr, "usage: bstboot [status | update FILE | confirm | rollback]\n");
    return 2;
}
