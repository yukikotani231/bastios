// BastiOS's two system slots (docs/updating.md), added to Limine for the
// installed disk. The global option `boot_state: SECTOR` names the first
// sector of the boot state partition of the boot disk. The state says which
// slot is known to work and whether the other one holds a new system to try.
// A try is taken off the count, on the disk, before the new system is
// started, so one that never comes up is started a bounded number of times
// and then no more. Slot a is the first menu entry and slot b the second.
#include <stdint.h>
#include <lib/abstate.h>
#include <lib/bootstate.h>
#include <lib/config.h>
#include <lib/libc.h>
#include <lib/misc.h>
#include <lib/part.h>
#include <lib/print.h>
#include <drivers/disk.h>
#if defined (UEFI)
#  include <efi.h>
#endif
#if defined (__x86_64__) || defined (__i386__)
#  include <sys/cpu.h>
#endif

static bool trying = false;

static bool read_copies(struct volume *disk, uint64_t lba, struct bootstate *s) {
    for (int i = 0; i < BS_COPIES; i++) {
        if (disk_read_sectors(disk, &s[i], lba + i * BS_COPY_SECTORS, 1) != DISK_SUCCESS) {
            memset(&s[i], 0, sizeof(s[i]));
        }
    }
    return bs_pick(&s[0], &s[1]) >= 0;
}

size_t abstate_select(size_t entry) {
    static struct bootstate s[BS_COPIES], back;

    char *where = config_get_value(NULL, 0, "BOOT_STATE");
    if (where == NULL || boot_volume == NULL || boot_volume->pxe) {
        return entry;
    }
    uint64_t lba = strtoui(where, NULL, 10);

    struct volume *disk = boot_volume;
    while (disk->backing_dev != NULL) {
        disk = disk->backing_dev;
    }
    if (lba == 0 || disk->sector_size != sizeof(struct bootstate)) {
        return entry;
    }

    if (!read_copies(disk, lba, s)) {
        return entry;
    }
    int cur = bs_pick(&s[0], &s[1]);
    if (s[cur].trial == BS_NONE || s[cur].trial == s[cur].good || s[cur].tries == 0) {
        return s[cur].good;
    }

    // Take the try off the count first. A disk that does not keep the new
    // count would start the new system for ever: then it is not started.
    int old = 1 - cur;
    s[old] = s[cur];
    s[old].seq++;
    s[old].tries--;
    s[old].crc = bs_crc(&s[old]);
    if (disk_write_sectors(disk, &s[old], lba + old * BS_COPY_SECTORS, 1) != DISK_SUCCESS
     || disk_read_sectors(disk, &back, lba + old * BS_COPY_SECTORS, 1) != DISK_SUCCESS
     || memcmp(&back, &s[old], sizeof(back)) != 0) {
        return s[cur].good;
    }

    trying = true;
    return s[cur].trial;
}

void abstate_panic(void) {
    if (!trying) {
        return;
    }
    print("The new system does not start; restarting.\n");
    pit_sleep_and_quit_on_keypress(5);
#if defined (UEFI)
    if (!efi_boot_services_exited) {
        gRT->ResetSystem(EfiResetCold, EFI_SUCCESS, 0, NULL);
    }
#endif
#if defined (__x86_64__) || defined (__i386__)
    outb(0xcf9, 0x02);
    outb(0xcf9, 0x06);
    outb(0x64, 0xfe);
#endif
}
