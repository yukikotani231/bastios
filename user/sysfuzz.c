/*
 * A system call fuzzer. It makes random calls through both of the kernel's
 * entry points, the Linux ABI (`syscall`) and the native one (`int $0x80`),
 * with hostile arguments: kernel and non-canonical addresses, pointers at
 * the edges of the user window and of mapped pages, huge and negative
 * lengths, bad descriptors, and paths that run off a page. The kernel must
 * answer every call without faulting, hanging or losing a page;
 * test/fuzz_test.sh checks that from the outside.
 *
 * usage: sysfuzz SEED [CALLS] [v]     (v prints every call before making it)
 *        sysfuzz e SEED [RUNS] [v]    (hostile executables; see elf_fuzz)
 *        sysfuzz o SEED [RUNS] [v]    (messages and objects; see obj_fuzz)
 *
 * The same seed makes the same calls, so a failure can be replayed. Calls
 * that would end the run or wait for something that never comes are left
 * out or tamed (see `tame`): exit, execve (made in a child), signals to other
 * processes, waits (given a zero timeout or a nonblocking flag), a
 * read with nothing to read. Those are not where the kernel is weak, and a
 * run that stops early tests nothing.
 *
 * Freestanding (no libc): it talks to the kernel only through the two
 * instructions, so nothing between it and the kernel tidies the arguments.
 */
typedef unsigned long u64;
typedef long i64;

#define USER_BASE 0ul
#define USER_SIZE (1ul << 39)

static u64 lx(u64 n, u64 a, u64 b, u64 c, u64 d, u64 e, u64 f) {
    register u64 r10 __asm__("r10") = d;
    register u64 r8 __asm__("r8") = e;
    register u64 r9 __asm__("r9") = f;
    u64 r;
    __asm__ volatile("syscall" : "=a"(r) : "a"(n), "D"(a), "S"(b), "d"(c), "r"(r10), "r"(r8), "r"(r9)
                     : "rcx", "r11", "memory");
    return r;
}

/* fork, vfork and clone: the child must leave at once, without touching the
 * stack it may share with its parent (vfork, CLONE_VM), so it exits inside
 * the asm. With `exit`, not `exit_group`: a child made with CLONE_THREAD
 * would otherwise end the fuzzer too, part way through a line, and the run
 * would test nothing more (t_thread in test/compat checks exit_group from
 * a thread). */
static u64 lx_fork(u64 n, u64 a, u64 b, u64 c, u64 d, u64 e) {
    register u64 r10 __asm__("r10") = d;
    register u64 r8 __asm__("r8") = e;
    u64 r;
    __asm__ volatile("syscall\n\t"
                     "test %%rax, %%rax\n\t"
                     "jnz 1f\n\t"
                     "mov $60, %%eax\n\t"
                     "xor %%edi, %%edi\n\t"
                     "syscall\n\t"
                     "ud2\n"
                     "1:"
                     : "=a"(r) : "a"(n), "D"(a), "S"(b), "d"(c), "r"(r10), "r"(r8)
                     : "rcx", "r11", "memory");
    return r;
}

/* execve and execveat, in a child: fork, and the child makes call n with
 * the arguments (kept in registers the fork leaves alone) and exits if it
 * returns. Returns the child's pid, which the parent reaps. */
static u64 lx_fork_then(u64 n, u64 a, u64 b, u64 c, u64 d, u64 e) {
    register u64 r12 __asm__("r12") = a;
    register u64 r13 __asm__("r13") = b;
    register u64 r14 __asm__("r14") = c;
    register u64 r15 __asm__("r15") = d;
    register u64 rbx __asm__("rbx") = e;
    u64 r;
    __asm__ volatile("mov $57, %%eax\n\t"
                     "syscall\n\t"
                     "test %%rax, %%rax\n\t"
                     "jnz 1f\n\t"
                     "mov %[n], %%rax\n\t"
                     "mov %%r12, %%rdi\n\t"
                     "mov %%r13, %%rsi\n\t"
                     "mov %%r14, %%rdx\n\t"
                     "mov %%r15, %%r10\n\t"
                     "mov %%rbx, %%r8\n\t"
                     "syscall\n\t"
                     "mov $231, %%eax\n\t"
                     "xor %%edi, %%edi\n\t"
                     "syscall\n\t"
                     "ud2\n"
                     "1:"
                     : "=&a"(r) : [n] "r"(n), "r"(r12), "r"(r13), "r"(r14), "r"(r15), "r"(rbx)
                     : "rcx", "r11", "rdi", "rsi", "rdx", "r10", "r8", "memory");
    return r;
}

static u64 native(u64 n, u64 a, u64 b, u64 c) {
    u64 r;
    __asm__ volatile("int $0x80" : "=a"(r) : "a"(n), "D"(a), "S"(b), "d"(c) : "memory");
    return r;
}

static u64 slen(const char *s) { u64 n = 0; while (s[n]) n++; return n; }
/* Through the native console call, which no file descriptor the fuzzing
 * closes or redirects can affect; or, once a call has put the fuzzer in a
 * namespace, where the native calls are closed to it, through a copy of the
 * console's descriptor out of the calls' reach. */
#define SAY_FD 900
static void say(const char *s) {
    if (native(1, (u64)s, slen(s), 0) == ~0ul) lx(1, SAY_FD, (u64)s, slen(s), 0, 0, 0);
}
static void say_hex(u64 v) {
    char d[19];
    d[0] = '0'; d[1] = 'x';
    for (int i = 0; i < 16; i++) d[2 + i] = "0123456789abcdef"[(v >> (60 - 4 * i)) & 15];
    d[18] = 0;
    say(d);
}
static void say_num(u64 v) {
    char d[21]; int n = 20;
    d[n] = 0;
    do { d[--n] = (char)('0' + v % 10); v /= 10; } while (v);
    say(d + n);
}

static u64 rng;
static u64 next(void) {
    rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17;
    return rng;
}
static u64 pick(u64 n) { return n ? next() % n : 0; }


/* Strings the kernel may take as paths or program names. Some are real
 * files, so the calls reach deep into the file systems. */
static const char *paths[] = {
    "/motd", "/about", "/elfdemo", "/", ".", "..", "", "/bin", "/bin/cat", "fz", "fz/a",
    "/fz", "disk", "disk/f", "/nothere", "//", "/./motd", "../../..", "true", "hello",
    "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa",
    "/dev/ptmx", "/dev/pts/0", "/dev/pts/1", "/dev/tty", "/dev/null", "/dev/zero", "/dev/loop0",
    "/dev/loop-control", "/proc/self/stat", "/proc/self/fd", "/etc/passwd",
};
#define NPATHS (sizeof paths / sizeof paths[0])

/* What execve may run: programs that end at once whatever their arguments
 * (one never waits for input, which would stall the run), a script with
 * an interpreter line (written at start), and paths that are no program. */
static const char *progs[] = {
    "/bin/mhello", "/bin/true", "/fzscript", "/fzscript2", "/motd", "/", "/nothere", "", "/bin",
};
#define NPROGS (sizeof progs / sizeof progs[0])

static u64 stack_lo, stack_hi;      /* around the stack the fuzzer runs on */
extern char __ehdr_start[], _end[];

static int overlaps(u64 a, u64 n, u64 lo, u64 hi) { return a < hi && (n > ~0ul - a || a + n > lo); }

/* Would a call on [a, a + n) touch the fuzzer's own code, data or stack? */
static int hits_self(u64 a, u64 n) {
    return overlaps(a, n, (u64)__ehdr_start & ~0xFFFul, ((u64)_end + 0xFFF) & ~0xFFFul)
        || overlaps(a, n, stack_lo, stack_hi);
}

static u64 any_pointer(void);

/* Four pages of scratch: the one buffer the fuzzer hands out as a valid
 * pointer. It is zeroed before every call, so a structure the kernel reads
 * from it (a sigaction, a timespec) is all zeros, apart from the path
 * strings `path` copies into its third page. It is mapped on its own with
 * nothing after it, so a length that runs past it ends at an unmapped page
 * rather than in the fuzzer's variables. */
#define BUF_SIZE (4 * 4096ul)
#define BUF_AT (USER_BASE + (32ul << 20))
static char *const buf = (char *)BUF_AT;
static u64 slots;

/* The same, for calls that unmap, move or protect memory: buf stays too. */
static int hits_mine(u64 a, u64 n) { return hits_self(a, n) || overlaps(a, n, BUF_AT, BUF_AT + BUF_SIZE); }

/* A copy of path string s in the third page of buf, which is zeroed before
 * each call's arguments are chosen. */
static u64 path(const char *s) {
    char *d = buf + 2 * 4096 + 512 * (slots++ % 8);
    u64 i = 0;
    for (; s[i] && i < 511; i++) d[i] = s[i];
    d[i] = 0;
    return (u64)d;
}

/* A pointer the kernel may write through. Never into the fuzzer's own
 * code, data or stack except `buf`: a kernel that writes where it was told
 * to is right, and a fuzzer that wrecks itself tests nothing more. */
static u64 pointer(void) {
    u64 p = any_pointer();
    if (hits_self(p, 1)) return (u64)buf;
    return p;
}

static u64 any_pointer(void) {
    switch (pick(16)) {
    case 0: return 0;
    case 1: return 1 + pick(4096);
    case 2: return 0x100000 + pick(0x400000);                  /* the kernel image */
    case 3: return 0xFEE00000;                                 /* the local APIC */
    case 4: return 0x1000 + pick(8) - 4;                       /* around the first page */
    case 5: return USER_BASE + USER_SIZE - pick(16);           /* its last bytes */
    case 6: return USER_BASE + USER_SIZE + pick(4096);         /* just past it */
    case 7: return 0x0000800000000000ul - pick(16);            /* the end of canonical */
    case 8: return 0xFFFF800000000000ul + (pick(4) << 12);     /* the kernel half */
    case 9: return ~0ul - pick(16);
    case 10: return (u64)buf + 4 * 4096 - 1 - pick(8);         /* runs off the end of buf */
    case 11: return (u64)buf + pick(4 * 4096);
    case 12: return path(paths[pick(NPATHS)]);
    case 13: return USER_BASE + pick(USER_SIZE);               /* anywhere in the window */
    case 14: return USER_BASE + (pick(USER_SIZE) & ~0xFFFul);  /* some page in the window */
    default: return (u64)buf;
    }
}

static u64 length(void) {
    static const u64 l[] = { 0, 1, 2, 7, 8, 64, 4095, 4096, 4097, 1 << 16, 1 << 20,
                             64ul << 20, 1ul << 31, 1ul << 32, 1ul << 63, ~0ul };
    return pick(3) == 0 ? pick(256) : l[pick(sizeof l / sizeof l[0])];
}

static u64 number(void) {
    static const u64 v[] = { 0, 1, 2, 3, 4, 0x7FFFFFFF, 0x80000000, 0xFFFFFFFF, 1ul << 32,
                             1ul << 63, ~0ul, ~0ul - 1, 0x100, 0x800, 0x80000, 0x10 };
    return pick(2) ? pick(64) : v[pick(sizeof v / sizeof v[0])];
}

static u64 fd(void) {
    static const u64 v[] = { ~0ul, 100, 1ul << 31, 1ul << 32, 0xFFFFFF9C /* AT_FDCWD */ };
    return pick(5) ? pick(12) : v[pick(sizeof v / sizeof v[0])];
}

static u64 arg(void) {
    switch (pick(4)) {
    case 0: return pointer();
    case 1: return length();
    case 2: return fd();
    default: return number();
    }
}

/* The Linux calls BastiOS implements (most of the fuzzing goes here), and
 * the rest of the table now and then. test/sysfuzz_calls.sh checks that
 * every call the kernel dispatches is here or in this list of calls that
 * `tame` leaves out (446, landlock_restrict_self, would confine the fuzzer itself):
 *
 * left out: 15 34 42 60 130 153 169 231 436 446
 */
static const unsigned short linux_calls[] = {
    0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25,
    26, 27, 28, 29, 30, 31, 32, 33, 35, 36, 37, 38, 39, 40, 41, 43, 44, 45, 46, 47, 48, 49, 50,
    51, 52, 53, 54, 55, 56, 57, 58, 59, 61, 62, 63, 64, 65, 66, 67, 68, 69, 70, 71, 72, 73, 74,
    75, 76, 77, 78, 79, 80, 81, 82, 83, 84, 85, 86, 87, 88, 89, 90, 91, 92, 93, 94, 95, 96, 97,
    98, 99, 100, 101, 102, 103, 104, 105, 106, 107, 108, 109, 110, 111, 112, 113, 114, 115, 116, 117,
    118, 119, 120, 121, 122, 123, 124, 125, 126, 127, 128, 129, 131, 132, 133, 135, 136, 137,
    138, 139, 140, 141, 142, 143, 144, 145, 146, 148, 149, 150, 151, 152, 155, 157, 158, 159, 160,
    161, 162, 164, 165, 166, 167, 168, 170, 171, 186, 187, 200, 201, 202, 203, 204, 206, 207, 209, 210, 213, 217, 218,
    220, 221, 222, 223, 224, 226, 227, 228, 229, 230, 232, 233, 234, 235, 237, 238, 239, 240, 241, 242, 243,
    244, 245, 247, 248, 249, 250, 251, 252, 253, 254, 255, 256, 257, 258, 259, 260, 261, 262, 263, 264, 265, 266, 267, 268,
    269, 270, 271, 272, 273, 274, 275, 276, 277, 278, 279, 280, 281, 282, 283, 284, 285, 286, 287,
    288, 289, 290, 291, 292, 293, 294, 295, 296, 297, 298, 299, 300, 301, 302, 303, 304, 305, 306, 307, 308, 309, 310, 311, 312,
    314, 315, 316, 317, 318, 319, 321, 322, 324, 325, 326, 327, 328, 329, 330, 331, 332, 334, 424, 425, 426, 427, 428, 429, 430, 431, 432, 433, 434, 435, 437, 438,
    439, 440, 441, 442, 457, 458, 444, 445, 447, 448, 449, 451, 452, 20819,
};
#define NLINUX (sizeof linux_calls / sizeof linux_calls[0])


/* ioctl requests the kernel implements: terminals and pseudo-terminals,
 * descriptors, loop devices. Left out: those that wait for output to drain
 * (TCSETSW, TCSETSF, TCSBRK, TCSBRKP, TIOCSBRK, TCSETAW, TCSETAF). */
static const u64 ioctls[] = {
    0x5401, 0x5402, 0x5405, 0x5406, 0x540A, 0x540B, 0x540E, 0x540F, 0x5410, 0x5411,
    0x5412, 0x5413, 0x5414, 0x5415, 0x541B, 0x541C, 0x541D, 0x5420, 0x5421, 0x5422,
    0x5424, 0x5429, 0x5432, 0x5441, 0x5450, 0x5451, 0x80045430, 0x40045431, 0x80045432,
    0x80045439, 0x40045436, 0x80045438, 0x5437, 0x4C00, 0x4C01, 0x4C02, 0x4C03, 0x4C04,
    0x4C05, 0x4C06, 0x4C07, 0x4C08, 0x4C09, 0x4C0A, 0x4C80, 0x4C81, 0x4C82, 0x8008127A,
};
#define NIOCTLS (sizeof ioctls / sizeof ioctls[0])

/* The console the fuzzer shares with the shell that runs it: what a call
 * changes on it (its termios, its foreground group, its O_NONBLOCK, input
 * pushed into it) changes for the shell too, and a shell that reads EOF
 * or stops ends the test for the wrong reason. Known by fstat: up to three
 * (st_dev, st_ino, st_rdev) triples, from fd 0, /dev/console and /dev/tty. */
static u64 cons[3][3];
static int ncons;

static void note_console(u64 fd_or_path, int is_path) {
    u64 st[18];
    u64 r = is_path ? lx(4, fd_or_path, (u64)st, 0, 0, 0, 0) : lx(5, fd_or_path, (u64)st, 0, 0, 0, 0);
    if (r != 0 || ncons == 3) return;
    cons[ncons][0] = st[0]; cons[ncons][1] = st[1]; cons[ncons][2] = st[5];
    ncons++;
}

static int is_console(u64 f) {
    u64 st[18];
    if (lx(5, f, (u64)st, 0, 0, 0, 0) != 0) return 0;
    for (int i = 0; i < ncons; i++)
        if (st[0] == cons[i][0] && st[1] == cons[i][1] && st[5] == cons[i][2]) return 1;
    return 0;
}

/* poll(fd, events) with no timeout: whether a call on fd would go ahead
 * rather than wait. A bad descriptor goes ahead (it fails at once). */
static int ready(u64 f, short events) {
    struct { int fd; short events, revents; } p = { (int)f, events, 0 };
    i64 r = (i64)lx(7, (u64)&p, 1, 0, 0, 0, 0);
    return r != 0;
}

/* Turns a call that would end the run or wait forever into one that does
 * not, or rules it out (returns 0). */
static int tame(u64 n, u64 *a) {
    switch (n) {
    case 59: case 322: {                              /* execve(at), in a child: a program */
        u64 *v = (u64 *)(buf + 4096 + 256);           /* that ends at once; argv and envp */
        u64 p = path(progs[pick(NPROGS)]);            /* real, or a quarter of the time hostile */
        v[0] = p; v[1] = path("x=y"); v[2] = 0;
        if (n == 59) { a[0] = p; if (pick(4)) a[1] = (u64)v; if (pick(4)) a[2] = (u64)(v + 1); }
        else { a[1] = p; if (pick(4)) a[2] = (u64)v; if (pick(4)) a[3] = (u64)(v + 1); }
        return 1;
    }
    case 60: case 231: case 169:                      /* exit, exit_group, reboot */
    case 34: case 130:                                /* pause, rt_sigsuspend */
    case 15:                                          /* rt_sigreturn: registers from the stack */
    case 42:                                          /* connect: TCP waits for a SYN reply */
    case 37:                                          /* alarm: SIGALRM would end the run */
    case 153:                                         /* vhangup: would hang up the shell */
    case 155:                                         /* pivot_root: would move the shell's root */
        return 0;
    case 202:                                         /* futex: the ops that cannot wait for */
        switch (a[1] & 127) {                         /* ever, and a zero timeout (in buf) */
        case 0: case 9: a[3] = (u64)buf; return 1;    /* WAIT, WAIT_BITSET */
        case 1: case 3: case 4: case 5: case 10: return 1;   /* WAKE, REQUEUE, CMP_REQUEUE, WAKE_OP, WAKE_BITSET */
        }
        return 0;
    case 128:                                         /* rt_sigtimedwait: zero timeout */
        a[2] = (u64)buf; return 1;
    case 434:                                         /* pidfd_open: ourselves only, so */
        a[0] = lx(39, 0, 0, 0, 0, 0, 0); return 1;    /* pidfd_send_signal can reach no one else */
    case 424:                                         /* pidfd_send_signal: signal 0 */
        a[1] = 0; return 1;
    case 310: case 311:                               /* process_vm_readv/writev: ourselves, */
        a[0] = lx(39, 0, 0, 0, 0, 0, 0);              /* and no remote iovecs (zeros in buf), */
        a[3] = (u64)buf; return 1;                    /* so the fuzzer writes nothing of its own */
    case 101:                                         /* ptrace: not TRACEME (the shell would trace us), */
        if ((a[0] & 0xFFFFFFFF) == 0) return 0;       /* and ourselves only, which no one else is stopped by */
        a[1] = lx(39, 0, 0, 0, 0, 0, 0); return 1;
    case 129:                                         /* rt_sigqueueinfo: ourselves, signal 0 */
        a[0] = lx(39, 0, 0, 0, 0, 0, 0); a[1] = 0; return 1;
    case 317:                                         /* seccomp: never a filter or strict mode, which would */
        a[0] &= 3;                                    /* bind the fuzzer itself; an unknown flag makes a */
        if (a[0] != 2) a[1] |= 0x100;                 /* load fail with EINVAL after its other checks */
        return 1;
    case 157:                                         /* prctl: PR_SET_SECCOMP would bind the fuzzer too */
        if ((a[0] & 0xFFFFFFFF) == 22) a[0] = 21;
        return 1;
    case 38:                                          /* setitimer: only disarm */
        a[1] = (u64)buf; return 1;
    case 223:                                         /* timer_settime: only disarm */
        a[2] = (u64)buf; return 1;
    case 23:                                          /* select: zero timeout */
        a[4] = (u64)buf; return 1;
    case 270:                                         /* pselect6 */
        a[4] = (u64)buf; return 1;
    case 232: case 281:                               /* epoll_wait, epoll_pwait: no waiting */
        a[3] = 0; return 1;
    case 441:                                         /* epoll_pwait2 */
        a[3] = (u64)buf; return 1;
    case 242: case 243:                               /* mq_timedsend, mq_timedreceive: */
        a[4] = (u64)buf; return 1;                    /* a deadline long past */
    case 244:                                         /* mq_notify: never a signal */
        a[1] = 0; return 1;
    case 299:                                         /* recvmmsg: MSG_DONTWAIT, zero */
        a[3] |= 0x40; a[4] = (u64)buf;                /* timeout, and only if ready */
        return ready(a[0], 1);
    case 307:                                         /* sendmmsg */
        return ready(a[0], 4);
    case 247:                                         /* waitid: WNOHANG */
        a[3] |= 1; return 1;
    case 65: case 220: {                              /* semop, semtimedop: one op, */
        short *op = (short *)(buf + 4096);            /* IPC_NOWAIT, zero timeout */
        op[0] = (short)pick(4); op[1] = (short)(pick(5) - 2); op[2] = 04000;
        a[1] = (u64)op; a[2] = 1; a[3] = (u64)buf;
        return 1;
    }
    case 69:                                          /* msgsnd: IPC_NOWAIT */
        a[3] |= 04000; return 1;
    case 70:                                          /* msgrcv */
        a[4] |= 04000; return 1;
    case 73:                                          /* flock: LOCK_NB */
        a[1] |= 4; return 1;
    case 275:                                         /* splice: SPLICE_F_NONBLOCK, and */
        a[5] |= 2;                                    /* both ends ready (a pipe end may */
        return ready(a[0], 1) && ready(a[2], 4);      /* ignore the flag) */
    case 276:                                         /* tee */
        a[3] |= 2; return ready(a[0], 1) && ready(a[1], 4);
    case 278:                                         /* vmsplice */
        a[3] |= 2; return ready(a[0], 5);
    case 40: case 326:                                /* sendfile, copy_file_range */
        return ready(n == 40 ? a[1] : a[0], 1) && ready(n == 40 ? a[0] : a[2], 4);
    case 30:                                          /* shmat: never over ourselves (an */
        if (a[1] && hits_mine(a[1] & ~0xFFFul, 64ul << 20)) a[1] = 0;   /* address replaces */
        return 1;                                     /* what is mapped there) */
    case 435:                                         /* clone3: flags from buf, all zero */
        a[0] = (u64)buf; return 1;
    case 62: case 200:                                /* kill, tkill: only ourselves, signal 0 */
        a[0] = lx(39, 0, 0, 0, 0, 0, 0); a[1] = 0; return 1;
    case 234:                                         /* tgkill */
        a[0] = a[1] = lx(39, 0, 0, 0, 0, 0, 0); a[2] = 0; return 1;
    case 13:                                          /* rt_sigaction: never a handler */
        if (a[0] == 13 || a[0] == 17) return 0;       /* keep SIGPIPE ignored, SIGCHLD default */
        if (a[1] != 0) { a[1] = (u64)buf; *(u64 *)buf = 1; }   /* SIG_IGN, as at the start */
        return 1;
    case 35:                                          /* nanosleep: zero time */
        a[0] = (u64)buf; return 1;
    case 230:                                         /* clock_nanosleep */
        a[1] = 0; a[2] = (u64)buf; return 1;
    case 7:                                           /* poll: no waiting */
        a[2] = 0; return 1;
    case 271:                                         /* ppoll */
        a[2] = (u64)buf; return 1;
    case 61:                                          /* wait4: WNOHANG */
        a[2] |= 1; return 1;
    case 0: case 17: case 19: case 43: case 45: case 47: case 288: case 295: case 327:   /* read-like: only if ready */
        return ready(a[0], 1);
    case 1: case 18: case 20: case 44: case 46: case 296: case 328:   /* write-like */
        if (a[0] <= 2 && a[2] > 256) a[2] = 256;      /* keep the console readable */
        return ready(a[0], 4);
    case 9:                                           /* mmap: never over ourselves */
        if ((a[3] & 0x100010) && hits_mine(a[0], a[1])) return 0;
        return 1;
    case 11: case 10: case 28: case 149: case 150: case 325: case 329:   /* munmap, (pkey_)mprotect, madvise, mlock(2) */
        return !hits_mine(a[0], a[1]);
    case 25:                                          /* mremap */
        return !hits_mine(a[0], a[1]) && !((a[3] & 2) && hits_mine(a[4], a[2]));
    case 158:                                         /* arch_prctl: the fuzzer has no TLS */
        return 1;
    case 16:                                          /* ioctl: half the time a request the */
        if (pick(2)) a[1] = ioctls[pick(NIOCTLS)];    /* kernel knows; on the console only */
        if (is_console(a[0]))                         /* the ones that change nothing */
            switch (a[1]) {
            case 0x5401: case 0x5413: case 0x540F: case 0x5429: case 0x541B: return 1;
            default: return 0;
            }
        return 1;
    case 72:                                          /* fcntl: F_SETFL not on the console */
        return !((a[1] & 0xFFFFFFFF) == 4 && is_console(a[0]));
    }
    return 1;
}

/* Native calls: SYS_EXIT, SYS_READ (waits for a key), SYS_WAIT (waits for a
 * child), SYS_POWEROFF and SYS_KILL of another process are left out. */
static int tame_native(u64 n, u64 *a) {
    switch (n) {
    case 0: case 2: case 10: case 25: return 0;     /* exit, read, power off, reboot */
    case 4: a[0] = 1000 + pick(1000); return 1;       /* wait: no such child */
    case 9: a[0] = pick(2) ? 0 : 1000 + pick(1000); return 1;
    case 3:                                           /* spawn: only "true" or "hello" */
        a[0] = path(paths[18 + pick(2)]); a[1] = slen((const char *)a[0]);
        return 1;
    }
    return 1;
}

/*
 * Hostile executables. Each run takes one of three real ELF programs built
 * into the fuzzer (fixed-address, PIE, and dynamically linked, which names
 * an interpreter),
 * damages its headers, writes it to /fzelfSEED and has a child execve it.
 * The damage aims at what the loader checks: the file header's type, entry,
 * program header offset, count and size; each program header's type,
 * offset, address and sizes, with values at the edges of the user window
 * and of the file, and past 2^63; the interpreter's path (another program,
 * the file itself, a missing one, an unterminated one); and the file's
 * length. A child whose image the kernel accepts runs whatever it was
 * given, so it is killed if it has not ended within about 200 ms. The
 * kernel must refuse or run each one without faulting or losing a page.
 */
#define IMG_MAX (256 * 1024ul)
static unsigned char bad[IMG_MAX];
static const char *elf_sources[] = { "elfexec", "elfpie", "mdyn" };
#define NSOURCES (sizeof elf_sources / sizeof elf_sources[0])
#define IMAGE(n) __asm__(".section .rodata\n.balign 8\n" #n "_start: .incbin \"build/user/" #n ".elf\"\n" #n "_end:\n.previous")
IMAGE(elfexec);
IMAGE(elfpie);
IMAGE(mdyn);
extern const unsigned char elfexec_start[], elfexec_end[], elfpie_start[], elfpie_end[], mdyn_start[], mdyn_end[];

static u64 get(const unsigned char *p, int n) { u64 v = 0; for (int i = n - 1; i >= 0; i--) v = v << 8 | p[i]; return v; }
static void put(unsigned char *p, int n, u64 v) { for (int i = 0; i < n; i++) p[i] = (unsigned char)(v >> (8 * i)); }

/* A value for a field that held `was`, in a file of `size` bytes. */
static u64 hostile(u64 was, u64 size) {
    static const u64 v[] = { 0, 1, 0xFFF, 0x1000, 0x1001, 0x400000, USER_BASE - 0x1000, USER_BASE,
                             USER_BASE + USER_SIZE - 0x1000, USER_BASE + USER_SIZE, USER_SIZE, USER_SIZE + 1,
                             1ul << 32, 1ul << 63, ~0ul, ~0ul - 0xFFF };
    switch (pick(6)) {
    case 0: return v[pick(sizeof v / sizeof v[0])];
    case 1: return was + pick(64) - 32;
    case 2: return was ^ (1ul << pick(64));
    case 3: return size - pick(64);
    case 4: return was * (2 + pick(4));
    default: return pick(size + 1);
    }
}

static void damage(u64 n, u64 *size, u64 self) {
    u64 phoff = get(bad + 32, 8), phnum = get(bad + 56, 2);
    switch (pick(8)) {
    case 0: {                                          /* a file header field */
        static const unsigned char at[] = { 16, 24, 32, 54, 56, 4, 5, 18 };
        static const unsigned char w[] = { 2, 8, 8, 2, 2, 1, 1, 2 };
        u64 k = pick(sizeof at);
        put(bad + at[k], w[k], hostile(get(bad + at[k], w[k]), n));
        break;
    }
    case 1: case 2: case 3: case 4: {                 /* a program header field */
        if (phnum == 0 || phoff >= n) break;
        u64 h = phoff + 56 * pick(phnum);
        static const unsigned char at[] = { 0, 8, 16, 32, 40, 4 };
        static const unsigned char w[] = { 4, 8, 8, 8, 8, 4 };
        u64 k = pick(sizeof at);
        if (h + at[k] + w[k] > n) break;
        u64 val = k == 0 && pick(2) ? (pick(2) ? 1 : 3) : hostile(get(bad + h + at[k], w[k]), n);
        put(bad + h + at[k], w[k], val);
        break;
    }
    case 5: {                                          /* the interpreter's path */
        for (u64 i = 0; i < phnum && phoff + 56 * i + 56 <= n; i++) {
            unsigned char *h = bad + phoff + 56 * i;
            if (get(h, 4) != 3) continue;
            u64 at = get(h + 8, 8), len = get(h + 32, 8);
            if (at >= n || len > n - at || len == 0) break;
            static const char *to[] = { "/bin/elfpie", "/bin/mdyn", "/bin/elfexec", "/nothere", "", "/bin" };
            const char *t = pick(4) ? to[pick(sizeof to / sizeof to[0])] : 0;
            char me[16] = "/fzelf";
            u64 m = 6;
            { char d[8]; int k = 0; u64 x = self; do { d[k++] = (char)('0' + x % 10); x /= 10; } while (x); while (k) me[m++] = d[--k]; me[m] = 0; }
            if (!t) t = me;
            u64 l = slen(t);
            if (l + 1 <= len) {
                for (u64 j = 0; j < len; j++) bad[at + j] = j < l ? (unsigned char)t[j] : 0;
                if (pick(4) == 0) put(h + 32, 8, l + 1);
            } else {
                for (u64 j = 0; j < len; j++) bad[at + j] = 'x';   /* no NUL */
            }
            break;
        }
        break;
    }
    case 6:                                            /* cut the file short */
        *size = pick(n + 1);
        break;
    default:                                           /* some bytes anywhere in the headers */
        for (u64 k = 1 + pick(8); k; k--) bad[pick(phoff + 56 * phnum < n ? phoff + 56 * phnum : n)] = (unsigned char)next();
    }
}

static int elf_fuzz(u64 seed, u64 runs, u64 verbose) {
    const unsigned char *copy[NSOURCES] = { elfexec_start, elfpie_start, mdyn_start };
    u64 size[NSOURCES] = { (u64)(elfexec_end - elfexec_start), (u64)(elfpie_end - elfpie_start), (u64)(mdyn_end - mdyn_start) };
    for (u64 s = 0; s < NSOURCES; s++)
        if (size[s] < 64 || size[s] > IMG_MAX) { say("sysfuzz: bad built-in image\n"); return 2; }
    char me[16] = "/fzelf";
    { u64 m = 6; char d[8]; int k = 0; u64 x = seed; do { d[k++] = (char)('0' + x % 10); x /= 10; } while (x); while (k) me[m++] = d[--k]; me[m] = 0; }
    u64 refused = 0, ran = 0, killed = 0;
    say("sysfuzz: elf seed "); say_num(seed); say("\n");
    for (u64 r = 0; r < runs; r++) {
        u64 s = pick(NSOURCES), n = size[s], len = n;
        for (u64 i = 0; i < n; i++) bad[i] = copy[s][i];
        for (u64 k = 1 + pick(4); k; k--) damage(n, &len, seed);
        if (verbose) { say("E "); say_num(r); say(" "); say(elf_sources[s]); say("\n"); }
        i64 f = (i64)lx(2, path(me), 01 | 0100 | 01000, 0755, 0, 0, 0);   /* O_WRONLY|O_CREAT|O_TRUNC */
        if (f < 0) { say("sysfuzz: cannot write "); say(me); say("\n"); return 2; }
        for (u64 at = 0; at < len; ) {
            i64 w = (i64)lx(1, (u64)f, (u64)bad + at, len - at, 0, 0, 0);
            if (w <= 0) break;
            at += (u64)w;
        }
        lx(3, (u64)f, 0, 0, 0, 0, 0);
        i64 pid = (i64)lx(57, 0, 0, 0, 0, 0, 0);
        if (pid == 0) {
            lx(3, 1, 0, 0, 0, 0, 0);                  /* whatever it prints goes nowhere */
            lx(3, 2, 0, 0, 0, 0, 0);
            u64 argv[2] = { path(me), 0 }, envp[1] = { 0 };
            lx(59, argv[0], (u64)argv, (u64)envp, 0, 0, 0);
            lx(60, 127, 0, 0, 0, 0, 0);               /* execve refused it */
        }
        if (pid < 0) { refused++; continue; }
        int status = 0;
        u64 t;
        for (t = 0; t < 20; t++) {
            if ((i64)lx(61, (u64)pid, (u64)&status, 1, 0, 0, 0) == pid) break;   /* WNOHANG */
            struct { u64 s, ns; } ts = { 0, 10000000 };
            lx(35, (u64)&ts, 0, 0, 0, 0, 0);
        }
        if (t == 20) {
            lx(62, (u64)pid, 9, 0, 0, 0, 0);
            lx(61, (u64)pid, (u64)&status, 0, 0, 0, 0);
            killed++;
        } else if ((status & 0x7F) == 0 && ((status >> 8) & 0xFF) == 127) {
            refused++;
        } else {
            ran++;
        }
    }
    lx(87, path(me), 0, 0, 0, 0, 0);                  /* unlink */
    say("sysfuzz: elf seed "); say_num(seed); say(" ran "); say_num(runs);
    say(" images: "); say_num(refused); say(" refused, "); say_num(ran); say(" ended, ");
    say_num(killed); say(" killed\n");
    return 0;
}

/*
 * Messages and objects. A random call seldom gets past the first check of an
 * interface that takes a structured message, or that works on an object
 * made by the calls before: netlink (routes and links, nf_tables, IPsec,
 * WireGuard), AF_ALG, the mount calls, io_uring, keys, seccomp and device
 * filters, Landlock. Each run is a child that takes one of these, half the
 * time as an ordinary user, most of the time in namespaces of its own, and
 * makes a few dozen steps: well-formed messages and calls with random
 * values, some then damaged. A child that waits for something is killed
 * after two seconds. At the end a last child checks that what the runs used
 * came back: namespaces, sockets, rings and mounts can still be made.
 */
static u64 *tally;                      /* shared with the children: calls that worked, calls made */
static u64 did(u64 r) { tally[0] += (i64)r >= 0; tally[1]++; tally[2 + (-r < 200 ? -r : 0)]++; return r; }

static unsigned char msg[8192];
static u64 mlen;
static int over(u64 n) { return mlen + n > sizeof msg - 64; }
static void m8(u64 v) { if (!over(1)) msg[mlen++] = (unsigned char)v; }
static void m16(u64 v) { m8(v); m8(v >> 8); }
static void m32(u64 v) { m16(v); m16(v >> 16); }
static void m64(u64 v) { m32(v); m32(v >> 32); }
static void b32(u64 v) { m8(v >> 24); m8(v >> 16); m8(v >> 8); m8(v); }
static void mstr(const char *s) { while (*s) m8((u64)*s++); m8(0); }
static void mrand(u64 n) { while (n--) m8(next()); }
static void mzero(u64 n) { while (n--) m8(0); }
static void mpad(void) { while (mlen % 4) m8(0); }
static void fix16(u64 at, u64 v) { msg[at] = (unsigned char)v; msg[at + 1] = (unsigned char)(v >> 8); }
static void fix32(u64 at, u64 v) { fix16(at, v); fix16(at + 2, v >> 16); }

/* One time in 24 a length tells a lie. */
static u64 lie(u64 n) {
    if (pick(24)) return n;
    switch (pick(5)) { case 0: return 0; case 1: return n + 1 + pick(8); case 2: return n - 1; case 3: return 0xFFFF; default: return pick(16); }
}

/* An attribute: at = attr(type), its payload, attr_end(at). */
static u64 attr(u64 type) { mpad(); m16(0); m16(type); return mlen - 4; }
static void attr_end(u64 at) { fix16(at, lie(mlen - at)); mpad(); }
static void a_str(u64 t, const char *s) { u64 a = attr(t); mstr(s); attr_end(a); }
static void a_be(u64 t, u64 v) { u64 a = attr(t); b32(v); attr_end(a); }
static void a_le(u64 t, u64 v) { u64 a = attr(t); m32(v); attr_end(a); }
static void a_rand(u64 t, u64 n) { u64 a = attr(t); mrand(n); attr_end(a); }

static const char *names[] = { "lo", "fz0", "fz1", "wg0", "t", "c", "s", "filter", "input", "", "a-name-of-more-than-fifteen-bytes" };
static const char *name(void) { return names[pick(sizeof names / sizeof names[0])]; }

/* Attributes nobody planned. */
static void a_any(int depth) {
    for (u64 n = pick(5); n; n--) {
        u64 t = pick(10) ? pick(24) : pick(0x10000);
        switch (pick(6)) {
        case 0: a_str(t, name()); break;
        case 1: a_be(t, number()); break;
        case 2: a_le(t, number()); break;
        case 3: a_rand(t, pick(48)); break;
        case 4: { u64 a = attr(t); m8(pick(256)); attr_end(a); break; }
        default: { u64 a = attr(t | (pick(2) << 15)); if (depth < 6) a_any(depth + 1); attr_end(a); }
        }
    }
}

static u64 nl_seq;
static u64 nl_begin(u64 type, u64 flags) { mpad(); m32(0); m16(type); m16(flags); m32(++nl_seq); m32(0); return mlen - 16; }
static void nl_end(u64 at) { fix32(at, lie(mlen - at)); mpad(); }

/* Sends what msg holds, a byte or two of it changed one time in four, and
 * reads a few answers. */
static void nl_send(u64 s) {
    if (pick(4) == 0 && mlen) for (u64 k = 1 + pick(3); k; k--) msg[pick(mlen)] = (unsigned char)(pick(2) ? next() : pick(4));
    unsigned short to[6] = { 16 };
    lx(44, s, (u64)msg, mlen, 0x4040, pick(2) ? (u64)to : 0, 12);        /* DONTWAIT|NOSIGNAL */
    for (int i = 0; i < 6; i++) {
        if ((i64)lx(45, s, (u64)buf, pick(8) ? BUF_SIZE : pick(64), 0x40, 0, 0) <= 0) break;
        if (buf[4] == 2 && buf[5] == 0) did((u64)(i64)*(int *)(buf + 16));   /* an acknowledgement */
    }
    mlen = 0;
}

static u64 nl_open(u64 proto) { return lx(41, 16, 3 | 02000000, proto, 0, 0, 0); }

static void rt_step(u64 s) {
    static const char *kinds[] = { "veth", "bridge", "wireguard", "dummy", "vxlan", "tun", "none" };
    static const u64 often[] = { 16, 16, 17, 19, 20, 20, 21, 24, 24, 25 };
    u64 t = pick(3) ? often[pick(10)] : 16 + pick(pick(8) ? 20 : 90), at = nl_begin(t, 1 | 4 | (pick(4) << 8) | (pick(4) << 10));
    if (t < 20) {                                     /* links: struct ifinfomsg */
        m8(0); m8(0); m16(0); m32(pick(2) ? pick(6) : 0); m32(pick(2)); m32(pick(2));
        if (pick(4)) a_str(3, name());
        if (pick(2)) {
            u64 li = attr(18);
            a_str(1, kinds[pick(7)]);
            u64 d = attr(2);
            if (pick(2)) { u64 p = attr(1); mzero(16); a_str(3, name()); if (pick(4) == 0) a_le(19, 1 + pick(40)); attr_end(p); }
            else a_any(3);
            attr_end(d);
            attr_end(li);
        }
        if (pick(6) == 0) a_le(19, 1 + pick(40));     /* IFLA_NET_NS_PID */
        if (pick(6) == 0) a_le(28, pick(16));         /* IFLA_NET_NS_FD */
        if (pick(4) == 0) a_le(10, pick(6));          /* IFLA_MASTER */
        if (pick(4) == 0) a_le(4, number());          /* IFLA_MTU */
    } else if (t < 24) {                              /* addresses: struct ifaddrmsg */
        m8(pick(4) ? 2 : 10); m8(pick(40)); m8(0); m8(0); m32(pick(5));
        a_rand(1, pick(3) ? 4 : 16); a_rand(2, pick(3) ? 4 : 16);
    } else if (t < 28) {                              /* routes: struct rtmsg */
        m8(pick(4) ? 2 : 10); m8(pick(40)); m8(0); m8(0); m8(254); m8(pick(5)); m8(pick(4) * 100); m8(pick(3)); m32(0);
        a_rand(1, 4); if (pick(2)) a_rand(5, 4); if (pick(2)) a_le(4, pick(5));
        if (pick(4) == 0) a_rand(22, pick(64));       /* RTA_ENCAP */
    } else mrand(pick(20));
    if (pick(3) == 0) a_any(0);
    nl_end(at);
    nl_send(s);
}

/* An expression with the attributes its kind asks for: payload, cmp,
 * bitwise, meta, ct, immediate (a verdict), counter, lookup, limit. */
static void nf_good(void) {
    u64 e = attr(1), k = pick(9), reg = 1 + pick(4), d, v;
    static const char *ex[] = { "payload", "cmp", "bitwise", "meta", "ct", "immediate", "counter", "lookup", "limit" };
    a_str(1, ex[k]);
    d = attr(2);
    switch (k) {
    case 0: a_be(1, reg); a_be(2, pick(3)); a_be(3, pick(40)); a_be(4, 1 + pick(16)); break;
    case 1: a_be(1, reg); a_be(2, pick(6)); v = attr(3); a_rand(1, 1 + pick(16)); attr_end(v); break;
    case 2: a_be(1, reg); a_be(2, reg); a_be(3, 4); v = attr(4); a_rand(1, 4); attr_end(v); v = attr(5); a_rand(1, 4); attr_end(v); break;
    case 3: a_be(1, reg); a_be(2, pick(20)); break;
    case 4: a_be(1, reg); a_be(2, pick(4)); break;
    case 5: a_be(1, 0); v = attr(2); { u64 w = attr(2); u64 c = pick(5); a_be(1, c == 4 ? (u64)-3 : c == 3 ? (u64)-5 : c); if (c > 2) a_str(2, "c"); attr_end(w); } attr_end(v); break;
    case 6: { u64 q = attr(1); mrand(8); attr_end(q); q = attr(2); mrand(8); attr_end(q); break; }
    case 7: a_str(1, "s"); a_be(2, reg); break;
    default: { u64 q = attr(1); mzero(7); m8(1 + pick(9)); attr_end(q); q = attr(2); mzero(7); m8(1); attr_end(q); a_be(3, pick(9)); }
    }
    attr_end(d);
    attr_end(e);
}

static void nf_msg(u64 op, u64 flags) { nl_begin(10 << 8 | op, flags); m8(2); m8(0); m16(0); }

/* Table t with the chains c and input (on the hook of that name) and the
 * set s, and one rule: what nf_step's messages work on. */
static void nf_setup(u64 s) {
    u64 h;
    mpad(); h = mlen; nl_begin(16, 1); m32(10 << 24); fix32(h, 20);
    h = mlen; nf_msg(0, 0x401); a_str(1, "t"); fix32(h, mlen - h);
    h = mlen; nf_msg(3, 0x401); a_str(1, "t"); a_str(3, "c"); fix32(h, mlen - h);
    h = mlen; nf_msg(3, 0x401); a_str(1, "t"); a_str(3, "input"); { u64 k = attr(4); a_be(1, 1 + pick(4)); a_be(2, pick(8)); attr_end(k); } a_str(7, "filter"); fix32(h, mlen - h);
    h = mlen; nf_msg(9, 0x401); a_str(1, "t"); a_str(2, "s"); a_be(3, 0); a_be(4, 7); a_be(5, 4); a_be(10, 1); fix32(h, mlen - h);
    h = mlen; nf_msg(6, 0xC05); a_str(1, "t"); a_str(2, "input"); { u64 k = attr(4); nf_good(); nf_good(); attr_end(k); } fix32(h, mlen - h);
    h = mlen; nl_begin(17, 1); m32(10 << 24); fix32(h, 20);
    nl_send(s);
}

static void nf_expr(void) {
    if (pick(3)) { nf_good(); return; }
    static const char *ex[] = { "payload", "cmp", "bitwise", "byteorder", "meta", "ct", "immediate", "counter", "log",
                                "notrack", "lookup", "limit", "reject", "masq", "nat", "nothing" };
    u64 e = attr(1);
    a_str(1, ex[pick(16)]);
    u64 d = attr(2);
    for (u64 n = 1 + pick(5), t = 1; n; n--, t += pick(4) != 0) {
        if (pick(4) == 0) { u64 v = attr(t); if (pick(2)) a_rand(1, pick(20)); else { u64 w = attr(2); a_be(1, pick(8) - 5); a_str(2, name()); attr_end(w); } attr_end(v); }
        else a_be(t, pick(3) ? pick(24) : number());
    }
    attr_end(d);
    attr_end(e);
}

static void nf_step(u64 s) {
    u64 at = nl_begin(16, 1); m32(10 << 24); nl_end(at);                 /* the batch begins */
    for (u64 n = 1 + pick(5); n; n--) {
        u64 op = pick(8) ? pick(17) : pick(40);
        u64 h = nl_begin(10 << 8 | op, 1 | 4 | (pick(4) << 8) | (pick(4) << 10));
        m8(pick(8) ? 2 : pick(12)); m8(0); m16(0);
        if (op < 3) { a_str(1, "t"); if (pick(3) == 0) a_be(2, pick(3)); }
        else if (op < 6) {
            a_str(1, "t"); a_str(3, pick(2) ? "c" : "input");
            if (pick(2)) { u64 k = attr(4); a_be(1, pick(6)); a_be(2, number()); attr_end(k); a_str(7, "filter"); a_be(5, pick(2)); }
        } else if (op < 9) {
            a_str(1, "t"); a_str(2, pick(2) ? "c" : "input");
            u64 k = attr(4); for (u64 m = 1 + pick(6); m; m--) nf_expr(); attr_end(k);
        } else if (op < 12) {
            a_str(1, "t"); a_str(2, "s"); a_be(3, pick(2) ? 0 : pick(64)); a_be(4, 7); a_be(5, pick(3) ? 4 : number()); a_be(10, 1);
        } else if (op < 15) {
            a_str(1, "t"); a_str(2, "s");
            u64 k = attr(3);
            for (u64 m = pick(6); m; m--) { u64 l = attr(1), v = attr(1); a_rand(1, pick(5) ? 4 : pick(20)); attr_end(v); if (pick(3) == 0) a_be(3, pick(3)); attr_end(l); }
            attr_end(k);
        }
        if (pick(4) == 0) a_any(0);
        nl_end(h);
    }
    if (pick(6)) { u64 e = nl_begin(17, 1); m32(10 << 24); nl_end(e); }   /* and ends */
    nl_send(s);
}

static void xfrm_step(u64 s) {
    static const u64 body[] = { 224, 24, 24, 168, 64, 64, 232, 232, 280, 4, 8, 0, 1, 64, 4 };
    static const char *algs[] = { "hmac(sha256)", "cbc(aes)", "rfc4106(gcm(aes))", "digest_null", "none" };
    u64 k = pick(15), at = nl_begin(16 + k, 1 | 4 | (pick(4) << 8));
    u64 b = mlen;
    if (pick(2)) mzero(body[k]); else mrand(body[k]);
    if (k == 0 && mlen >= b + 224) { fix32(b + 72, 0x01000000 * (1 + pick(4))); msg[b + 76] = 50; fix16(b + 212, pick(3) ? 2 : 10); }
    for (u64 n = pick(3); n; n--) {
        u64 a = attr(n == 1 ? 1 : pick(2) ? 2 : 18), m = mlen;
        mstr(algs[pick(5)]); while (mlen < m + 64) m8(0);
        m32(pick(6) ? 128 + 32 * pick(5) : number()); if (pick(2)) m32(128); mrand(pick(40));
        attr_end(a);
    }
    if (pick(4) == 0) a_any(0);
    nl_end(at);
    nl_send(s);
}

/* Generic netlink: the WireGuard family's number, asked for once. */
static u64 wg_family(u64 s) {
    u64 at = nl_begin(16, 1); m8(3); m8(1); m16(0);
    u64 a = attr(2); mstr("wireguard"); fix16(a, mlen - a); mpad(); fix32(at, mlen - at);
    lx(44, s, (u64)msg, mlen, 0x40, 0, 0);
    mlen = 0;
    i64 n = (i64)lx(45, s, (u64)buf, BUF_SIZE, 0x40, 0, 0);
    for (i64 i = 20; i + 6 <= n; i += 4)
        if (buf[i] == 6 && buf[i + 1] == 0 && buf[i + 2] == 1 && buf[i + 3] == 0) return (u64)(unsigned char)buf[i + 4] | (u64)(unsigned char)buf[i + 5] << 8;
    return 0;
}

static void wg_step(u64 s, u64 fam) {
    u64 at = nl_begin(fam && pick(8) ? fam : 16 + pick(8), 1 | 4 | (pick(3) ? 0 : 0x300)); m8(pick(5) ? 1 : pick(4)); m8(1); m16(0);
    if (pick(8)) a_str(2, "wg0"); else a_le(1, pick(6));
    if (pick(2)) a_rand(3, pick(8) ? 32 : pick(64));
    if (pick(2)) { u64 a = attr(6); m16(51820); attr_end(a); }
    if (pick(8) == 0) a_le(5, pick(4));
    if (pick(3)) {
        u64 ps = attr(8 | 0x8000);
        for (u64 n = pick(5); n; n--) {
            u64 p = attr(0x8000);
            a_rand(1, pick(8) ? 32 : pick(64));
            if (pick(3) == 0) a_rand(2, 32);
            if (pick(3) == 0) a_le(3, pick(8));
            if (pick(2)) { u64 e = attr(4); m16(pick(4) ? 2 : 10); m16(0x6CCA); m32(0x0100007F); mzero(pick(4) ? 8 : 20); attr_end(e); }
            if (pick(2)) { u64 e = attr(5); m16(pick(3)); attr_end(e); }
            u64 ips = attr(9 | 0x8000);
            for (u64 m = pick(4); m; m--) {
                u64 i = attr(0x8000), f = attr(1); m16(pick(4) ? 2 : 10); attr_end(f);
                a_rand(2, pick(4) ? 4 : 16); u64 c = attr(3); m8(pick(140)); attr_end(c); attr_end(i);
            }
            attr_end(ips);
            attr_end(p);
        }
        attr_end(ps);
    }
    if (pick(6) == 0) a_any(0);
    nl_end(at);
    nl_send(s);
}

/* Datagrams to the ports the namespace may listen on: WireGuard's messages
 * with random contents, and raw IP packets. */
static void packets(void) {
    static const u64 sizes[] = { 148, 92, 64, 32, 0, 1, 1400 };
    unsigned short in[8] = { 2, 0x6CCA, 0x007F, 0x0100 };                 /* 127.0.0.1:51820 */
    u64 u = lx(41, 2, 2, 0, 0, 0, 0), r = lx(41, 2, 3, pick(2) ? 1 : 255, 0, 0, 0);
    for (u64 n = 1 + pick(10); n; n--) {
        mlen = 0; m32(1 + pick(5)); mrand(sizes[pick(7)] + pick(3)); mlen -= mlen > 4 ? 4 : 0;
        lx(44, u, (u64)msg, mlen, 0x40, (u64)in, 16);
        mlen = 0; m8(0x45 + (pick(6) ? 0 : next())); m8(0); m16(0); mrand(4); m8(64); m8(pick(3) ? 6 : pick(3) ? 17 : next()); m16(0); m32(0x0100007F); m32(0x0100007F); mrand(pick(60));
        lx(44, r, (u64)msg, mlen, 0x40, (u64)in, 16);
    }
    mlen = 0;
    lx(3, u, 0, 0, 0, 0, 0); lx(3, r, 0, 0, 0, 0, 0);
}

static void alg_step(void) {
    static const char *type[] = { "hash", "skcipher", "aead", "rng", "x" };
    static const char *algo[] = { "sha256", "hmac(sha256)", "sha1", "md5", "cbc(aes)", "ecb(aes)", "ctr(aes)", "gcm(aes)", "stdrng", "cmac(aes)", "" };
    u64 s = lx(41, 38, 5 | 02000000, 0, 0, 0, 0);
    static const char fits[] = { 0, 0, 0, 0, 1, 1, 1, 2, 3, 0, 4 };     /* the type each algorithm is of */
    u64 al = pick(11);
    mlen = 0; m16(38); { u64 b = mlen; mstr(type[pick(8) ? fits[al] : pick(5)]); while (mlen < b + 14) m8(0); } m32(0); m32(0);
    { u64 b = mlen; mstr(algo[al]); while (mlen < b + 64) m8(0); }
    did(lx(49, s, (u64)msg, pick(8) ? 88 : pick(100), 0, 0, 0));
    if (pick(4)) did(lx(54, s, 279, 1, (u64)msg + 200, pick(8) ? 16 + 8 * pick(3) : length(), 0));
    if (pick(3) == 0) did(lx(54, s, 279, 5, 0, pick(20), 0));
    u64 f = did(lx(288, s, 0, 0, pick(2) ? 04000 : 0, 0, 0));
    for (u64 n = 1 + pick(6); n; n--) {
        struct { u64 name, nlen, iov, iovn, ctl, clen, flags; } mh = { 0 };
        u64 iov[4];
        iov[0] = pick(6) ? (u64)buf : pointer(); iov[1] = pick(6) ? pick(8192) : length(); iov[2] = (u64)buf + 100; iov[3] = pick(300);
        mlen = 0;
        if (pick(2)) { m64(20); m32(279); m32(3); m32(pick(3)); m32(0); }                                  /* ALG_SET_OP */
        if (pick(2)) { m64(lie(36)); m32(279); m32(2); m32(pick(4) ? 16 : number()); mrand(16); m32(0); }  /* ALG_SET_IV */
        if (pick(3) == 0) { m64(20); m32(279); m32(4); m32(pick(4) ? pick(64) : number()); m32(0); }       /* ALG_SET_AEAD_ASSOCLEN */
        mh.iov = (u64)iov; mh.iovn = 1 + pick(2); mh.ctl = (u64)msg; mh.clen = mlen;
        did(lx(46, f, (u64)&mh, 0x40 | (pick(2) ? 0x8000 : 0), 0, 0, 0));
        if (pick(2)) lx(45, f, (u64)buf, pick(BUF_SIZE), 0x40, 0, 0);
        if (pick(4) == 0) { u64 g = did(lx(288, f, 0, 0, 0, 0, 0)); lx(3, g, 0, 0, 0, 0, 0); }
    }
    mlen = 0;
    lx(3, f, 0, 0, 0, 0, 0); lx(3, s, 0, 0, 0, 0, 0);
}

static const char *mpaths[] = { "/fzm", "/fzm/a", "/fzm/b", "/fzm/a/d", "/fzm/f", "/fzm/m", "/proc", "/sys", "/", ".", "/proc/sys", "/proc/self/fd/5", "/nothere" };
static u64 mpath(void) { return path(mpaths[pick(13)]); }
static void mount_step(void) {
    static const char *types[] = { "tmpfs", "proc", "sysfs", "overlay", "devpts", "cgroup2", "mqueue", "bind", "ramfs", "ext4" };
    static const char *keys[] = { "source", "size", "mode", "lowerdir", "upperdir", "workdir", "lowerdir+", "ro", "uid", "nothing" };
    static const char *vals[] = { "/fzm/a", "/fzm/b", "/fzm/a:/fzm/b", "/fzm/m", "755", "0", "none", ":", "/", "1000000000000000000000" };
    static const u64 mf[] = { 0, 1, 2, 4, 8, 32, 0x1000, 0x5000, 0x1020, 0x1021, 0x2000, 0x20000, 0x40000, 0x44000, 0x80000, 0x100000, 0x104000 };
    u64 t = path(types[pick(10)]), d;
    switch (pick(16)) {
    case 0: case 1: case 2: case 3:
        d = pick(3) ? path("lowerdir=/fzm/a,upperdir=/fzm/b,workdir=/fzm/m") : pick(2) ? path("lowerdir=/fzm/a:/fzm/b") : path(vals[pick(10)]);
        did(lx(165, mpath(), mpath(), t, mf[pick(17)] | (pick(4) ? 0 : mf[pick(17)]), pick(2) ? d : 0, 0)); break;
    case 4: case 5: did(lx(166, mpath(), pick(2) ? 2 : pick(16), 0, 0, 0, 0)); break;
    case 6: { u64 p = mpath(); did(lx(155, p, pick(2) ? p : mpath(), 0, 0, 0, 0)); break; }
    case 7: case 8: {                                                    /* fsopen, fsconfig, fsmount, move_mount */
        u64 f = lx(430, t, pick(2), 0, 0, 0, 0);
        for (u64 n = pick(5); n; n--) did(lx(431, f, pick(9), path(keys[pick(10)]), path(vals[pick(10)]), pick(6), 0));
        did(lx(431, f, 6, 0, 0, 0, 0));
        u64 m = did(lx(432, f, pick(2), pick(2) ? 0 : pick(16), 0, 0, 0));
        did(lx(429, m, path(""), ~99ul, mpath(), 4 | (pick(4) ? 0 : pick(1024)), 0));
        break; }
    case 9: case 10: {                                                   /* open_tree, mount_setattr, move_mount */
        u64 o = did(lx(428, ~99ul, mpath(), (pick(2) ? 1 : 0) | (pick(2) ? 0x8000 : 0) | 02000000, 0, 0, 0));
        mlen = 0; m64(pick(256)); m64(pick(256)); m64(pick(2) ? 0 : mf[pick(17)]); m64(pick(16));
        did(lx(442, pick(2) ? o : ~99ul, pick(2) ? path("") : mpath(), 0x1000 | (pick(2) ? 0x8000 : 0), (u64)msg, pick(8) ? 32 : pick(64), 0));
        mlen = 0;
        did(lx(429, o, path(""), ~99ul, mpath(), 4, 0));
        break; }
    case 11: lx(83 + pick(2), mpath(), 0755, 0, 0, 0, 0); break;         /* mkdir, rmdir */
    case 12: did(lx(82, mpath(), mpath(), 0, 0, 0, 0)); break;                /* rename */
    case 13: { u64 f = lx(2, mpath(), pick(2) ? 0102 : 0, 0644, 0, 0, 0); lx(1, f, (u64)buf, 64, 0, 0, 0); lx(91, f, pick(512), 0, 0, 0, 0); lx(217, f, (u64)buf, 4096, 0, 0, 0); break; }
    case 14: mlen = 0; m32(pick(4) ? 24 : pick(64)); m32(0); m64(pick(2) ? ~0ul : pick(64)); m64(pick(1024)); lx(457 + pick(2), (u64)msg, (u64)buf, pick(4096), pick(4), 0, 0); mlen = 0; break;
    default: lx(161, path("/fzm/a"), 0, 0, 0, 0, 0); lx(80, pick(2) ? path("..") : mpath(), 0, 0, 0, 0, 0);
    }
}

static void uring_run(void) {
    unsigned p[30] = { 0 };
    p[2] = pick(3) ? 0 : (unsigned)pick(1 << 14);
    u64 r = did(lx(425, 1 + pick(64), (u64)p, 0, 0, 0, 0));
    if ((i64)r < 0) return;
    u64 sq = lx(9, 0, 8192 * 4, 3, 0x8001, r, 0), sqes = lx(9, 0, 64 * 64, 3, 0x8001, r, 0x10000000);
    if ((i64)sq < 0 || (i64)sqes < 0) return;
    volatile unsigned *head = (unsigned *)(sq + p[10]), *tail = (unsigned *)(sq + p[11]), *arr = (unsigned *)(sq + p[16]);
    unsigned mask = p[0] ? p[0] - 1 : 0;
    for (u64 round = 0; round < 12; round++) {
        u64 n = 1 + pick(8);
        for (u64 i = 0; i < n && mask < 64; i++) {
            u64 *e = (u64 *)(sqes + 64 * ((*tail + i) & mask));
            for (int k = 0; k < 8; k++) e[k] = pick(3) ? 0 : arg();
            ((unsigned char *)e)[0] = (unsigned char)pick(pick(8) ? 56 : 256);
            ((unsigned char *)e)[1] = (unsigned char)(pick(3) ? 0 : pick(256));
            ((int *)e)[1] = (int)fd();
            e[2] = pointer(); ((unsigned *)e)[6] = (unsigned)pick(4096);
            arr[(*tail + i) & mask] = pick(16) ? (unsigned)((*tail + i) & mask) : (unsigned)number();
        }
        *tail += pick(16) ? (unsigned)n : (unsigned)number();
        did(lx(426, r, pick(8) ? n : number(), 0, pick(4) ? 0 : pick(32), 0, 0));
        if (pick(4) == 0) lx(427, r, pick(30), pointer(), pick(16), 0, 0);
        if (pick(8) == 0) *head = (unsigned)number();
    }
    if (pick(2)) lx(3, r, 0, 0, 0, 0, 0);
}

static u64 a_key;
static void key_step(void) {
    static const char *types[] = { "user", "keyring", "logon", "big_key", ".x", "" };
    if (pick(3) == 0) {
        u64 k = did(lx(248, path(types[pick(6)]), path(pick(4) ? "fz:k" : ""), pick(4) ? (u64)buf : pointer(), pick(4) ? pick(200) : length(), ~0ul - pick(8), 0));
        if ((i64)k > 0) a_key = k;
        return;
    }
    u64 v[4];
    for (int i = 0; i < 4; i++) v[i] = pick(3) == 0 ? a_key : pick(3) ? ~0ul - pick(8) : arg();
    u64 op = pick(33);
    if (op == 0 && pick(2)) v[0] = 0;
    did(lx(250, op, v[0], v[1], v[2], v[3], 0));
}

/* A classic BPF program that mostly passes the checks: loads, arithmetic,
 * short jumps forward, and a return at the end. */
static u64 cbpf(u64 n, u64 allow) {
    static const u64 code[] = { 0x20, 0x00, 0x01, 0x60, 0x61, 0x02, 0x03, 0x04, 0x14, 0x24, 0x34, 0x54, 0x44, 0x64, 0x74, 0x84, 0x0c, 0x15, 0x25, 0x35, 0x45, 0x05, 0x07, 0x87, 0x1d, 0x80, 0x3c };
    mlen = 0;
    for (u64 i = 0; i + 1 < n; i++) {
        u64 c = pick(30) ? code[pick(27)] : pick(65536);
        int load = c == 0x20;
        m16(c); m8(pick(3)); m8(pick(3)); m32(load ? 4 * pick(16) : pick(4) ? pick(64) : number());
    }
    m16(6); m8(0); m8(0); m32(allow);
    return n;
}
static void filter_step(void) {
    u64 n = 1 + pick(40);
    struct { unsigned short len; u64 f; } pr = { 0 };
    pr.len = (unsigned short)(pick(8) ? n : pick(5000));
    cbpf(n, 0x7FFF0000); pr.f = (u64)msg;
    lx(157, 38, 1, 0, 0, 0, 0);                                          /* PR_SET_NO_NEW_PRIVS */
    if (pick(3) == 0) did(lx(317, 1, pick(4) ? pick(4) * 8 : pick(64), (u64)&pr, 0, 0, 0));
    lx(41, 1, 1, 0, 0, 0, 0);
    did(lx(54, fd(), 1, 26, (u64)&pr, 16, 0));                                /* SO_ATTACH_FILTER */
    /* A device program of a control group: eBPF, eight bytes an instruction. */
    static const u64 ops[] = { 0x61, 0x69, 0x71, 0x79, 0xb7, 0xb4, 0xbf, 0x07, 0x57, 0x55, 0x15, 0x05, 0x77, 0x67, 0x1d, 0x5d, 0x63, 0x7b, 0x85 };
    mlen = 0;
    u64 k = 1 + pick(20);
    for (u64 i = 0; i < k; i++) { m8(pick(20) ? ops[pick(19)] : next()); m8(pick(11) | pick(11) << 4); m16(pick(4) ? pick(12) : next()); m32(pick(3) ? pick(16) : number()); }
    m8(0xb7); m8(0); m16(0); m32(1); m8(0x95); m8(0); m16(0); m32(0);
    u64 at[16] = { 0 };
    at[0] = 15 | (k + 2) << 32; at[1] = (u64)msg; at[2] = (u64)path("GPL");
    i64 p = (i64)did(lx(321, 5, (u64)at, pick(6) ? 128 : pick(140), 0, 0, 0));
    if (p >= 0) {
        u64 cg = lx(2, path("/sys/fs/cgroup"), 0200000, 0, 0, 0, 0);
        u64 b[4] = { cg | (u64)p << 32, 6 | (pick(8)) << 32, 0, 0 };
        did(lx(321, pick(2) ? 9 : 16, (u64)b, 32, 0, 0, 0));
        b[0] = cg | (u64)p << 32;
        did(lx(321, 9, (u64)b, 32, 0, 0, 0));
        lx(3, (u64)p, 0, 0, 0, 0, 0);
    }
    mlen = 0;
}

static void landlock_run(void) {
    u64 all = pick(4) ? (1 << 13) - 1 : (1 << 16) - 1, at[3] = { next() & all, pick(4), 0 };
    if (pick(4) == 0) at[2] = pick(8);
    u64 r = did(lx(444, (u64)at, pick(6) ? 8 * (1 + pick(3)) : pick(64), pick(8) ? 0 : pick(3), 0, 0, 0));
    for (u64 n = pick(6); n; n--) {
        u64 d = lx(2, mpath(), 010000000, 0, 0, 0, 0);
        u64 ru[2] = { next() & at[0], d };
        did(lx(445, r, 1 + pick(2), (u64)ru, pick(8) ? 0 : 1, 0, 0));
    }
    lx(157, 38, 1, 0, 0, 0, 0);
    did(lx(446, r, pick(8) ? 0 : pick(8), 0, 0, 0, 0));
    for (int i = 0; i < 20; i++) mount_step();
}

static void write_file(const char *p, const char *s) {
    u64 f = lx(2, path(p), 1, 0, 0, 0, 0);
    lx(1, f, (u64)s, slen(s), 0, 0, 0);
    lx(3, f, 0, 0, 0, 0, 0);
}

static const char *scenes[] = { "route", "nf_tables", "xfrm", "wireguard", "alg", "mount", "io_uring", "keys", "filters", "landlock" };
#define NSCENES 10

/* The child of one run: takes its side, then steps. */
static void scene(u64 which, u64 user, u64 ns) {
    for (u64 f = 0; f < 3; f++) { lx(3, f, 0, 0, 0, 0, 0); lx(2, path("/dev/null"), 2, 0, 0, 0, 0); }
    if (user) { lx(116, 0, 0, 0, 0, 0, 0); lx(119, 1000, 1000, 1000, 0, 0, 0); lx(117, 1000, 1000, 1000, 0, 0, 0); lx(157, 4, 1, 0, 0, 0, 0); }   /* and dumpable again, to own /proc/self */
    if (ns || which == 5 || which == 9) {
        did(lx(272, 0x10000000 | 0x00020000 | 0x40000000 | 0x08000000 | 0x04000000 | (pick(3) ? 0 : 0x02000000), 0, 0, 0, 0, 0));   /* user, mount, net, IPC, UTS, cgroup */
        if (pick(8)) {
            write_file("/proc/self/setgroups", "deny");
            write_file("/proc/self/uid_map", user ? "0 1000 1" : "0 0 1");
            write_file("/proc/self/gid_map", user ? "0 1000 1" : "0 0 1");
        }
        if (pick(4)) lx(165, path("none"), path("/"), 0, 0x44000, 0, 0);                                                     /* private, all of it */
    }
    u64 rt = nl_open(0), s = nl_open(which == 1 ? 12 : which == 2 ? 6 : which == 3 ? 16 : 0);
    if (which >= 1 && which <= 3) {                    /* loopback up, and an interface for WireGuard */
        u64 at = nl_begin(16, 5); mzero(4); m32(1); m32(1); m32(1); nl_end(at); nl_send(rt);
        if (which == 3) { at = nl_begin(16, 5 | 0x600); mzero(8); m32(1); m32(1); a_str(3, "wg0"); u64 li = attr(18); a_str(1, "wireguard"); attr_end(li); nl_end(at); nl_send(rt); }
    }
    u64 fam = which == 3 ? wg_family(s) : 0;
    for (u64 i = 0; i < 60; i++) {
        for (u64 k = 0; k < BUF_SIZE / 8; k++) ((volatile u64 *)buf)[k] = 0;
        switch (which) {
        case 0: rt_step(s); break;
        case 1: if (i % 4 == 0) nf_setup(s); nf_step(s); if (i % 8 == 7) packets(); break;
        case 2: xfrm_step(s); if (i % 8 == 7) packets(); break;
        case 3: wg_step(s, fam); if (i % 4 == 3) packets(); if (i % 16 == 15) rt_step(rt); break;
        case 4: alg_step(); break;
        case 5: mount_step(); break;
        case 6: if (i % 16 == 0) uring_run(); break;
        case 7: key_step(); break;
        case 8: filter_step(); break;
        case 9: if (i == 0) landlock_run(); break;
        }
    }
}

/* Waits for child pid up to `tenths` tenths of a second, then kills it.
 * Its exit code, or 256 if it was killed. */
static u64 reap(u64 pid, u64 tenths) {
    int st = 0;
    for (u64 t = 0; t < tenths * 10; t++) {
        if (lx(61, pid, (u64)&st, 1, 0, 0, 0) == pid) return (st & 127) ? 256 : (u64)(st >> 8 & 255);
        struct { u64 s, ns; } ts = { 0, 10000000 };
        lx(35, (u64)&ts, 0, 0, 0, 0, 0);
    }
    lx(62, pid, 9, 0, 0, 0, 0);
    lx(61, pid, (u64)&st, 0, 0, 0, 0);
    return 256;
}

/* Is there still one of each object to be had? 0, or the number of the
 * first that is not. */
static u64 left_over(void) {
    unsigned p[30] = { 0 };
    if ((i64)lx(425, 4, (u64)p, 0, 0, 0, 0) < 0) return 1;
    if ((i64)lx(41, 38, 5, 0, 0, 0, 0) < 0) return 2;
    if ((i64)lx(41, 2, 2, 0, 0, 0, 0) < 0) return 3;
    if ((i64)lx(248, path("user"), path("fz:last"), (u64)buf, 8, ~1ul, 0) < 0) return 4;
    u64 l[1] = { 1 };
    if ((i64)lx(444, (u64)l, 8, 0, 0, 0, 0) < 0) return 5;
    if ((i64)lx(272, 0x10000000, 0, 0, 0, 0, 0) < 0) return 6;           /* user */
    if ((i64)lx(272, 0x00020000, 0, 0, 0, 0, 0) < 0) return 7;           /* mount */
    if ((i64)lx(272, 0x40000000, 0, 0, 0, 0, 0) < 0) return 8;           /* network */
    if ((i64)lx(272, 0x08000000, 0, 0, 0, 0, 0) < 0) return 9;           /* IPC */
    if ((i64)lx(272, 0x04000000, 0, 0, 0, 0, 0) < 0) return 10;          /* UTS */
    if ((i64)lx(272, 0x20000000, 0, 0, 0, 0, 0) < 0) return 11;          /* PID */
    if ((i64)lx(165, path("t"), path("/tmp"), path("tmpfs"), 0, 0, 0) < 0) return 12;
    if ((i64)lx(165, path("/tmp"), path("/tmp"), 0, 0x1000, 0, 0) < 0) return 13;
    if ((i64)nl_open(12) < 0) return 14;
    return 0;
}

static int obj_fuzz(u64 seed, u64 runs, u64 verbose) {
    u64 ended = 0, killed = 0, good = 0;
    tally = (u64 *)lx(9, 0, 4096, 3, 0x21, ~0ul, 0);
    say("sysfuzz: objects seed "); say_num(seed); say("\n");
    lx(83, path("/tmp"), 0777, 0, 0, 0, 0);
    lx(95, 0, 0, 0, 0, 0, 0);
    for (int i = 0; i < 6; i++) if (i != 4) lx(83, path(mpaths[i]), 0777, 0, 0, 0, 0);
    for (u64 r = 0; r < runs; r++) {
        u64 which = pick(NSCENES), user = pick(2), ns = pick(4) != 0;
        if (!ns && !user) ns = 1;                      /* root's own network and mounts are the shell's too */
        if (verbose) { say("O "); say_num(r); say(" "); say(scenes[which]); say(user ? " user" : " root"); say(ns ? " ns" : ""); }
        for (int i = 0; i < 202; i++) tally[i] = 0;
        u64 pid = lx(57, 0, 0, 0, 0, 0, 0);
        if (pid == 0) {
            rng = (seed << 20 | r) * 0x9E3779B97F4A7C15ul + 1;
            scene(which, user, ns);
            lx(231, 0, 0, 0, 0, 0, 0);
        }
        next();
        u64 st = (i64)pid < 0 ? 0 : reap(pid, 20);
        if (st == 256) killed++; else ended++;
        good += tally[0];
        if (verbose) { say(": "); say_num(tally[0]); say(" of "); say_num(tally[1]); say(st == 256 ? " worked, killed;" : " worked; errors");
            for (u64 e = 1; e < 200; e++) if (tally[2 + e]) { say(" "); say_num(e); say("x"); say_num(tally[2 + e]); }
            say("\n");
        }
    }
    lx(166, path("/fzm"), 2, 0, 0, 0, 0);
    for (int i = 5; i >= 0; i--) { lx(87, path(mpaths[i]), 0, 0, 0, 0, 0); lx(84, path(mpaths[i]), 0, 0, 0, 0, 0); }
    u64 pid = lx(57, 0, 0, 0, 0, 0, 0);
    if (pid == 0) lx(231, left_over(), 0, 0, 0, 0, 0);
    u64 out = reap(pid, 50);
    say("sysfuzz: objects seed "); say_num(seed); say(" ran "); say_num(runs); say(" runs: ");
    say_num(ended); say(" ended, "); say_num(killed); say(" killed, "); say_num(good); say(" steps worked, ");
    if (out) { say("USED UP: object "); say_num(out); say("\n"); return 1; }
    say("nothing used up\n");
    return 0;
}

u64 elf_main(u64 *sp) {
    if (!sp) return 1;
    u64 argc = sp[0];
    char **argv = (char **)(sp + 1);
    u64 seed = 0, calls = 2000, verbose = 0, elf = 0;
    if (argc >= 2 && (argv[1][0] == 'e' || argv[1][0] == 'o')) { elf = argv[1][0] == 'e' ? 1 : 2; argv++; argc--; }
    if (argc >= 2) for (char *s = argv[1]; *s >= '0' && *s <= '9'; s++) seed = seed * 10 + (u64)(*s - '0');
    if (argc >= 3) { calls = 0; for (char *s = argv[2]; *s >= '0' && *s <= '9'; s++) calls = calls * 10 + (u64)(*s - '0'); }
    if (argc >= 4 && argv[3][0] == 'v') verbose = 1;
    rng = seed * 0x9E3779B97F4A7C15ul + 1;
    stack_hi = ((u64)sp + 0x10000) & ~0xFFFul;
    stack_lo = ((u64)sp - (1ul << 20)) & ~0xFFFul;
    if (elf) {
        if (lx(9, BUF_AT, BUF_SIZE, 3, 0x32, ~0ul, 0) != BUF_AT) return 2;
        return (u64)(elf == 1 ? elf_fuzz : obj_fuzz)(seed, argc >= 3 ? calls : 50, verbose);
    }

    /* Signals: ignored, so a write to a pipe nobody reads fails with EPIPE,
     * and a child whose exit signal is a random one (clone), a timer or a
     * queue's notice does not end the run. SIGCHLD stays: `wait4` needs it. */
    struct { u64 handler, flags, restorer, mask; } ign = { 1, 0, 0, 0 };
    for (u64 g = 1; g <= 64; g++) if (g != 17) lx(13, g, (u64)&ign, 0, 8, 0, 0);

    if (lx(9, BUF_AT, BUF_SIZE, 3, 0x32, ~0ul, 0) != BUF_AT) {   /* MAP_PRIVATE|ANONYMOUS|FIXED */
        say("sysfuzz: cannot map the buffer\n");
        return 2;
    }
    lx(33, 2, SAY_FD, 0, 0, 0, 0);                    /* for `say` */
    note_console(0, 0);
    note_console((u64)"/dev/console", 1);
    note_console((u64)"/dev/tty", 1);

    /* Descriptors of many kinds, so the small numbers `fd` picks reach
     * more than the console: a pseudo-terminal pair, a pipe, a socket pair,
     * an eventfd, an epoll, a file. (Each may fail; the calls go ahead.) */
    u64 m = lx(2, path("/dev/ptmx"), 2, 0, 0, 0, 0);
    unsigned *pn = (unsigned *)(buf + 4096);
    if (lx(16, m, 0x40045431, (u64)pn, 0, 0, 0) == 0 && lx(16, m, 0x80045430, (u64)pn, 0, 0, 0) == 0) {
        char *d = buf + 4096 + 64;                    /* TIOCSPTLCK 0, TIOCGPTN */
        const char *pts = "/dev/pts/";
        u64 j = 0;
        while (pts[j]) { d[j] = pts[j]; j++; }
        char dig[11]; int nd = 0; u64 v = *pn;
        do { dig[nd++] = (char)('0' + v % 10); v /= 10; } while (v);
        while (nd) d[j++] = dig[--nd];
        d[j] = 0;
        lx(2, path(d), 0x102, 0, 0, 0, 0);            /* O_RDWR|O_NOCTTY */
    }
    lx(22, (u64)buf, 0, 0, 0, 0, 0);                  /* pipe */
    lx(53, 1, 1, 0, (u64)buf, 0, 0);                  /* socketpair(AF_UNIX, SOCK_STREAM) */
    lx(290, 0, 0, 0, 0, 0, 0);                        /* eventfd2 */
    lx(291, 0, 0, 0, 0, 0, 0);                        /* epoll_create1 */
    lx(2, path("/motd"), 0, 0, 0, 0, 0);

    /* Scripts for execve: one with an interpreter that ends at once, one
     * whose interpreter is the script itself. */
    static const char s1[] = "#!/bin/mhello an argument\n", s2[] = "#!/fzscript2\n";
    u64 f1 = lx(2, path("/fzscript"), 0x241, 0755, 0, 0, 0);   /* O_WRONLY|O_CREAT|O_TRUNC */
    lx(1, f1, (u64)s1, sizeof s1 - 1, 0, 0, 0);
    lx(3, f1, 0, 0, 0, 0, 0);
    u64 f2 = lx(2, path("/fzscript2"), 0x241, 0755, 0, 0, 0);
    lx(1, f2, (u64)s2, sizeof s2 - 1, 0, 0, 0);
    lx(3, f2, 0, 0, 0, 0, 0);

    say("sysfuzz: seed "); say_num(seed); say("\n");
    u64 done = 0, skipped = 0;
    for (u64 i = 0; i < calls; i++) {
        for (u64 k = 0; k < BUF_SIZE / 8; k++) ((volatile u64 *)buf)[k] = 0;
        u64 a[6];
        for (int k = 0; k < 6; k++) a[k] = arg();
        int nat = pick(8) == 0;
        u64 n;
        if (nat) n = pick(10) == 0 ? number() : pick(56);
        else if (pick(16) == 0) n = pick(460);
        else n = linux_calls[pick(NLINUX)];
        if (nat ? !tame_native(n, a) : !tame(n, a)) { skipped++; continue; }
        if (verbose) {
            say(nat ? "N " : "L "); say_num(n);
            for (int k = 0; k < (nat ? 3 : 6); k++) { say(" "); say_hex(a[k]); }
            say("\n");
        }
        if (nat) {
            u64 r = native(n, a[0], a[1], a[2]);
            /* A native socket (41: UDP; 48 to 50: TCP) is nobody's and stays
             * when its maker ends, and only root may close it: a few calls
             * on it, and it goes before a later call gives root up. */
            if ((n == 41 || (n >= 48 && n <= 50)) && r < 4096) {
                for (int k = 0; k < 3; k++) native(n == 41 ? 42 + pick(4) : 51 + pick(5), r, a[1], a[2]);
                native(n == 41 ? 46 : 53, r, 0, 0);
            }
        }
        else if (n == 59 || n == 322) {
            u64 c = lx_fork_then(n, a[0], a[1], a[2], a[3], a[4]);
            /* The program ends at once, unless what it inherited makes it
             * wait (a write to a full pipe nobody reads): then it is killed. */
            for (int t = 0; (i64)c > 0 && t < 100; t++) {
                if (lx(61, c, 0, 1, 0, 0, 0) != 0) c = 0;   /* wait4 WNOHANG */
                else lx(24, 0, 0, 0, 0, 0, 0);             /* sched_yield */
            }
            if ((i64)c > 0) { lx(62, c, 9, 0, 0, 0, 0); lx(61, c, 0, 0, 0, 0, 0); }
        }
        else if (n == 56 || n == 57 || n == 58 || n == 435) {
            if (n == 56) a[1] = 0;                    /* clone: the child keeps our stack */
            /* A child that ends with a stop signal as its exit signal stops
             * the fuzzer (SIGSTOP, SIGTSTP, SIGTTIN, SIGTTOU), as on Linux,
             * and the shell waits for a program nobody continues. */
            if (n == 56 && (a[0] & 0xff) >= 19 && (a[0] & 0xff) <= 22) a[0] = (a[0] & ~0xffUL) | 17;
            lx_fork(n, a[0], a[1], a[2], a[3], a[4]);
        } else lx(n, a[0], a[1], a[2], a[3], a[4], a[5]);
        done++;
        /* Reap the children that have ended (forks exit at once), or they
         * fill the process table and every later fork fails. */
        if (i % 8 == 0) while ((i64)lx(61, ~0ul, 0, 1, 0, 0, 0) > 0) {}
    }
    /* Reap the children (forks exit at once; spawned programs soon). */
    while ((i64)lx(61, ~0ul, 0, 0, 0, 0, 0) > 0) {}
    say("sysfuzz: seed "); say_num(seed); say(" made "); say_num(done);
    say(" calls, skipped "); say_num(skipped); say("\n");
    return 0;
}
