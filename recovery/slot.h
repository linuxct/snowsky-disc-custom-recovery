/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Private adapter to the pinned NAND engine. Built for MainOS only, never
 * linked into recovery. Tests supply that same engine with simulated I/O. */
#ifndef DISC_SLOT_H
#define DISC_SLOT_H
#include "boot-flag.h"
#include "actions.h"

enum slot_action { CHECK, INSTALL, INSTALL_AND_BOOT, RESTORE_STOCK };

static const char *offline_stock(struct image *img) {
    char path[BACKUP_PATH];
    if (backup_find(BACKUP_RECOVERY, ".mtd", STOCK_SHA, path)) return open_stock(img, BACKUP);
    const char *err = backup_open(img, BACKUP_RECOVERY, path);
    if (err) return err;
    if (img->size == STOCK_SIZE && stock_digest(img->sha)) return NULL;
    close(img->fd);
    return "Not stock Recovery";
}

static const char *copy_stock(int fd, void *target) {
    return nand_backup(target, fd, STOCK_SIZE);
}

static const char *save_original(struct nand *target) {
    char path[BACKUP_PATH];
    if (!backup_find(BACKUP_RECOVERY, ".mtd", STOCK_SHA, path)) return NULL;
    unsigned char digest[SHA_LEN];
    const char *err = nand_backup_digest(target, STOCK_SIZE, digest);
    if (err) return err;
    int stock = stock_digest(digest);
    if (target->log) {
        char hex[65];
        sha_text(digest, hex);
        fprintf(target->log, "Backup mtd4: installed_sha256=%s stock_match=%s\n",
                hex, stock ? "yes" : "no");
    }
    if (!stock) return NULL;
    return backup_save(BACKUP_RECOVERY, ".mtd", STOCK_SIZE, digest, copy_stock, target, NULL);
}

static const char *check_default_boot(struct nand *ota) {
    const char *err = checked_read(ota, ota->raw, 0, readback, PAGE_BYTES, "selector", NULL);
    return err ? err : require_main_boot(readback, ota->log);
}

static const char *offline_recovery(enum slot_action action, const char *package_sha) {
    const char *err = device_lock(0);
    if (err) return err;
    struct image recovery = {.fd = -1};
    struct nand *ota = NULL;
    if (install_state() != NO_REQUEST) err = "Install pending or state unreadable";
    if (!err && action == RESTORE_STOCK) {
        err = offline_stock(&recovery);
        if (err) recovery.fd = -1;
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
        if (!err) err = image_nand_check(1);
        if (!err) err = nand_open(&ota, PART_OTA, installer_log());
        /* Leave a working default boot path throughout the mtd4 erase.
         * Never silently cancel an OTA or an interrupted MainOS install. */
        if (!err) err = check_default_boot(ota);
        /* The pinned engine's replace_recovery publishes a root-level
         * file and clears requests. Neither belongs in this flow. */
        struct nand *target = NULL;
        if (!err) err = nand_open(&target, PART_RECOVERY, installer_log());
        if (!err) err = nand_fits(target, recovery.size);
        if (!err && action != RESTORE_STOCK) err = save_original(target);
        if (!err && install_state() != NO_REQUEST) err = "Install pending or state unreadable";
        if (!err) err = check_default_boot(ota);
        if (!err) err = check_power();
        if (!err) err = nand_flash(target, &recovery, NULL, NULL);
        nand_close(target);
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
