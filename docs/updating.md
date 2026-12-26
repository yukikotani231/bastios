# Updating an installed system

A machine that BastiOS was installed on ([install.md](install.md)) has two system
slots, `a` and `b`. Each holds a complete kernel, which carries BastiOS's own
programs too. One slot runs. An update goes to the other one, is tried at the
next start, and becomes the one to start only once somebody, or something,
says that it works. If it never comes up, the machine goes back to the old one
by itself.

Alpine Linux under `/disk/a` and everything else on the BastiOS file system is
shared by both slots. `apk upgrade` updates Alpine; `bstboot` updates BastiOS.

## Using it

Make the update file on the build host:

```sh
make update            # build/bastios-update.bup, named after `git describe`
```

Get it to the machine (`wget`, `scp`), then in a root shell there:

```sh
bstboot update /disk/bastios-update.bup     # or `-` for the standard input
reboot -f
bstboot                                     # which slot runs, and what each holds
bstboot confirm                             # it works: start it from now on
```

- Until `bstboot confirm`, every start of the new system uses up one of three
  tries. After the third, the old system starts again and `bstboot` says that
  the new one `did not come up`.
- `bstboot rollback` starts the other slot from the next start on, for a system
  that was confirmed too early.
- The menu of the boot loader still offers both slots by hand.

`bstboot update` refuses to run on a system that is itself still on trial: the
slot it would write is the only one known to work.

## What a power cut can do

Nothing, at any moment. The writes are ordered so that the old system stays
the one to start until all of the new one is on the disk:

1. The boot state says that the other slot holds nothing.
2. The other slot is written, read back, and compared with the SHA-256 in the
   update file. Each block is on the disk, past the drive's cache, before the
   next is sent.
3. The boot state says to try the other slot.

The boot state is one sector with a checksum, kept twice. A change writes the
older copy, so a change that is cut off leaves the newer one, which still
checks out. The boot loader takes a try off the count, and reads it back, before
it starts a new system. A disk that does not keep the new count gets the old
system. The running slot is never written: the kernel refuses to.

## How it works

- The disk's partitions are in [install.md](install.md). Each slot is a FAT16
  volume with `/bastios.elf`. The update file is an image of such a volume with
  a header (`tools/mkupdate.py`).
- The boot loader is Limine with a small addition (`boot/limine-ab`), built from
  Limine's sources by `make installer`, because Limine never writes to a disk. It
  reads the boot state and picks the menu entry. When a new system's kernel
  cannot even be loaded it restarts the machine instead of waiting for a key.
- The menu passes `slot=a` or `slot=b` to the kernel. `bstboot` reaches the
  slots and the boot state through further operations of the BastiOS system call
  `bstdisk` (`src/lxbootslot.bastio`), for root only.

## What is proved and what is trusted

Proved, as for all of the kernel: the new system call is memory safe. The
bounds it keeps to (inside the three partitions, never the slot in use) are
plain checks in `lx_bootslot`, tested and not proved.

Trusted: the boot loader with its addition, `bstboot`, and the tools that make
the update. The update file's checksum finds damage, not forgery. There is no
signature, so take updates only from a place you trust.

## What it does not do

- A new kernel that hangs without restarting the machine needs the reset button
  (or a power cycle) to fall back.
- The boot loader and its menu are not updated. Nor is the partition layout: a
  disk installed before there were slots has to be installed again.
- An update must not change the file system's format in a way the previous
  version cannot read, or going back would find no files.

## Testing

`test/bootslot_test.py` checks the boot loader's half, under BIOS, 64-bit and
32-bit UEFI. `test/update_test.py` runs updates on the real kernel, with a new
system that hangs, damaged update files, and power cuts at random moments
(`--cuts N`).
