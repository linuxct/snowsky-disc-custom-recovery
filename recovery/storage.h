/* SPDX-License-Identifier: AGPL-3.0-or-later */
#ifndef DISC_STORAGE_H
#define DISC_STORAGE_H

#include <stddef.h>
#include "menu.h"

const char *mount_card(void);
const char *eject_card(void);
int card_mounted(void);
void status_line(char text[64]);
const char *run_job(struct job *job);

/* The longest path representable by the installer's durable request. */
#define FILE_LIMIT 256
#define FILE_BYTES 160
struct listing {
    char path[FILE_LIMIT][FILE_BYTES];
    unsigned count;
};
const char *list_files(struct listing *files, int restore);
const char *read_log(char *text, size_t capacity);

#endif
