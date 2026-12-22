/* SPDX-License-Identifier: AGPL-3.0-or-later */
#ifndef DISC_STORAGE_H
#define DISC_STORAGE_H

#include <stddef.h>
#include <limits.h>
#include "menu.h"

const char *recovery_lock(void);
const char *mount_card(void);
const char *eject_card(void);
int card_mounted(void);
void status_line(char text[64]);
const char *run_job(struct job *job);

struct card_entry {
    char name[NAME_MAX + 1];
    int folder;
};
struct listing {
    struct card_entry *entries;
    int count, missing;
};
/* Filter 0 selects install images; target + 1 selects that partition's backups.
 * On success the caller owns entries, not a live SD mount. */
const char *list_files(struct listing *files, const char *folder, int filter);
const char *read_log(char *text, size_t capacity);

#endif
