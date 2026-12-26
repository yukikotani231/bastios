/* compat-timeout: 240
 * mmap when memory is short: a shared mapping of a file takes its pages
 * from the page cache, and when no page is free the kernel gives cached
 * pages back first, as a page fault does and as Linux does, instead of
 * saying ENOMEM.
 */
#include "compat.h"
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/wait.h>

static long meminfo(const char *key) {
    FILE *f = fopen("/proc/meminfo", "r");
    char line[128];
    long v = -1;
    size_t n = strlen(key);
    while (f && fgets(line, sizeof line, f))
        if (strncmp(line, key, n) == 0) v = atol(line + n);
    if (f) fclose(f);
    return v;
}

int main(void) {
    setup();
    /* On the disk: /tmp's files do not go through the page cache. */
    const char *big = "/disk/t_mmapmem.big";
    static char buf[1 << 16];
    memset(buf, 'b', sizeof buf);
    int fd = open(big, O_RDWR | O_CREAT | O_TRUNC, 0600);
    int ok = fd >= 0;
    for (int i = 0; ok && i < 192; i++) ok = write(fd, buf, sizeof buf) == sizeof buf;   /* 12 MiB */
    close(fd);
    EXPECT("a 12 MiB file", ok);
    if (begin("a shared mapping of a file gets its pages while the cache holds the free memory")) {
        int pfd[2];
        pipe(pfd);
        pid_t c = fork();
        if (c == 0) {
            /* All free memory but 8 MiB, taken now. */
            long kb = meminfo("MemFree:");
            long want = (kb - 8192) * 1024L;
            char *a = want > 0 ? mmap(0, want, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_POPULATE, -1, 0) : MAP_FAILED;
            /* The first 8 MiB of the big file mapped shared 16 KiB at a
             * time, read and unmapped: its pages stay in the page cache,
             * which takes the memory left, until at most two pages are
             * free. (A read(2) does not keep its pages.)
             * Then a mapping of the next 4 MiB needs pages that only the
             * cache can give back. */
            int bfd = open(big, O_RDONLY);
            for (long o = 0; o < 8L << 20 && meminfo("MemFree:") > 8; o += 1 << 14) {
                volatile char *p = mmap(0, 1 << 14, PROT_READ, MAP_SHARED, bfd, o);
                if (p == MAP_FAILED) break;
                for (long i = 0; i < 1 << 14; i += 4096) (void)p[i];
                munmap((void *)p, 1 << 14);
            }
            long fkb = meminfo("MemFree:"), ckb = meminfo("Cached:");
            volatile char *p = mmap(0, 4 << 20, PROT_READ, MAP_SHARED, bfd, 8L << 20);
            int fe = p == MAP_FAILED ? errno : 0;
            int good = p != MAP_FAILED;
            for (long i = 0; good && i < 4 << 20; i += 4096) good = p[i] == 'b';
            close(bfd);
            char r[128];
            snprintf(r, sizeof r, "%d %d %d %ld %ld", a != MAP_FAILED, good, fe, fkb, ckb);
            write(pfd[1], r, strlen(r) + 1);
            _exit(0);
        }
        close(pfd[1]);
        char r[128] = {0};
        read(pfd[0], r, sizeof r - 1);
        int st = 0;
        waitpid(c, &st, 0);
        int filled = 0, good = 0, fe = 0;
        long fkb = 0, ckb = 0;
        sscanf(r, "%d %d %d %ld %ld", &filled, &good, &fe, &fkb, &ckb);
        if (WIFEXITED(st) && WEXITSTATUS(st) == 0 && filled && good) pass();
        else fail("status %#x, memory taken %d, a 4 MiB mapping with %ld kB free and %ld kB cached: errno %d",
                  st, filled, fkb, ckb, fe);
    }
    unlink(big);
    return done();
}
