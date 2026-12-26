/* compat-timeout: 240
 * mmap when memory is short: the pages a shared file mapping needs come
 * from the page cache, and when no page is free the kernel gives cached
 * pages back first, as Linux does, instead of saying ENOMEM.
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
    const char *big = "/disk/t_mmapmem.big", *small = "/disk/t_mmapmem.sh";   /* on the disk: the page cache holds their pages */
    static char buf[1 << 16];
    memset(buf, 'b', sizeof buf);
    int fd = open(big, O_RDWR | O_CREAT | O_TRUNC, 0600);
    int ok = fd >= 0;
    for (int i = 0; ok && i < 192; i++) ok = write(fd, buf, sizeof buf) == sizeof buf;   /* 12 MiB */
    close(fd);
    int sfd = open(small, O_RDWR | O_CREAT | O_TRUNC, 0600);
    EXPECT("a 12 MiB file and an empty one of 1 MiB", ok && sfd >= 0 && ftruncate(sfd, 1 << 20) == 0);
    if (begin("with memory full, a shared mapping of a file gets its pages")) {
        int pfd[2];
        pipe(pfd);
        pid_t c = fork();
        if (c == 0) {
            /* All free memory but 8 MiB, mapped now. */
            /* The big file's pages, cached when it was written, go first:
             * reading it must fill the free memory left. */
            int dc = open("/proc/sys/vm/drop_caches", O_WRONLY);
            if (dc >= 0) { write(dc, "1\n", 2); close(dc); }
            long kb = meminfo("MemFree:");
            long want = (kb - 8192) * 1024L;
            char *a = want > 0 ? mmap(0, want, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_POPULATE, -1, 0) : MAP_FAILED;
            /* Mapped shared, the big file is read into the page cache (a
             * read(2) does not keep its pages), a MiB at a time, until
             * no page is left: then only the cache could give some back. */
            int bfd = open(big, O_RDONLY);
            for (long o = 0; o < 12L << 20; o += 1 << 20) {
                volatile char *p = mmap(0, 1 << 20, PROT_READ, MAP_SHARED, bfd, o);
                if (p == MAP_FAILED) continue;
                for (long i = 0; i < 1 << 20; i += 4096) (void)p[i];
                munmap((void *)p, 1 << 20);
            }
            close(bfd);
            long left = meminfo("MemFree:"), cached = meminfo("Cached:");
            char *m = mmap(0, 1 << 20, PROT_READ | PROT_WRITE, MAP_SHARED, sfd, 0);   /* 256 pages: more than are free */
            int e = errno;
            char r[128];
            snprintf(r, sizeof r, "%d %d %ld %ld %ld", a != MAP_FAILED, m != MAP_FAILED ? 0 : e, kb, left, cached);
            write(pfd[1], r, strlen(r) + 1);
            if (m != MAP_FAILED) m[4096] = 'x';
            _exit(0);
        }
        close(pfd[1]);
        char r[128] = {0};
        read(pfd[0], r, sizeof r - 1);
        int st = 0;
        waitpid(c, &st, 0);
        int filled = 0, err = -1;
        long kb = 0, left = 0, cached = 0;
        sscanf(r, "%d %d %ld %ld %ld", &filled, &err, &kb, &left, &cached);
        if (WIFEXITED(st) && WEXITSTATUS(st) == 0 && filled && err == 0) pass();
        else fail("status %#x, memory taken %d, mmap errno %d (free %ld kB, then %ld kB, %ld kB cached)", st, filled, err, kb, left, cached);
    }
    char *m = mmap(0, 1 << 20, PROT_READ, MAP_SHARED, sfd, 0);
    EXPECT("the child's write is in the file", m != MAP_FAILED && m[4096] == 'x');
    close(sfd);
    unlink(big);
    unlink(small);
    return done();
}
