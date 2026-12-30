/* SPDX-License-Identifier: AGPL-3.0-or-later */
#define main engine_tests
#include "tests/test_nand.c"
#undef main

static int boot_ok;
static int unsupported;
const char *image_nand_check(int recovery_slot) {
    assert(recovery_slot);
    return unsupported ? "Unsupported NAND" : NULL;
}
static const char *probe_recovery(const struct image *file, int is_recovery) {
    assert(is_recovery && file->size == IMAGE_BYTES);
    return boot_ok ? NULL : "Invalid recovery boot files";
}
#define image_check_boot probe_recovery
#include "slot.h"

static void main_default(void) {
    reset();
    cmdline = "root=/dev/mtdblock_bbt_ro2";
    memcpy(ota.data[0], "ota:kernel ", 11);
}

int main(void) {
    char dir[] = "/tmp/disc-mtd4-XXXXXX";
    assert(mkdtemp(dir) && !chdir(dir) && !mkdir(CARD, 0700) && !mkdir(STATE_DIR, 0700));
    int fd = open(CARD "/" RECOVERY_IMG, O_CREAT | O_WRONLY | O_EXCL, 0600);
    memset(input, 0x5a, sizeof input);
    assert(fd >= 0 && write(fd, input, sizeof input) == sizeof input && !close(fd));
    unsigned char sha[32];
    char package[65];
    assert(!hash_block(input, sizeof input, sha));
    sha_text(sha, package);
    main_default();
    assert(offline_recovery(INSTALL, package));
    boot_ok = 1;
    assert(!offline_recovery(CHECK, package));
    unsupported = 1;
    assert(offline_recovery(INSTALL_AND_BOOT, package) && !root.erases[0] && !ota.erases[0]);
    unsupported = 0;
    assert(offline_recovery(INSTALL, "wrong hash"));
    cmdline = "root=/dev/mtdblock_bbt_ro4";
    assert(offline_recovery(INSTALL, package));
    cmdline = "root=/dev/mtdblock_bbt_ro2";
    battery = "40\n";
    assert(offline_recovery(INSTALL, package));
    battery = "78\n";
    assert(!symlink(RECOVERY_IMG, CARD "/disc-install.log"));
    assert(offline_recovery(INSTALL, package) && !unlink(CARD "/disc-install.log"));
    fd = open(REQUEST, O_WRONLY | O_CREAT | O_EXCL, 0600);
    assert(fd >= 0 && !close(fd) && offline_recovery(INSTALL, package));
    assert(install_state() == INVALID_REQUEST && !clear_request());
    memcpy(ota.data[0], "ota:kernel2", 11);
    assert(offline_recovery(INSTALL, package));
    assert(!main_opens && !ota.erases[0] && !root.erases[0]);

    /* Reject lookalikes and damaged padding. The genuine factory flag
     * must survive both a Recovery install and a stock restore untouched. */
    main_default();
    memset(ota.data[0], 0xff, B);
    memset(ota.data[0], ' ', 256);
    memcpy(ota.data[0], "ota:backup2", 11);
    assert(offline_recovery(INSTALL, package));
    ota.data[0][10] = ' ';
    ota.data[0][255] = 0;
    assert(offline_recovery(INSTALL_AND_BOOT, package));
    assert(!root.logical_reads && !root.erases[0] && !ota.erases[0]);
    ota.data[0][255] = ' ';

    /* Stock v18 saved through a bad-block gap, not raw partition bytes. */
    root.bad[0] = 1;
    memset(root.data[1], 0x31, B);
    memset(root.data[2], 0x31, B);
    memset(root.data[3], 0x31, B);
    memset(output, 0x31, sizeof output);
    assert(!hash_block(output, sizeof output, sha));
    sha_text(sha, expected);
    assert(!offline_recovery(INSTALL, package) && access(BACKUP, F_OK) && errno == ENOENT);
    char path[BACKUP_PATH], file[sizeof CARD + BACKUP_PATH], sidecar[sizeof file + 12];
    assert(!backup_find(BACKUP_RECOVERY, ".mtd", expected, path));
    snprintf(file, sizeof file, CARD "/%s", path);
    snprintf(sidecar, sizeof sidecar, "%s.sha256.txt", file);
    assert(!check_stock(file));
    assert(root.direct && !root.erases[0] && root.programs[1] && !ota.erases[0]);
    assert(!offline_recovery(INSTALL, package) && root.erases[1] == 1);
    assert(!rename(sidecar, CARD "/held"));
    assert(offline_recovery(RESTORE_STOCK, package) && root.erases[1] == 1);
    assert(!rename(CARD "/held", sidecar));
    /* A valid companion is not authority to replace the stock pin. */
    expected[0] ^= 1;
    assert(offline_recovery(RESTORE_STOCK, package) && root.erases[1] == 1);
    expected[0] ^= 1;
    assert(!offline_recovery(RESTORE_STOCK, package) && !ota.erases[0]);
    assert(!memcmp(ota.data[0], "ota:backup ", 11) && !ota.programs[0]);
    assert(!memcmp(root.data[1], output, B) && !check_stock(file));
    const enum fault errors[] = {MOUNTED, DIRECT_UNAVAILABLE, BAD_ON_ERASE,
        FAILED_VERIFY, SHORT_PROGRAM, LOGICAL_DAMAGE, LOGICAL_ECC, MEDIA_DAMAGE};
    for (unsigned i = 0; i < sizeof errors / sizeof *errors; ++i) {
        main_default();
        fault = errors[i];
        assert(offline_recovery(INSTALL_AND_BOOT, package));
        assert(!main_opens && !ota.erases[0] && !memcmp(ota.data[0], "ota:kernel ", 11));
        assert(!check_stock(file));
    }
    main_default();
    assert(!offline_recovery(INSTALL_AND_BOOT, package));
    assert(!main_opens && ota.erases[0] == 1 && !memcmp(ota.data[0], "ota:kernel2", 11));
    assert(install_state() == NO_REQUEST);
    assert(!rename(file, BACKUP) && !unlink(sidecar));
    assert(!rmdir(CARD "/backup/Recovery") && !rmdir(CARD "/backup"));
    main_default();
    assert(!offline_recovery(RESTORE_STOCK, package) && !memcmp(root.data[0], output, B));
    assert(!unlink(CARD "/" RECOVERY_IMG) && !unlink(BACKUP) && !unlink(CARD "/disc-install.log"));
    assert(!unlink("lock") && !rmdir(CARD) && !rmdir(STATE_DIR) && !chdir("/") && !rmdir(dir));
    puts("Offline mtd4: slot lock, power, package, backup, restore, map, readback and activation passed");
    return 0;
}
