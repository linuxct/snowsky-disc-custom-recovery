/* SPDX-License-Identifier: AGPL-3.0-or-later */
#ifndef RECOVERY_ACTIONS_H
#define RECOVERY_ACTIONS_H
#include "backup.h"

/* Caller holds device_lock(1), serializes calls and provides a freshly mounted
 * CARD during file operations. NULL means success. No function reboots. */
const char *archive_backup(enum backup_target target, unsigned char sha[SHA_LEN]);
const char *image_nand_check(int recovery);
const char *os_backup(unsigned char sha[SHA_LEN]);
const char *os_review(const char *relative, int restore, unsigned char sha[SHA_LEN]);
const char *os_apply(const char *relative, int restore, const unsigned char approved[SHA_LEN]);
const char *os_auto(const char *(*mount_sd)(void));
const char *os_retry(void);
const char *os_boot_main(void);
const char *os_boot_recovery(void);

/* Installation is only allowed from an idle recovery. Never change mtd5. */
enum boot_image {
    BOOT_UNKNOWN,
    BOOT_DEC_STOCK, BOOT_DEC_CUSTOM,
    BOOT_MAR_STOCK, BOOT_MAR_CUSTOM,
    BOOT_JUL_STOCK, BOOT_JUL_CUSTOM
};
static inline int boot_stock(enum boot_image image) {
    return image == BOOT_DEC_STOCK || image == BOOT_MAR_STOCK || image == BOOT_JUL_STOCK;
}
static inline int boot_custom(enum boot_image image) {
    return image == BOOT_DEC_CUSTOM || image == BOOT_MAR_CUSTOM || image == BOOT_JUL_CUSTOM;
}
const char *spl_review(enum boot_image *installed);
const char *spl_backup(enum boot_image *installed, unsigned char sha[SHA_LEN]);
const char *spl_review_backup(enum boot_image installed, unsigned char sha[SHA_LEN], char relative[BACKUP_PATH]);
const char *spl_check_copy(const struct image *img, enum boot_image *installed, enum boot_image *target);
const char *spl_restore(const struct image *img, enum boot_image expected);
const char *spl_apply(enum boot_image expected);
/* True after an uncertain block-zero erase until a verified repair. */
int spl_unsafe(void);

#endif
