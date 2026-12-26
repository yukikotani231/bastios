/* Code generated at run time, the way JIT compilers place it: one memfd
 * mapped twice (writable, and executable at another address), and an
 * anonymous mapping written first and made executable afterwards. */
#include "compat.h"
#ifdef __x86_64__
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

static void emit(unsigned char *p, int v) {            /* mov eax, v; ret */
    p[0] = 0xb8; p[1] = v; p[2] = 0; p[3] = 0; p[4] = 0; p[5] = 0xc3;
}

int main(void) {
    if (begin("code written through one mapping of a memfd runs through another")) {
        int fd = syscall(SYS_memfd_create, "jit", 0), ok = 0;
        if (fd >= 0 && ftruncate(fd, 1 << 20) == 0) {
            unsigned char *rw = mmap(0, 1 << 20, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
            unsigned char *rx = mmap(0, 1 << 20, PROT_READ | PROT_EXEC, MAP_SHARED, fd, 0);
            if (rw != MAP_FAILED && rx != MAP_FAILED) {
                emit(rw, 42); emit(rw + 4096, 7);
                ok = ((int (*)(void))rx)() == 42 && ((int (*)(void))(rx + 4096))() == 7;
            }
        }
        if (ok) pass(); else fail("memfd %d", fd);
    }
    if (begin("an anonymous mapping written, then made executable, runs")) {
        unsigned char *p = mmap(0, 1 << 20, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        int ok = 0;
        if (p != MAP_FAILED) {
            emit(p, 5); emit(p + 8192, 9);
            ok = mprotect(p, 1 << 20, PROT_READ | PROT_EXEC) == 0
                && ((int (*)(void))p)() == 5 && ((int (*)(void))(p + 8192))() == 9;
        }
        if (ok) pass(); else fail("mapping");
    }
    if (begin("an anonymous mapping that is writable and executable at once runs")) {
        unsigned char *p = mmap(0, 1 << 20, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        int ok = 0;
        if (p != MAP_FAILED) {
            emit(p, 3); emit(p + 12288, 4);
            ok = ((int (*)(void))p)() == 3 && ((int (*)(void))(p + 12288))() == 4;
        }
        if (ok) pass(); else fail("mapping");
    }
    if (begin("a memfd mapped at a fixed address, written and run through a second mapping")) {
        int fd = syscall(SYS_memfd_create, "jit2", 0), ok = 0;
        if (fd >= 0 && ftruncate(fd, 1 << 21) == 0) {
            unsigned char *base = mmap(0, 1 << 22, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
            unsigned char *rw = mmap(base, 1 << 21, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, fd, 0);
            unsigned char *rx = mmap(base + (1 << 21), 1 << 21, PROT_READ | PROT_EXEC, MAP_SHARED | MAP_FIXED, fd, 0);
            if (base != MAP_FAILED && rw == base && rx == base + (1 << 21)) {
                emit(rw + 20000, 11);
                ok = ((int (*)(void))(rx + 20000))() == 11;
                emit(rw + 20000, 12);
                ok = ok && ((int (*)(void))(rx + 20000))() == 12;
            }
        }
        if (ok) pass(); else fail("fixed memfd");
    }
    if (begin("a reservation made writable and executable with mprotect runs")) {
        unsigned char *p = mmap(0, 1 << 28, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
        int ok = 0;
        if (p != MAP_FAILED && mprotect(p + (1 << 20), 1 << 24, PROT_READ | PROT_WRITE | PROT_EXEC) == 0) {
            emit(p + (1 << 20) + 4096, 21); emit(p + (1 << 20) + (1 << 23), 22);
            ok = ((int (*)(void))(p + (1 << 20) + 4096))() == 21 && ((int (*)(void))(p + (1 << 20) + (1 << 23)))() == 22;
        }
        if (ok) pass(); else fail("reservation");
    }
    if (begin("a writable mapping made writable and executable with mprotect runs")) {
        unsigned char *p = mmap(0, 1 << 22, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        int ok = 0;
        if (p != MAP_FAILED) {
            emit(p, 31);                                   /* touched before */
            ok = mprotect(p, 1 << 22, PROT_READ | PROT_WRITE | PROT_EXEC) == 0;
            emit(p + 8192, 32);                            /* touched after */
            ok = ok && ((int (*)(void))p)() == 31 && ((int (*)(void))(p + 8192))() == 32;
        }
        if (ok) pass(); else fail("rw to rwx");
    }
    if (begin("a large writable and executable mapping runs far into it")) {
        unsigned char *p = mmap(0, 1UL << 31, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
        int ok = 0;
        if (p != MAP_FAILED) {
            emit(p + (1UL << 30), 41);
            ok = ((int (*)(void))(p + (1UL << 30)))() == 41;
        }
        if (ok) pass(); else fail("large rwx");
    }
    if (begin("a writable and executable mapping made inside a reservation with MAP_FIXED runs")) {
        unsigned char *r = mmap(0, 1 << 30, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
        int ok = 0;
        if (r != MAP_FAILED) {
            unsigned char *p = mmap(r + (1 << 22), 1 << 22, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
            if (p == r + (1 << 22)) {
                emit(p + 100, 51); emit(p + 8192, 52);
                ok = ((int (*)(void))(p + 100))() == 51 && ((int (*)(void))(p + 8192))() == 52;
                /* replaced by another writable and executable mapping */
                unsigned char *q = mmap(p, 1 << 22, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
                emit(q + 4096, 53);
                ok = ok && q == p && ((int (*)(void))(q + 4096))() == 53;
            }
        }
        if (ok) pass(); else fail("fixed rwx");
    }
    if (begin("a writable and executable page given back with madvise and used again runs")) {
        unsigned char *p = mmap(0, 1 << 20, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        int ok = 0;
        if (p != MAP_FAILED) {
            emit(p, 61);
            ok = ((int (*)(void))p)() == 61 && madvise(p, 1 << 20, MADV_DONTNEED) == 0;
            emit(p, 62);
            ok = ok && ((int (*)(void))p)() == 62;
        }
        if (ok) pass(); else fail("madvise");
    }
    if (begin("a writable and executable mapping unmapped and mapped again runs")) {
        int ok = 1;
        for (int i = 0; i < 3 && ok; i++) {
            unsigned char *p = mmap(0, 1 << 20, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            if (p == MAP_FAILED) { ok = 0; break; }
            emit(p + 4096 * i, 70 + i);
            ok = ((int (*)(void))(p + 4096 * i))() == 70 + i;
            munmap(p, 1 << 20);
        }
        if (ok) pass(); else fail("remap");
    }
    if (begin("a writable and executable mapping toggled between executable and writable runs")) {
        unsigned char *p = mmap(0, 1 << 20, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        int ok = p != MAP_FAILED;
        for (int i = 0; ok && i < 4; i++) {
            ok = mprotect(p, 1 << 20, PROT_READ | PROT_WRITE) == 0;
            emit(p + 4096 * i, 80 + i);
            ok = ok && mprotect(p, 1 << 20, PROT_READ | PROT_EXEC) == 0 && ((int (*)(void))(p + 4096 * i))() == 80 + i;
        }
        if (ok) pass(); else fail("toggle");
    }
    return done();
}
#else
int main(void) { return 0; }
#endif
