# ext4

`mount -t ext4 SOURCE DIR` (also `ext2`, `ext3`) mounts an ext4 file system,
read-only for now. The source is an image in a file (in memory or under
`/disk`), a loop device, or a partition of a disk that BastiOS leaves alone
(`/dev/sda1`, see `src/lxsd.bastio`).

Until December 2026 a mount copied the whole image into in-memory files.
That limited it to 32,768 files of at most 1 GiB, needed the memory for all
of them, and could never have written anything back. Now nothing is copied:
a lookup, a read or a listing brings in the blocks it needs.

## Where things are

| File | What it knows |
| --- | --- |
| `src/ext4.bastio` | The format: superblock, group descriptors, inodes, extent trees and block maps, directories. It does not know where the bytes are: `xd_read` gives them |
| `src/extfs.bastio` | The kernel's side: reading the device of a mount, mounting, and what the file layer asks |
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

## What is refused

A mount fails with `EINVAL` when the superblock is damaged or names a
feature that would make reading wrong: a journal that must be replayed
(`needs_recovery`), inline data, encryption, bigalloc clusters, `meta_bg`,
`casefold`, large extended attributes in inodes. It fails with `EBUSY` when
the device is mounted already. Extended attributes, ACLs and quotas are not
shown.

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
- `test/ext4host.bastio` runs `src/ext4.bastio` on the build machine and
  prints the tree of an image.

## Not done

- Writing, and replaying the journal.
- Reading ahead: a large file is read a block at a time.
- Rows of the inode table are not taken back before the unmount, so one
  mount can look up at most 262,144 different files.
- An image inside an ext4 mount cannot be mounted, and nothing but a bind can
  be mounted on a directory of an ext4 mount.
