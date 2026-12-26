/* The boot state of an installed BastiOS disk (docs/updating.md): which of
 * the two system slots starts. One sector, kept twice on the boot state
 * partition, in 4 KiB blocks 0 and 1. A change writes the older copy, so a
 * power cut in the middle of it leaves the newer one, which still checks out.
 *
 * Shared by the boot loader (boot/limine-ab), bstboot (user/bstboot.c), and in
 * shape by tools/mkinstall.py, which makes the first state. Little-endian. */
#ifndef BST_BOOTSTATE_H
#define BST_BOOTSTATE_H
#include <stdint.h>

#define BS_MAGIC 0x31544F4F42545342ull          /* "BSTBOOT1" */
#define BS_COPIES 2
#define BS_COPY_SECTORS 8                       /* a copy every 4 KiB */
#define BS_NONE 0xFFFFFFFFu
#define BS_VERSION_LEN 64

struct bootstate {
    uint64_t magic;
    uint64_t seq;                               /* the higher of two good copies is the state */
    uint32_t good;                              /* the slot known to work: 0 (a) or 1 (b) */
    uint32_t trial;                             /* a new system not yet confirmed, or BS_NONE */
    uint32_t tries;                             /* starts the trial slot has left */
    uint32_t zero;
    char version[2][BS_VERSION_LEN];            /* what each slot holds; empty: nothing to start */
    uint8_t pad[512 - 32 - 2 * BS_VERSION_LEN - 4];
    uint32_t crc;                               /* CRC-32 of the 508 bytes before it */
};

_Static_assert(sizeof(struct bootstate) == 512, "the boot state is one sector");

static inline uint32_t bs_crc(const struct bootstate *s) {
    const uint8_t *p = (const uint8_t *)s;
    uint32_t c = 0xFFFFFFFFu;
    for (int i = 0; i < 508; i++) {
        c ^= p[i];
        for (int k = 0; k < 8; k++)
            c = c & 1 ? 0xEDB88320u ^ (c >> 1) : c >> 1;
    }
    return ~c;
}

static inline int bs_valid(const struct bootstate *s) {
    return s->magic == BS_MAGIC && s->good < 2 && (s->trial < 2 || s->trial == BS_NONE) && s->crc == bs_crc(s);
}

/* The current one of two copies, or -1 when neither checks out. */
static inline int bs_pick(const struct bootstate *a, const struct bootstate *b) {
    int va = bs_valid(a), vb = bs_valid(b);
    if (va && vb)
        return b->seq > a->seq;
    return va ? 0 : vb ? 1 : -1;
}

#endif
