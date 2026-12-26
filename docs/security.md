# Users, permissions and isolation

This page says what BastiOS enforces between users and between processes
today, what it does not, and what is planned. It is an audit of the code,
not a promise: each line names the file that does the work. Keep it true
when you change any of them.

## The model

BastiOS has Linux's model of users: a process has real, effective, saved
and file-system user and group ids, and up to `NGROUPS_KEPT` (16)
supplementary groups (`src/lxcred.bastio`, row words `F_UID` ..
`F_GROUPS` in `src/proc.bastio`). Effective user 0 ("root") is the only
privilege on the machine; where Linux asks for a capability, BastiOS asks
for root that has not dropped that capability (`cap_has`,
`src/lxcap.bastio`). The mapped root of a user namespace holds
capabilities over what that namespace owns and nothing outside it
(`ns_cap_over`). The ids kept in the process table are always the
machine's; a user namespace changes only how they are shown and named.

Everything starts as root. The kernel's first program, the native shell,
runs with every id 0, and so does anything it starts. A process becomes
unprivileged by calling `setuid` (or `setresuid` and friends) itself, by
running a file whose set-user-ID bit names another owner, or through
BusyBox's `login` and `su`.

## Users and passwords

`/etc/passwd`, `/etc/group` and `/etc/shadow` (`files/`, built into the
kernel) name root, bin, daemon and nobody, and the group disk. `/etc/shadow`
is `0600`; root has no password until `passwd` sets one, and the others
cannot log in. `/root` is root's home (`0700`), `/home` holds everyone
else's.

With a disk, `/etc`, `/root` and `/home` are symbolic links to
`/disk/etc`, `/disk/root` and `/disk/home` (`install_files`,
`src/main.bastio`), so users, passwords and homes survive a reboot. The
first boot that finds no `/disk/etc` makes it and copies the built-in
files there; later boots keep what is on the disk (a built-in file that
is missing there is copied again). The disk file system keeps modes and
owner ids up to 2^24. Without a disk the three are directories in
memory, filled afresh at each boot.

BusyBox's `adduser`, `addgroup`, `deluser`, `delgroup`, `passwd`,
`chpasswd`, `su`, `login`, `id` and `whoami` are built in (`/bin/NAME`).
New users get ids from 1000, and passwords are hashed with SHA-512 by
BusyBox's own `crypt`. From the native shell, `ash` then `login` (or `su
NAME`) starts a session as another user.

With the boot option `login` (the third boot menu entry, or `-append
login` under QEMU's own loader), the console runs BusyBox's `login`
instead of the native shell, and the kernel starts a new one whenever the
last has ended, as init restarts a getty (`relogin`, `src/main.bastio`):
logging out brings the prompt back. As BusyBox's `login` does, an
unanswered prompt gives up after 60 seconds and a new one appears.

`/bin/su` and `/bin/passwd` are set-user-ID root, as on a system where
BusyBox is installed set-user-ID: running either starts BusyBox with
effective user 0 (`exec_ids`, `src/lxperm.bastio`; `bin_suid`,
`src/lxproc.bastio`), and BusyBox, built with `CONFIG_FEATURE_SUID`, drops
root at once unless the applet its `argv[0]` names needs it. So `/bin/su`
run under another name gets nothing, and every other `/bin/NAME` runs with
the caller's ids. That puts BusyBox's `su`, `passwd` and its start-up code
in the trusted base for this.

Memory is isolated by construction: each process has its own address
space (`src/space.bastio`), and the proofs show the kernel reads and
writes a process's memory only through that process's own page tables
(`src/usermem.bastio`). Pages are shared only where a process asked for
it: `MAP_SHARED` memory with its own children, a `MAP_SHARED` file
mapping with everyone who maps the same file, and SysV shared memory with
whoever its mode admits.

## What is enforced

| Area | Rule | Where |
|---|---|---|
| Changing ids | `setuid`, `setgid`, `setreuid`, `setregid`, `setresuid`, `setresgid`, `setfsuid`, `setfsgid`: root sets anything, anyone else moves only between the ids it holds. `setgroups` is root's. | `src/lxcred.bastio` |
| Files | open, `execve`, `truncate` and `access` check the mode bits; every directory on a path needs search permission; making, removing and renaming names need write and search permission on the directory; a sticky directory keeps others' names; `chmod` and `utime` with times are the owner's; `chown` is root's, or the owner's to one of its groups, and clears the set-ID bits; new files belong to their maker and take the umask; a set-group-ID directory passes its group on. Root passes every check, but runs only files with an execute bit. | `src/lxperm.bastio` |
| Set-ID programs | `execve` of a file with the set-user-ID (set-group-ID) bit runs it with its owner's user (group) id. The bits are ignored in a loop-mounted image and on a `nosuid` mount (also for a file run by a descriptor opened there), under `no_new_privs`, when the caller's user namespace does not map the file's owner and group, while the caller shares its root and working directory with another process (`CLONE_FS`), and while a process that could not trace root's traces it. Such a program starts with `AT_SECURE` set, is not dumpable, and loses its parent-death signal. | `exec_creds`, `exec_may_gain`, `src/lxperm.bastio` |
| Signals | `kill`, `tkill`, `tgkill` and `rt_sigqueueinfo` need root, or the sender's real or effective user id to match the target's real or saved one; `SIGCONT` reaches any process in the sender's session. The exit signal `clone` names goes only to the parent that chose it, while it runs the same program; a sibling, a new parent or a new program on either side makes it `SIGCHLD`. | `may_signal`, `src/lxsig.bastio`; `xsig_exec`, `src/lxthread.bastio` |
| Waiting | `wait4` and `waitid` reach only the caller's own children. | `src/lxproc.bastio` |
| Other processes | `prlimit64` and `setpriority` change another user's process only as root; `setpgid` moves only a child in the caller's session that has not run `execve`; `readlink` of `/proc/PID/exe`, `cwd`, `root`, `ns/*` and `fd/N` needs the right to look into the process (next line; `EACCES`). | `lx_prlimit`, `src/lxrlimit.bastio`; `lx_setpriority`, `src/lxprio.bastio`; `lx_setpgid`, `src/lxmisc.bastio` |
| Looking into a process | One rule, Linux's `ptrace_may_access`, for `ptrace`, `process_vm_readv` and `writev`, `pidfd_getfd`, `kcmp`, `perf_event_open` and the `/proc/PID` files that tell of memory, layout, environment and descriptors. The caller needs `CAP_SYS_PTRACE` over the target's user namespace; or its own ids must be all of the target's (real, effective, saved), the target must be dumpable and must hold no capability the caller lacks. A process stops being dumpable when it changes its effective or file-system ids, when it starts as a set-ID program, or by `prctl(PR_SET_DUMPABLE, 0)`; an ordinary `execve` makes it dumpable again. A process under Landlock reaches only processes under the same rules or more. | `pt_may`, `src/lxpidfd.bastio`; `ll_within`, `src/lxlandlock.bastio` |
| User namespaces | Anyone may make one, as on Linux. Writing `uid_map` and `gid_map` more broadly than one's own id takes privilege of both the writer and the process that opened the file, so a set-user-ID program given the file as its output writes nothing. A process whose threads or whose root directory (`CLONE_FS`) are shared cannot enter a new one. | `um_write`, `src/lxuser.bastio`; `ns_may_join`, `src/lxnsk.bastio` |
| Mount namespaces | A mount namespace made in a new user namespace gets its mounts locked, as on Linux: its root may not unmount them, move them away, remount them with fewer restrictions (`EPERM`), bind what a mount covers without the cover (`EINVAL`), or reach it with `pivot_root`. A bind mount takes the `ro`, `nosuid`, `nodev` and `noexec` of the mount it is made from. A new `proc` or `sysfs` is refused where a mount hides part of the one in sight. A file or directory descriptor keeps the restrictions of the mount it was opened through, for `fchmod`, `fchown`, `futimens`, the attribute calls, `mmap(PROT_EXEC)` and `/proc/self/fd/N`. A mount point cannot be removed or renamed (`EBUSY`). The files of `/proc/sys` and `/sys/fs/cgroup` cannot be written through a read-only mount (`EROFS`), which is how a container runtime keeps its container's root from changing the host. | `ns_lock`, `me_unlocks`, `ns_may_show`, `src/lxns.bastio`; `fd_ro`, `src/lxperm.bastio` |
| Overlay mounts | The layers are found with the mounter's own permissions, the upper directory must be the mounter's and in a writable mount, and a file is copied up only if its owner and group have ids in the mounter's user namespace (`EOVERFLOW`) and the upper directory still belongs to it. | `ovl_push`, `ovl_may_in`, `src/lxns.bastio` |
| Netlink | A request that changes interfaces, addresses, routes, nf_tables, IPsec or WireGuard needs `CAP_NET_ADMIN` over the network namespace of the socket, not of the caller; sent without an address, of the socket's opener too, so a set-user-ID program that inherits a socket lends it nothing. An nf_tables batch without its end message changes nothing. | `nl_admin`, `src/lxnetlink.bastio`; `nf_abort`, `src/nft.bastio` |
| SysV IPC | message queues, semaphores and shared memory check their mode bits, the group bits for a process whose file-system group or a supplementary group is the set's; `IPC_SET` and `IPC_RMID` are for the owner, the creator or root; `SHM_LOCK` is root's, or the owner's under a nonzero `RLIMIT_MEMLOCK`. | `ipc_may`, `ipc_owner`, `src/lxipc.bastio` |
| The system | `reboot`, `mount`, `umount2`, `sethostname`, `setdomainname`, `settimeofday`, `clock_settime`, `adjtimex` and `clock_adjtime` (when they change something) are root's; device nodes cannot be made at all. | `src/linux.bastio`, `src/lxmount.bastio`, `src/lxsys.bastio`, `src/lxevent.bastio` |
| Shared file mappings | `mmap` refuses a writable `MAP_SHARED` mapping of a file opened without write permission, and `mprotect` refuses to make one writable later (`EACCES`). Only a file opened for writing is mapped through the page cache's own pages; from a read-only descriptor, a shared mapping is a copy, so even a mapping `mprotect` cannot see (past the `MAP_N` recorded per process) changes no one else's view of the file. The cost: such a mapping does not see later writes to the file. | `lx_mmap`, `src/linux.bastio`; `map_no_write`, `src/lxmem.bastio` |
| Unix sockets | `bind` to a path makes a socket file there, with the checks for making any file (write and search permission on the directory) and the umask; `connect` needs write permission on that file, so its mode, owner and group say who may connect. `connect` finds the socket by the file itself, so a renamed socket file or another hard link to it still leads there. | `ux_mkfile`, `ux_may_connect`, `src/lxunix.bastio` |
| Descriptors | A descriptor gives the access its `open` asked for, for devices and `/proc` files as for files: writing one opened `O_RDONLY`, or reading one opened `O_WRONLY`, is `EBADF`. `O_PATH` gives none: no reading, writing or `ioctl`. | `ofd_access`, `src/lxfd.bastio`; `rw_early`, `src/linux.bastio` |
| Shared tables | Open files, processes, sockets, terminals, namespaces, keys and the like come from tables of fixed size that all users share. The last eighth of each is given only to a process with `CAP_SYS_RESOURCE`, so what ordinary users and containers use up does not keep root from logging in and ending them; there are no other per-user shares, so one user can still crowd out another. `RLIMIT_NPROC` counts threads and `vfork` children as well as forked ones. Descriptors in flight over a unix socket that nobody can receive are closed. | `grant`, `src/lxcap.bastio`; `nproc_check`, `src/lxrlimit.bastio`; `ux_cycles`, `src/lxunix.bastio` |
| Devices | Each device has the owner, group and mode Linux gives it, and `open` checks them. `/dev/null`, `zero`, `full`, `random`, `urandom`, `tty` and `ptmx` are everyone's. The keyboard's and the mouse's events are for root and group input (23), `/dev/fb0` for group video (27), the sound card for group audio (18), the serial port for group dialout (20), the loop devices for group disk (6): a loop device reads and writes whatever file it is bound to. `/dev/rtc0` and `/dev/console` are root's. `/dev/tty` opens the console only for a process that may open it or has it open. There are no raw disk or memory devices. | `dev_may`, `tty_open`, `src/lxfd.bastio`; `dev_mode`, `src/lxdev.bastio` |
| Terminals | `/dev/pts/N` belongs to the user who opened its master, `rw--w----` with group tty; `chown` and `chmod` change that, as an SSH server does for the user who logs in. Only a session leader without a terminal takes one (`TIOCSCTTY`), and only one no other session has; the foreground group is one of the session's (`TIOCSPGRP`), and the signals of `^C` and the like reach only that session. When the leader ends, the terminal is free. | `pty_take`, `pty_front`, `pty_signal`, `src/lxpty.bastio` |
| Extended attributes | `user.` attributes need read permission on the file, `trusted.` ones are root's to see and set, `security.` ones the privileged's to set. | `xa_get`, `xa_set`, `src/lxxattr.bastio` |
| Address space layout | Each `execve` draws 128 bits from the `/dev/urandom` generator. They become the 16 bytes `AT_RANDOM` points at (what libc takes its stack-protector canary and pointer guard from), and they move the layout, as Linux's `kernel.randomize_va_space` does. Level 1: the stack (up to 512 KiB down, in steps of 16 bytes), the top of the mmap area and the dynamic linker (up to 64 GiB down), and a position-independent program (up to 16 GiB up). Level 2, the default: the program break too (up to 32 MiB above the image). Level 0, or `personality(ADDR_NO_RANDOMIZE)` (kept across `execve`), turns it off. A fixed-address program (`ET_EXEC`) cannot move. | `layout_rnd`, `src/lxdev.bastio`; `load_image`, `src/proc.bastio`; `init_stack`, `src/elf.bastio` |
| Other users' layout | `/proc/PID/maps`, `smaps`, `smaps_rollup`, `auxv`, `environ`, `fdinfo`, `mem` and `io` of a process open (`EACCES`) only for a process that may look into it. A descriptor opened before the process ran another program reads as empty afterwards, so it does not tell a set-user-ID program's layout. | `proc_secret`, `src/lxprocfs.bastio`; `lx_open_tail`, `src/lxfd.bastio` |
| Ports | binding a UDP or TCP port below 1024 is root's (`EACCES`). | `may_bind`, `src/lxsock.bastio` |
| Native calls | Any program can raise `int 0x80`, the native ABI (`src/syscall.bastio`), a Linux program included. Its file, network, power and reboot calls check no permissions, so they are for root with every capability only. Everybody else may make the calls that touch nothing of anyone else's: starting and waiting for its own children (which keep its ids), yielding, its pid, `SYS_INFO`'s counters, the process list, `SYS_KILL` of a process `may_signal` allows, and console I/O for a process that has the console open. A Linux process in a namespace or root directory of its own, under a seccomp filter or under Landlock, may make none but `SYS_EXIT`: they would lead out of its sandbox. Everything else gives `NO_RESULT`. | `native_allowed`, `native_confined`, `src/syscall.bastio`; `spawn`, `src/proc.bastio` |

The proofs state some of these as properties of the functions that decide
them: `native_allowed` proves that a process that is not root gets no
call past `SYS_KILL`, and `may_bind` that a port below 1024 is bound only
by root. The rest are checked by tests, not proved: `test/compat/progs/t_cred.c`,
`t_perm.c`, `t_sysv.c`, `t_isol.c`, `t_privesc.c`, `t_mntlock.c`,
`t_nlpriv.c` and `t_devperm.c` drop to nobody and try each rule.

## Not done

Known gaps, most serious first.

1. **Login is a boot option.** By default the console starts in the
   native shell as root (the tests drive it). With the boot option `login`
   it starts BusyBox's `login` instead (see "Users and passwords"), as
   the third boot menu entry does.
2. **Native processes.** The native shell and the programs it starts run
   as root, and `SYS_SPAWN` starts any built-in program; that is safe only
   because a process that is not root cannot gain anything by it (the
   child keeps its ids). Native sockets are global indices with no owner,
   so root processes can reach one another's.
3. Smaller ones: `/dev/tty` in a process with no pty for a terminal
   opens the console for root and for a process that has the console open,
   as the console has no session of its own yet (on Linux it is `ENXIO`
   without a controlling terminal); names of unix
   sockets in the abstract namespace (a leading 0 byte) have no
   permissions, as on Linux.
4. Not implemented, so not a hole: `iopl` and `ioperm`, and `swapon` all fail (`ENOSYS` or missing); `syslog` answers but the kernel keeps no log. (`chroot` and
   `pivot_root` exist: `chroot` needs root, `pivot_root` works on a mount
   namespace's own mounts.) `process_vm_readv`,
   `process_vm_writev`, `pidfd_getfd`, `kcmp` and `ptrace` reach another
   process as "Looking into a process" above says; there is no Yama ptrace
   scope on top of that, and the names in `/proc/PID/fd` can be listed by
   anyone (what they lead to cannot). A process of the machine's root
   keeps its rights over the machine when it enters a user namespace of
   its own, where Linux takes them away. A root process that has
   dropped `CAP_DAC_OVERRIDE` or `CAP_FOWNER` still passes the permission
   checks on files. `fchmod` and `fchown` on a
   file of an overlay's lower layer that was opened for reading change the
   file in the lower layer, where Linux copies it up first. A tracer cannot
   give a tracee a kernel address, a segment or the trap flag: the entry to
   user mode (`boot/boot.S`) takes only the general registers, rip, rsp,
   the arithmetic flags, the trap flag (which a user program may set itself)
   and the fs base from the saved context, and checks rip, rsp and the fs
   base are user addresses.

## Memory protections: where they stand

What the page tables enforce for a user process, and what they do not.

- **Layout.** Randomized as the "Address space layout" row says, with
  fewer bits than Linux has: the stack moves by 15 bits, the mmap area by
  24 bits of pages (the window is 8 TiB, Linux's is 128 TiB). The vDSO
  page still lies at a fixed place just under the stack, and so does the
  first part of the window (a non-PIE program).
- **No execute (NX) and W^X, on x86-64.** `EFER.NXE` is set on every
  processor (`boot/boot.S`, `boot/ap.S`). Whether a page can run is decided
  when its page-table entry is made, in bastiolang's prelude: a page mapped
  writable (`pt_put_frame`, `pt_put_shared` with `w`) gets the no-execute
  bit, a read-only one does not, and `pt_set_access` leaves the bit alone.
  So the stack, the heap, anonymous mappings, a program's data and bss, and
  every page fork shares copy-on-write cannot run code. `PROT_EXEC` is
  honoured: `mmap` and `mprotect` map the page again with the bit its new
  protection wants (`l2_protect`, `src/lxmem.bastio`), so a JIT that writes
  code and then `mprotect`s it executable works, and `PROT_READ|PROT_WRITE`
  after that stops the code again. The pages of an executable segment are
  made executable after the image is copied in (`exec_pages`,
  `src/elf.bastio`). What is not enforced yet:
  - A page that is both writable and executable (a program asking for
    `PROT_WRITE|PROT_EXEC`, the flat images of the built-in programs) is
    marked in the page bitmap (`XPAGE`, `src/pages.bastio`), because the
    entry cannot be asked; fork (copy-on-write or copying) and the copy a
    write makes keep it. `mremap` of such a page drops the execute right.
  - A program's text is not made read-only (only the pages shared from the
    page cache are), and read-only data in shared pages can run code.
  - The AArch64 port and the native backends do not set the bit.
- **SMEP and SMAP: not needed.** The kernel runs on its own page table
  and loads it on every entry from user mode (`trap_alias`); the user
  pages are not in it. A kernel jump to user code, or a kernel read of a
  user address the kernel was not asked to read, finds nothing mapped.
  The kernel reads and writes a process's memory only through that
  process's own tables (`src/usermem.bastio`, proved).
- **The kernel's own pages.** The kernel image and RAM are mapped by
  1 GiB pages, read-write and executable. A write through a kernel bug
  could change kernel code. The proofs say the kernel makes no such write;
  this would be a second line.

## Speculative execution

- **Meltdown:** the kernel runs on its own page table and loads it on every
  entry from user mode (`trap_alias`, KPTI), so user code finds no kernel
  memory mapped to read speculatively. Kept on purpose (Yuki's decision of
  2026-10-23).
- **Spectre v2 (branch target injection):** the kernel and `boot/` are built
  with retpolines (`-mindirect-branch=thunk -fno-jump-tables`,
  `RETPOLINE` in the `Makefile`; no thunk on `ret`, which would cost a
  quarter of a system call's time for a leak only Retbleed-class CPUs have), and the two indirect jumps in `boot/boot.S`
  that a trap or a return to user mode reach (`trap_alias`, `bst_cpu_enter`)
  are retpolines written out by hand. So a branch target a user program
  trained does not choose where the kernel runs. When a processor starts running another process's page table it issues an
  IBPB (`bst_cpu_enter`, if `CORE_IBPB`: CPUID reports IA32_PRED_CMD), so one
  process cannot train the predictor against the next. The same switch fills the return stack buffer
  with 32 harmless entries. Not done: IBRS/STIBP.
- **MDS and its relatives:** `bst_enter_tail` runs `verw` just before `iretq`
  when the boot code found the CPU enumerates MD_CLEAR and does not say it is
  immune (`MDS_NO`): `mds_verw` in `boot/smp.c`, kept per processor in
  `CORE_VERW`. A CPU that is immune pays nothing.
- **Spectre v1 (bounds check bypass):** not mitigated. The proofs show every
  index is in bounds, but a branch on a user-chosen value can still be
  mispredicted, and the kernel does not mask or fence after such branches.
  Retbleed, L1TF and the like depend on the processor and are not handled
  either; SMT is left on.

## Randomness

`/dev/urandom`, `/dev/random` and `getrandom` come from one ChaCha20 generator
(`src/lxdev.bastio`) with fast key erasure. Its pool takes the time-stamp
counter on every scheduler pass, the clocks at boot, a virtio-rng's 64 bytes
at boot if the machine has one, and, if the processor has RDSEED or RDRAND, 64
bytes at boot and one word every 4096 scheduler passes (`rng_hw_boot`,
`rng_stir`; `hw_random` in `boot/smp.c`). Without one of those two
hardware sources (a QEMU CPU model without them, an old processor, a virtual
machine without virtio-rng) the pool's early state rests on timing jitter and
the clock, which is an estimate of entropy and not a measured one. `test/rng_test.sh` boots with and without the instructions.
