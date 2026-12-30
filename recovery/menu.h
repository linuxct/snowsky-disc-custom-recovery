/* SPDX-License-Identifier: AGPL-3.0-or-later */
#ifndef DISC_MENU_H
#define DISC_MENU_H

#include "actions.h"

#define ROWS 7
enum row_icon {
    NO_ICON, BACK_ICON, CANCEL_ICON, CHECK_ICON, BACKUP_ICON,
    INSTALL_ICON, RESTORE_ICON, SPL_ICON, ADVANCED_ICON, RESTART_ICON, REBOOT_ICON,
    LOG_ICON, SD_CARD_ICON, EJECT_ICON, INFO_ICON, CLOCK_ICON, ROW_ICON_COUNT
};

struct page {
    const char *title, *message, *detail, *warning, *digest, *footer;
    const char *row[ROWS];
    enum row_icon icon[ROWS];
    /* Lists share a sliding window. Index zero is Back or the parent folder. */
    const struct listing *files;
    const char *const *log;
    int restore;
    int count, error, confirm, live_status, icon_column;
};

enum operation {
    AUTO, RETRY, SAVE, REVIEW, APPLY, CHECK_SPL, CHANGE_SPL, BOOT_MAIN, BOOT_RECOVERY
};
struct job {
    enum operation op;
    enum backup_target target;
    const char *file;
    int restore;
    unsigned char sha[SHA_LEN];
    enum boot_image installed, spl_target;
    char rescue[BACKUP_PATH];
};

/* The menu owns strings and results until each call returns. */
void edit_clock(int automatic);
void view_clock(const int values[6], int field, int automatic);
int choose(const struct page *page, int focus);
const char *perform(struct job *job, const char *title);
const char *restart(const char *title, int recovery);
enum power_action { ENTER_MASK_ROM, POWER_OFF };
const char *power_action(enum power_action action);
void recovery_menu(const char *lock_error);
int view_init(void);
void view_show(const struct page *page, int focus);
void view_busy(const char *title, const char *message);
void view_power(enum power_action action);
enum { SWIPE_NEXT = -2, SWIPE_PREV = -3 };
int view_tapped(void);

#endif
