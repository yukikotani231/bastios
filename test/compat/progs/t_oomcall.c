/* A system call whose buffer has no page yet, when no page is free: the
 * call waits for the out-of-memory killer as a fault would, and goes on.
 * It used to answer EFAULT, which programs take for the end of the file or
 * for a bug of their own, so whoever filled the memory ended other users'
 * programs. (Not run on a real machine: it fills the memory.) */
#include "compat.h"
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/wait.h>

static int put(const char *path, const char *s) {
    int f = open(path, O_WRONLY);
    int r = f >= 0 && write(f, s, strlen(s)) == (ssize_t)strlen(s);
    close(f);
    return r;
}

static char own[4 * 4096];
static int held;

/* A child that holds all the memory there is, and is the first to go. It
 * takes the pages with MAP_POPULATE, which answers ENOMEM here when there
 * are none. The caller's own pages are its own again before that, and
 * the code both run next has run once, so that the call under test is the
 * first to look for one. */
static pid_t hog(void) {
    int p[2], go[2];
    volatile char low[8192];
    char c = 0;
    if (pipe(p) != 0 || pipe(go) != 0) return -1;
    pid_t h = fork();
    if (h == 0) {
        if (read(go[0], &c, 1) != 1) _exit(4);
        if (!put("/proc/self/oom_score_adj", "1000")) _exit(1);
        for (size_t step = 1 << 20; step >= 4096; step /= 16)
            while (mmap(0, step, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_POPULATE, -1, 0) != MAP_FAILED) ;
        if (write(p[1], "f", 1) != 1) _exit(3);
        for (;;) read(go[0], &c, 1);
    }
    for (int i = 0; i < 8192; i += 512) low[i] = 1;
    for (size_t i = 0; i < sizeof own; i += 512) ((volatile char *)own)[i] = 1;
    errno = 0;
    if (write(p[1], "w", 1) != 1 || read(p[0], own, 1) != 1 || syscall(SYS_getrandom, own, 16, 0) != 16) return -1;
    close(p[1]);
    if (write(go[1], "g", 1) != 1) return -1;
    ssize_t r = read(p[0], &c, 1);      /* nothing if it was killed first */
    held = go[1];                       /* the hog waits on it */
    if (r != 1) { waitpid(h, 0, 0); return -1; }
    return h;
}

static void end(pid_t h) {
    if (h > 0) { kill(h, SIGKILL); waitpid(h, 0, 0); close(held); }
}

int main(void) {
    setup();
    char *m = mmap(0, 1 << 20, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    int p[2];
    if (m == MAP_FAILED || pipe(p) != 0 || write(p[1], "hello", 5) != 5) return 1;
    if (begin("read into a page that was not written yet")) {
        pid_t h = hog();
        errno = 0;
        ssize_t r = h < 0 ? -2 : read(p[0], m + 4096, 5);
        int e = errno;
        end(h);
        if (r == 5 && !memcmp(m + 4096, "hello", 5)) pass(); else fail("read %d, errno %d", (int)r, e);
    }
    if (begin("getrandom into a page shared with a child")) {
        char *b = m + 65536;
        memset(b, 7, 4096);
        pid_t c = fork();
        if (c == 0) for (;;) pause();
        pid_t h = hog();
        errno = 0;
        long r = h < 0 ? -2 : syscall(SYS_getrandom, b, 16, 0);
        int e = errno;
        end(h);
        end(c);
        if (r == 16 && b[16] == 7) pass(); else fail("getrandom %ld, errno %d", r, e);
    }
    if (begin("a bad address is still EFAULT")) {
        pid_t h = hog();
        errno = 0;
        long r = h < 0 ? -2 : syscall(SYS_getrandom, 16ul, 16, 0);
        int e = errno;
        end(h);
        if (r == -1 && e == EFAULT) pass(); else fail("getrandom %ld, errno %d", r, e);
    }
    if (begin("so is a futex wait on one, which does not begin to wait")) {
        pid_t h = hog();
        errno = 0;
        long r = h < 0 ? -2 : syscall(SYS_futex, 16ul, 0, 0, 0, 0, 0);
        int e = errno;
        end(h);
        if (r == -1 && e == EFAULT) pass(); else fail("futex %ld, errno %d", r, e);
    }
    return done();
}
