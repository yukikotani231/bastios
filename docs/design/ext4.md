# ext4

`mount -t ext4 SOURCE DIR` (also `ext2`, `ext3`) mounts an ext4 file system
for reading and writing (`-o ro`: only for reading). The source is an image in a file (in memory or under
`/disk`), a loop device, or a partition of a disk that BastiOS leaves alone
(`/dev/sda1`, see `src/lxsd.bastio`).

Until December 2026 a mount copied the whole image into in-memory files.
That limited it to 32,768 files of at most 1 GiB, needed the memory for all
of them, and could never have written anything back. Now nothing is copied:
a lookup, a read or a listing brings in the blocks it needs, and a change
goes to the device through the file system's own journal, so a power cut at
any moment leaves a file system that is whole.

## Where things are

| File | What it knows |
| --- | --- |
| `src/ext4.bastio` | The format: superblock, group descriptors, inodes, extent trees and block maps, directories. It does not know where the bytes are: `xd_read` gives them |
| `src/ext4j.bastio` | The journal: the running transaction, checksums, commit, replay |
| `src/ext4w.bastio` | Changes: taking and freeing blocks and inodes, growing and cutting files, directory entries, and the operations made of them |
| `src/extfs.bastio` | The kernel's side: reading and writing the device of a mount, mounting, and what the file layer asks |
| `src/fs.bastio` | Asks `ex_at` whether a name lies on an ext4 mount, and calls `src/extfs.bastio` for handles from `EX0` on |
| `src/lxmount.bastio`, `src/lxns.bastio` | `mount` and `umount2`; over a directory of `/disk`, a directory in memory is made, mounted on, and bound over the target |

- **Mounts.** Up to 8 at once. A mount has a row of `ExtFs.tab` with its
  checked geometry, and a mount slot on an in-memory directory like a tmpfs,
  which is what `/proc/mounts`, `statfs` and the read-only checks go by. The
  image's file is held open while it is mounted, and opening it for writing
  is `EBUSY`.
- **Block cache.** 512 slots of 4 KiB (4,096 on a machine with 512 MiB or
  more), shared by all mounts, made at the first mount. A slot that was asked for
  less than 64 blocks ago is not given away, so a function may hold on to a
  slot number while it reads a few other blocks.
- **Inodes.** The file layer names files by number. An inode gets a row of
  the inode table (`EX0` + the row is its handle) at its first lookup and
  keeps it until the unmount. Listing a directory gives out no rows: the type
  and inode number come from the directory entry.
- **Names.** A lookup walks the directories linearly, also those with a hash
  tree (whose interior nodes read as empty entries). A table of 2,048 recently
  found names says where an entry was last; the entry is checked before it is
  believed.
- **File pages.** Files on an ext4 mount use the page cache as files on
  `/disk` do, so programs run from it and `mmap` works.

`stat` gives the inode number of the file system itself, and a device number
of its own for each mount.

## Writing

**An operation** (`create`, `unlink`, `rename`, `write`, ...) changes blocks in
the cache. First it makes sure that the running transaction has room for
everything it may change (`x4_begin`) and that there are blocks enough
(`x4_space`), so that after it has begun only a failing or damaged disk can
stop it. If that happens, `x4_fail` throws the whole transaction away and the
mount takes no more writes (`EROFS`, and `ro` in `/proc/mounts`): the disk
keeps what the last commit left. That transaction can hold changes of other
programs from the last seconds; `fsync` reports them as `EIO`.

**A transaction** gathers operations until 5 seconds have passed, `fsync`,
`sync` or `umount` asks, or the journal or the cache would become too full.
The commit is:

1. file data goes to its place, copies of the changed metadata blocks go to
   the journal; flush;
2. the commit block and the journal's superblock; flush;
3. the metadata goes to its place.

That is Linux's `data=ordered`: metadata never points to blocks whose data was
not written. What `fsync` promised is there after a cut, a rename over a file
leaves the old or the new one, and changes that were not committed are gone as
a whole. A freed block is used again only when the transaction that freed it
is safe. So no revoke records are needed when writing; they are obeyed when a
journal of Linux is replayed.

**Mounting** replays the journal if there is something in it (also for `ro`,
as Linux does), then removes the files that were still open without a name
when the power went (the orphan list).

**What is kept right:** all checksums (`metadata_csum`, `gdt_csum`, and
those of the journal, versions 1 to 3), free counts, link counts, `i_blocks`,
times with nanoseconds, the flags of the superblock. A directory with a hash
tree loses the tree when a name is added (its blocks stay valid leaves, as
with a kernel that has no `dir_index`), and `e2fsck -D` builds it again.
Files of ext2 and ext3, with block maps, are written too.

**The disk's writes.** An image in a file is written through that file: in
memory, where every page is allocated at mount so that a commit cannot run
out of memory, or on BastiOS's own disk, whose file system keeps the order
of writes within a file. A partition is written with commands and cache
flushes of its own; a block that is not aligned to 4 KiB of the disk goes a
sector at a time and is slow.

## What is refused

A mount fails with `EINVAL` when the superblock is damaged or names a
feature that would make reading wrong: a journal that must be replayed but
is damaged, inline data, encryption, bigalloc clusters, `meta_bg`,
`casefold`, large extended attributes in inodes. It fails with `EBUSY` when
the device is mounted already. Extended attributes, ACLs and quotas are not
shown; files keep those they have.

Writing is refused (`EROFS`, after which `mount(8)` tries again read-only)
for a file system that Linux found errors in, one without a journal that was
not unmounted, one whose checksums are wrong, and those with a feature that
the code does not keep right: `quota`, `project`, `bigalloc`, `mmp`,
`sparse_super2`, `fast_commit`, `verity`, an external journal, a journal of
less than 256 blocks. An ext2 file system has no journal: it is marked as in
use while it is mounted, and after a power cut `e2fsck` has to repair it.

## What is proved

As everywhere in the kernel, that no access is out of bounds. Here that
means: a block of the cache is only read through `x8`, `x16` and `x32`,
which check the offset, and the numbers an image holds are checked before
they are multiplied (`Ext`, `Run`), so no product overflows. Every loop over
a count from the image has a bound in the code. A damaged image can give
wrong files or errors; it cannot make the kernel read other memory or loop
for ever.

Not proved: that the files shown are the ones Linux would show. That is
tested:

- `user/mext4.c` in `make test` compares every file, link and hole of three
  images made by `mke2fs` (ext4 with 4 KiB blocks, ext4 with 1 KiB blocks,
  ext2 with block maps) with what was put in them, reads through 100 images
  with bytes changed at random, and mounts two partitions of a disk that is
  not BastiOS's own.
- `mext4 write` makes, changes, renames and removes files of every kind on
  images in memory and on the disk and on two partitions, fills one until
  `ENOSPC`, and finds everything after a new mount. `e2fsck -fn` then has to
  find nothing. The same program passes on Linux's ext4.
- `test/ext4host.bastio` is the same source built as a program for the build
  machine. `test/ext4_test.py` lets it run random operations on seven kinds
  of file system, compares the result with a model and `e2fsck`, replays
  journals that Linux's tools wrote, and cuts the power at random places in
  the log of its writes, with those after the last flush reordered or torn.
- `test/ext4crash.py` does the same to the kernel: QEMU logs what the drive
  sees while `mpc sync` works, and of every cut `e2fsck` must make a clean
  file system with everything in it that an `fsync`, `sync` or rename had
  promised. Some are mounted by the kernel again.

## Not done

- Reading ahead and gathering writes: a large file moves a block at a time.
- Sleeping while a partition reads or writes: the kernel waits for the disk
  with its lock held, so a large commit stops every other program for as long
  as the disk takes.
- `fallocate` setting blocks aside, extended attributes, access times, a hash
  tree for large new directories.
- Rows of the inode table are not taken back before the unmount, so one
  mount can look up at most 262,144 different files.
- An image inside an ext4 mount cannot be mounted.
