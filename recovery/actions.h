/* SPDX-License-Identifier: AGPL-3.0-or-later */
#ifndef RECOVERY_ACTIONS_H
#define RECOVERY_ACTIONS_H
#include "session.h"

/* Caller holds device_lock(1), serializes calls and provides a freshly mounted
 * CARD during file operations. NULL means success. No function reboots. */
enum backup_target { BACKUP_MAIN, BACKUP_RECOVERY, BACKUP_SPL, BACKUP_USERDATA, BACKUP_COUNT };
const char *archive_backup(enum backup_target target, unsigned char sha[SHA_LEN]);
const char *os_backup(unsigned char sha[SHA_LEN]);
const char *os_review(const char *relative, int restore, unsigned char sha[SHA_LEN]);
const char *os_apply(const char *relative, int restore, const unsigned char approved[SHA_LEN]);
const char *os_auto(const char *(*mount_sd)(void));
const char *os_retry(void);
const char *os_boot_main(void);
const char *os_boot_recovery(void);

/* Installation is only allowed from an idle recovery. Never change mtd5. */
enum boot_image { BOOT_UNKNOWN, BOOT_STOCK, BOOT_CUSTOM };
const char *spl_review(enum boot_image *installed);
const char *spl_backup(enum boot_image *installed, unsigned char sha[SHA_LEN]);
const char *spl_review_backup(unsigned char sha[SHA_LEN]);
const char *spl_apply(enum boot_image expected);
/* True after an uncertain block-zero erase until a verified repair. */
int spl_unsafe(void);

#endif
