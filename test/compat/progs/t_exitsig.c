/* Exit signals: clone's low byte is the signal its caller gets when the
 * child ends. It is for that caller alone: a child made for another parent
 * (CLONE_PARENT), a new program (execve in the child or in the parent) and a
 * new parent (the old one ended) get SIGCHLD, or a program could end a
 * process it may not signal. The last three run a part of themselves. */
#include "compat.h"
#include <errno.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

/* f in a child ends with 0. */
#define CODE(name, f) do { \
    if (begin(name)) { \
        int code_ = run(f); \
        if (code_ == 0) pass(); else fail("wait status 0x%x", code_); \
    } \
} while (0)

static volatile int usr, chld;
static void on_usr(int s) { (void)s; usr++; }
static void on_chld(int s) { (void)s; chld++; }

static pid_t clone_raw(unsigned long flags) { return syscall(SYS_clone, flags, 0, 0, 0, 0); }

/* f in a child: its wait status. */
static int run(void (*f)(void)) {
    fflush(stdout);
    pid_t c = fork();
    if (c == 0) { f(); _exit(97); }
    int st = -1;
    return waitpid(c, &st, 0) == c ? st : -1;
}

static void hear(void) {
    signal(SIGUSR1, on_usr);
    signal(SIGCHLD, on_chld);
}

/* Waits for every child, and returns how many there were. */
static int reap(void) {
    int n = 0;
    for (;;) {
        pid_t c = waitpid(-1, 0, __WALL);
        if (c > 0) n++;
        else if (errno != EINTR) return n;
    }
}

static void plain(void) {
    hear();
    pid_t c = clone_raw(SIGUSR1);
    if (c == 0) _exit(0);
    _exit(c > 0 && reap() == 1 && usr == 1 && chld == 0 ? 0 : 1);
}

static void sibling(void) {
    hear();
    pid_t c = fork();
    if (c == 0) {
        pid_t s = clone_raw(CLONE_PARENT | SIGUSR1);
        _exit(s >= 0 ? 0 : 3);
    }
    _exit(reap() == 2 && usr == 0 && chld > 0 ? 0 : 1);
}

static void child_exec(void) {
    hear();
    pid_t c = clone_raw(SIGUSR1);
    if (c == 0) { execl("/proc/self/exe", "t_exitsig", "nothing", (char *)0); _exit(3); }
    _exit(reap() == 1 && usr == 0 && chld == 1 ? 0 : 1);
}

/* The new program has SIGKILL's action, as every one does. */
static void parent_exec(void) {
    pid_t c = clone_raw(SIGKILL);
    if (c == 0) { usleep(300000); _exit(0); }
    execl("/proc/self/exe", "t_exitsig", "reap", (char *)0);
}

static void orphan(void) {
    if (prctl(PR_SET_CHILD_SUBREAPER, 1) != 0) _exit(2);
    pid_t c = fork();
    if (c == 0) {
        pid_t s = clone_raw(SIGKILL);
        if (s == 0) { usleep(300000); _exit(0); }
        _exit(0);
    }
    _exit(reap() == 2 ? 0 : 1);
}

static void init_sibling(void) {
    pid_t c = clone_raw(CLONE_NEWUSER | CLONE_NEWPID | SIGCHLD);
    if (c == 0) {
        pid_t s = clone_raw(CLONE_PARENT | SIGCHLD);
        if (s == 0) _exit(0);
        _exit(s == -1 && errno == EINVAL ? 0 : 1);
    }
    int st;
    _exit(waitpid(c, &st, 0) == c && st == 0 ? 0 : 1);
}

static void clone3_sibling(void) {
    unsigned long long a[8] = { CLONE_PARENT };       /* clone_args: flags, ..., exit_signal */
    a[4] = SIGUSR1;
    long r = syscall(435, a, sizeof a);
    if (r == 0) _exit(0);
    _exit(r == -1 && errno == EINVAL ? 0 : 1);
}

int main(int argc, char **argv) {
    setup();
    if (argc > 1 && !strcmp(argv[1], "nothing")) return 0;
    if (argc > 1 && !strcmp(argv[1], "reap")) return reap() == 1 ? 0 : 1;
    CODE("clone's caller gets the exit signal it chose", plain);
    CODE("the parent of a sibling (CLONE_PARENT) gets SIGCHLD", sibling);
    CODE("a child that runs a new program ends with SIGCHLD", child_exec);
    CODE("a parent that runs a new program gets SIGCHLD", parent_exec);
    CODE("a new parent gets SIGCHLD", orphan);
    CODE("a PID namespace's init makes no siblings", init_sibling);
    CODE("clone3 takes no exit signal for a sibling", clone3_sibling);
    return done();
}
