# The page cache

`src/pcache.bastio` keeps one shared page per (file, page of the file) that
a `MAP_SHARED` file mapping has asked for. Every process that maps the same
part of the same file maps that one page, so their stores meet, and a futex
in it wakes across processes (`lx_futex` keys it by the physical page).

## Where it lives

- The cache is a field of the file layer (`Vfs.pc` in `src/fs.bastio`), so the
  file layer keeps it current on every path, native or Linux:
  - `vfs_write` copies the written bytes into the cached pages they cover;
  - `vfs_read` and `vfs_read_at` lay the cached bytes over what the file
    holds, so a store into a mapping is seen before it is written back;
  - `vfs_truncate` and `O_TRUNC` drop the pages past the end and zero the
    tail of the last one;
  - removing a file drops all of its pages, and so does making a new file
    in its place or mounting it as a loop image. Closing it does not.
- `read`, `write`, `sendfile` and `splice` fill the cache with the pages they
  touch, the last, partial page of a file included, and `read` and `sendfile`
  answer from it without going to the disk.
- `lx_mmap` (`src/linux.bastio`) maps the cached pages for a `MAP_SHARED`
  file mapping (`lx_map_file_shared` in `src/lxmem.bastio`), reading a page
  in on first use.

## What the proof covers and what it does not

The pages are bastiolang `Shared` references held in a level-1 page table
that no processor loads. The proof shows that the cache's reference and
every mapping's reference are each released exactly once (`drop_shared`),
that the kernel touches only the bytes it means to (`bytes_to_frame` and
`frame_to_bytes` bounds), and that every page is back in the pool at power
off (`pc_free`, checked by `make test`). The reference count itself is in the
prelude (`bst_shared_refs`), which is trusted, as for anonymous `MAP_SHARED`.

The proof does not show that the cache is coherent: that a cached page holds
the file's bytes plus the stores made since. That rests on the hooks above
being on every path that changes a file, and on the compat checks in
`test/compat/progs/t_mem.c`.

## Choices and gaps

- A handle (a RAM node, or a disk or loop slot) is named again once its file
  is removed. Its pages are dropped then, and again before a new file is made
  under the handle.
- The cache does not replace the file's own bytes: a mapping is still
  written back at `msync`, `munmap` and exit, as before.
- It holds at most half of the page pool and at most 1 GiB, and its table
  grows as it fills, so a small machine pays only for what it uses. Past an
  eighth of the pool it grows only while a quarter of memory is free
  (`pc_cap`). When less than an eighth is free, the next system call gives
  pages back until three sixteenths are, down to an eighth of the pool
  (`pc_excess`, `pc_balance`). A fault that finds no page takes 1024 pages from
  the cache, and then all it can, before any process is killed.
- A clock hand picks what goes: a page looked up since the hand last passed
  stays. A `MAP_SHARED` page goes last, and if a process still maps it, that
  process keeps it, but a later `mmap` of that part of the file gets a fresh
  copy (the next write-back reconciles the file).

## Measured cost

These figures are from when the cache served mappings only.

`make diskbench` (2 MiB written and read back in 4 KiB calls, three runs,
median ticks), on main before the change and with it, same host:

| Driver | write before | write after | read before | read after |
| --- | --- | --- | --- | --- |
| ATA | 216 | 192 | 41 | 46 |
| virtio | 141 | 120 | 16 | 15 |
| NVMe | 83 | 72 | 13 | 13 |
| AHCI | 66 | 74 | 13 | 13 |
| NVMe 4K | 76 | 75 | 13 | 17 |

The differences go both ways and are within the run-to-run spread (for
example, virtio writes on main ranged from 102 to 147 ticks), so the hooks
have no measurable cost on the native path. diskbench maps nothing, so it
never exercises the cache itself.
