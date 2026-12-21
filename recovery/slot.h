/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Private adapter to the pinned NAND engine. Built for MainOS only, never
 * linked into recovery. Tests supply that same engine with simulated I/O. */
#ifndef DISC_SLOT_H
#define DISC_SLOT_H

enum slot_action { CHECK, INSTALL, INSTALL_AND_BOOT, RESTORE_STOCK };

static const char *offline_recovery(enum slot_action action, const char *package_sha) {
    const char *err = device_lock(0);
    if (err) return err;
    struct image recovery = {.fd = -1};
    struct nand *ota = NULL;
    if (install_state() != NO_REQUEST) err = "Install pending or state unreadable";
    if (!err && action == RESTORE_STOCK) {
        err = open_stock(&recovery, BACKUP);
        if (err) recovery.fd = -1; /* open_stock closes on digest mismatch */
    } else if (!err) {
        err = image_open(&recovery, CARD "/" RECOVERY_IMG, RECOV_MAX);
        if (!err) {
            char hex[65];
            sha_text(recovery.sha, hex);
            if (strcmp(hex, package_sha)) err = "Recovery package SHA-256 mismatch";
            if (!err) err = image_check_boot(&recovery, 1);
        }
    }
    if (!err && action != CHECK) {
        struct stat st;
        if (lstat(CARD "/disc-install.log", &st) ? errno != ENOENT :
            (!S_ISREG(st.st_mode) || st.st_nlink != 1)) err = "Unsafe installer log";
        if (!err) err = check_power();
        if (!err) err = nand_open(&ota, PART_OTA, installer_log());
        /* Leave a working default boot path throughout the mtd4 erase.
         * Never silently cancel an OTA or an interrupted MainOS install. */
        if (!err) err = checked_read(ota, ota->raw, 0, readback, PAGE_BYTES, "selector", NULL);
        if (!err && (memcmp(readback, "ota:kernel", 10) ||
                     (readback[10] != ' ' && readback[10] != 0))) err = "Not set to boot MainOS";
        if (!err) err = replace_recovery(&recovery);
        if (!err && action == INSTALL_AND_BOOT) {
            err = check_power();
            if (!err) err = nand_flag(ota, 1);
        }
    }
    nand_close(ota);
    if (recovery.fd >= 0) close(recovery.fd);
    device_unlock();
    return err;
}
#endif
