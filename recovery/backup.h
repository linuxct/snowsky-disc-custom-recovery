/* SPDX-License-Identifier: AGPL-3.0-or-later */
#ifndef SDCR_BACKUP_H
#define SDCR_BACKUP_H
#include "session.h"

#define BACKUP_PATH 192
#define BACKUP_SUFFIX ".sha256.txt"
enum backup_target {
    BACKUP_MAIN, BACKUP_RECOVERY, BACKUP_SPL, BACKUP_USERDATA,
    BACKUP_RECOVERY_KERNEL, /* Installer only; never a standalone flash choice. */
    BACKUP_COUNT
};
extern const char *const backup_folder[BACKUP_COUNT];
int backup_timestamp(const char *name);
int backup_candidate(enum backup_target target, const char *folder, const char *name);
/* All paths are relative to CARD. A successful open returns an owned image
 * descriptor; the target still has to check the contents before writing. */
const char *backup_open(struct image *img, enum backup_target target, const char *relative);
const char *backup_find(enum backup_target target, const char *extension,
                        const char *sha_hex, char relative[BACKUP_PATH]);
const char *backup_save(enum backup_target target, const char *extension, uint64_t size,
                        const unsigned char sha[SHA_LEN], const char *(*write_copy)(int fd, void *ctx),
                        void *ctx, char *relative);
#endif
