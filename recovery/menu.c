/* SPDX-License-Identifier: AGPL-3.0-or-later */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "menu.h"
#include "storage.h"

static void notice(const char *title, const char *message, const char *sha, int failed) {
    struct page p = {.title = title, .message = message, .digest = sha, .error = failed,
                     .row = {"Back"}, .icon = {BACK_ICON}, .count = 1};
    choose(&p, 0);
}

static int confirm(const char *title, const char *message, const char *warning,
                   const char *sha, const char *action, enum row_icon icon) {
    struct page p = {.title = title, .message = message, .warning = warning,
                     .digest = sha, .row = {"Cancel", action}, .count = 2,
                     .icon = {CANCEL_ICON, icon}, .confirm = 1};
    return choose(&p, 0) == 1;
}

static void show_log(void) {
    static char text[8192];
    const char *lines[96];
    const char *err = read_log(text, sizeof text);
    if (err) { notice("Recovery log", err, NULL, 1); return; }
    /* Keep the most recent records. Never pass an unbounded line from the
     * card to the text renderer. Full lines stay in disc-recovery.log. */
    int first = 96;
    for (size_t end = strlen(text); end && first;) {
        if (text[end - 1] == '\n') { text[--end] = 0; continue; }
        size_t begin = end;
        while (begin && text[begin - 1] != '\n') --begin;
        if (end - begin > 320) text[begin + 320] = 0;
        lines[--first] = text + begin;
        end = begin;
    }
    if (first == 96) { notice("Recovery log", "Log is empty", NULL, 0); return; }
    const struct page log = {.title = "Recovery log", .message = "disc-recovery.log",
                             .log = lines + first, .count = 1 + 96 - first};
    int focus = log.count - 1;
    while ((focus = choose(&log, focus)) != 0)
        notice("Log entry", log.log[focus - 1], NULL, 0);
}

static void backup(void) {
    const struct page choices = {.title = "Backup", .message = "Select a partition",
        .row = {"MainOS", "Recovery", "SPL", "Userdata", "Back"},
        .icon = {INSTALL_ICON, RESTORE_ICON, SPL_ICON, SD_CARD_ICON, BACK_ICON},
        .count = BACKUP_COUNT + 1, .icon_column = 1};
    int target = choose(&choices, BACKUP_MAIN);
    if (target == BACKUP_COUNT) return;
    char prompt[48];
    snprintf(prompt, sizeof prompt, "Save %s to SD", choices.row[target]);
    const char *warning = "Keep the card inserted";
    if (target == BACKUP_USERDATA) warning = "Contains private data\nBackup only · no restore";
    if (target == BACKUP_RECOVERY) warning = "Backup only · no restore";
    if (target == BACKUP_SPL) warning = "Only stock SPL can be restored";
    if (!confirm("Backup", prompt, warning, NULL, "Save backup", BACKUP_ICON)) return;
    struct job job = {.op = SAVE, .target = target};
    const char *err = perform(&job, "Backing up");
    if (err) { notice("Backup failed", err, NULL, 1); return; }
    char digest[65];
    sha_text(job.sha, digest);
    const char *location = "SD/mainos-backups";
    if (target == BACKUP_RECOVERY) location = "SD/recovery-backups";
    if (target == BACKUP_SPL) location = job.installed == BOOT_STOCK ?
        "SD/stock-spl.bin" : "SD/custom-spl.bin";
    if (target == BACKUP_USERDATA) location = "SD/userdata-backups";
    notice("Backup verified", location, digest, 0);
}

static const char *flash(struct job *job) {
    const char *err = perform(job, job->restore ? "Restoring" : "Installing");
    if (!err) err = restart(job->restore ? "Restored" : "Verified", 0);
    return err;
}

/* Entry zero goes up one level; it exits only at the card root. Never
 * append '..' to a pathname or keep an SD descriptor open across input. */
static int explore(const char *title, int restore, char path[PATH_MAX]) {
    char returning[NAME_MAX + 1] = "";
    path[0] = 0;
    for (;;) {
        struct listing list;
        const char *err = list_files(&list, path, restore);
        if (err) { notice(title, err, NULL, 1); return 0; }
        struct page p = {.title = title, .message = path, .files = &list,
                         .count = list.count + 1, .restore = restore};
        int focus = list.count ? 1 : 0;
        if (*returning) {
            for (int i = 0; i < list.count; ++i)
                if (list.entries[i].folder && !strcmp(returning, list.entries[i].name)) {
                    focus = i + 1;
                    break;
                }
            returning[0] = 0;
        }
        int pick = choose(&p, focus);
        if (!pick) {
            free(list.entries);
            if (!*path) return 0;
            char *slash = strrchr(path, '/');
            strcpy(returning, slash ? slash + 1 : path);
            if (slash) *slash = 0;
            else *path = 0;
            continue;
        }
        const struct card_entry *item = &list.entries[pick - 1];
        size_t used = strlen(path), n = strlen(item->name);
        if (used + !!used + n >= PATH_MAX) {
            free(list.entries);
            notice(title, "SD path too long", NULL, 1);
            continue;
        }
        if (used) path[used++] = '/';
        memcpy(path + used, item->name, n + 1);
        int directory = item->folder;
        free(list.entries);
        if (!directory) return 1;
    }
}

static const char *select_image(int restore) {
    char path[PATH_MAX];
    const char *title = restore ? "Restore" : "Install image";
    const char *name;
    if (restore && install_state() == RUNNING) {
        unsigned char sha[SHA_LEN];
        if (!main_backup_sha(sha)) {
            notice("Restore", "No verified backup", NULL, 1);
            return NULL;
        }
        char pin[65];
        sha_text(sha, pin);
        snprintf(path, sizeof path, "mainos-backups/%s.squashfs", pin);
        name = "Previous MainOS";
    } else {
        if (!explore(title, restore, path)) return NULL;
        const char *slash = strrchr(path, '/');
        name = slash ? slash + 1 : path;
    }
    struct job job = {.op = REVIEW, .restore = restore, .file = path};
    const char *err = perform(&job, "Checking image");
    if (err) { notice("Check failed", err, NULL, 1); return NULL; }
    char digest[65];
    sha_text(job.sha, digest);
    if (!confirm(title, name, "This replaces MainOS",
                 digest, restore ? "Restore MainOS" : "Install", CHECK_ICON)) return NULL;
    job.op = APPLY;
    return flash(&job);
}

static void custom_spl_status(const char *title) {
    const struct page p = {.title = title, .message = "Custom SPL installed",
                           .warning = "Hold PLAY during a fresh boot\nto boot into recovery",
                           .footer = "Default: MainOS",
                           .row = {"Back"}, .icon = {BACK_ICON}, .count = 1};
    choose(&p, 0);
}

static void bootloader(int restore) {
    struct job job = {.op = CHECK_SPL, .restore = restore};
    const char *err = perform(&job, "Checking SPL");
    if (err) { notice("SPL unavailable", err, NULL, 1); return; }
    if (job.installed == (restore ? BOOT_STOCK : BOOT_CUSTOM)) {
        if (restore) notice("No change", "Stock SPL already installed", NULL, 0);
        else custom_spl_status("No change");
        return;
    }
    if (job.installed != (restore ? BOOT_CUSTOM : BOOT_STOCK)) {
        notice("Stopped", "Unrecognized SPL", NULL, 1);
        return;
    }
    if (!restore) {
        const struct page about = {
            .title = "Custom SPL", .message = "Go to recovery anytime",
            .detail = "Hold PLAY at power-on\nto open Recovery even if\nMainOS won't boot.",
            .row = {"Cancel", "Continue"}, .icon = {CANCEL_ICON, CHECK_ICON},
            .count = 2, .confirm = 1
        };
        if (choose(&about, 0) != 1) return;
    }
    char digest[65];
    if (restore) sha_text(job.sha, digest);
    if (!confirm(restore ? "Restore SPL" : "Custom SPL",
                 restore ? "SD/stock-spl.bin" : "Replace the stock SPL?",
                 "Power loss can prevent boot", restore ? digest : NULL,
                 restore ? "Restore stock SPL" : "Install Custom SPL", CHECK_ICON)) return;
    job.op = CHANGE_SPL;
    err = perform(&job, "Writing SPL");
    if (spl_unsafe()) return;
    if (err) notice("SPL failed", err, NULL, 1);
    else if (restore) notice("SPL verified", "Stock SPL restored", NULL, 0);
    else custom_spl_status("SPL verified");
}

static void change_boot(int recovery) {
    struct job job = {.op = recovery ? BOOT_RECOVERY : BOOT_MAIN};
    const char *err = perform(&job, "Boot target");
    if (!err) err = restart("Rebooting", recovery);
    if (err) notice("Reboot failed", err, NULL, 1);
}

static void advanced(void) {
    const struct page p = {.title = "Advanced", .icon_column = 1, .count = 6,
        .row = {"View log", "Mount SD", "Eject SD", "Restore stock SPL", "About", "Back"},
        .icon = {LOG_ICON, SD_CARD_ICON, EJECT_ICON, RESTORE_ICON, INFO_ICON, BACK_ICON}};
    int item = choose(&p, 0);
    while (item == 4) {
        const struct page about = {
            .title = "About SDCR", .message = "Snowsky Disc Custom Recovery",
            .detail = "Install firmware, back up or\nrestore MainOS, and manage\nthe bootloader.",
            .footer = "Made by linuxct",
            .row = {"Back"}, .icon = {BACK_ICON}, .count = 1
        };
        choose(&about, 0);
        item = choose(&p, item);
    }
    const char *err;
    switch (item) {
    case 0: show_log(); break;
    case 1:
        err = mount_card();
        notice("SD card", err ? err : "SD mounted", NULL, !!err);
        break;
    case 2:
        err = eject_card();
        notice("SD card", err ? err : "Safe to remove SD", NULL, !!err);
        break;
    case 3: bootloader(1); break;
    }
}

static const char *failed(enum install_state state, const char *error) {
    int untouched = state == READY || state == CHECKING;
    struct page p = {.title = "Install failed", .message = error, .error = 1,
                     .warning = untouched ? "MainOS unchanged" : "MainOS incomplete",
                     .row = {"Retry", "Choose image", "Restore", "View log"}, .count = 4,
                     .icon = {[2] = CHECK_ICON, [4] = RESTART_ICON},
                     .footer = card_mounted() ? "Keep SD inserted" : "Safe to remove SD"};
    if (untouched) p.row[p.count++] = "Boot MainOS";
    switch (choose(&p, 0)) {
    case 0: return flash(&(struct job){.op = state == READY ? AUTO : RETRY});
    case 1: return select_image(0);
    case 2: return select_image(1);
    case 3: show_log(); break;
    case 4:
        if (untouched && confirm("Cancel install", "MainOS was not erased", "Discard pending request?",
                                 NULL, "Boot MainOS", RESTART_ICON)) change_boot(0);
        break;
    }
    return NULL;
}

void recovery_menu(const char *lock_error) {
    if (lock_error) {
        const struct page locked = {.title = "Recovery locked", .message = lock_error,
            .warning = "No writes allowed", .error = 1, .row = {"Retry"}, .count = 1};
        choose(&locked, 0);
        return;
    }
    enum install_state state = install_state();
    const char *error = state == CHECKING ? "Image check interrupted" : "Install interrupted";
    if (state == READY) error = flash(&(struct job){.op = AUTO});
    else if (state == NO_REQUEST) mount_card();

    int focus = 0;
    for (;;) {
        state = install_state();
        if (spl_unsafe() || state == INVALID_REQUEST) {
            int unsafe = spl_unsafe();
            struct page stopped = {.title = "Recovery locked", .error = 1,
                .message = unsafe ? "SPL verification failed" : "Invalid install record",
                .warning = unsafe ? "Do not reboot · USB repair" : "MainOS state unknown",
                .row = {"View log", "Eject SD"}, .count = 2};
            if (choose(&stopped, 0) == 0) show_log();
            else {
                const char *err = eject_card();
                notice("SD card", err ? err : "Safe to remove SD", NULL, !!err);
            }
            continue;
        }
        if (state != NO_REQUEST) {
            const char *next = failed(state, error);
            if (next) error = next;
            continue;
        }
        const struct page home = {.title = "SDCR", .live_status = 1, .count = 6,
            .row = {"Install", "Backup", "Restore", "Install Custom SPL", "Advanced", "Reboot"},
            .icon = {INSTALL_ICON, BACKUP_ICON, RESTORE_ICON, SPL_ICON, ADVANCED_ICON, REBOOT_ICON}};
        focus = choose(&home, focus);
        const char *err = NULL;
        switch (focus) {
        case 0: err = select_image(0); break;
        case 1: backup(); break;
        case 2: {
            const struct page choices = {.title = "Restore", .message = "Select a partition",
                .row = {"MainOS", "Stock SPL", "Back"}, .count = 3, .icon_column = 1,
                .icon = {INSTALL_ICON, SPL_ICON, BACK_ICON}};
            int target = choose(&choices, 0);
            if (target == 0) err = select_image(1);
            else if (target == 1) bootloader(1);
            break;
        }
        case 3: bootloader(0); break;
        case 4: advanced(); break;
        case 5: {
            const struct page reboot = {.title = "Reboot", .message = "Select boot target",
                .row = {"MainOS", "Recovery", "Back"}, .icon = {[2] = BACK_ICON}, .count = 3};
            int target = choose(&reboot, 0);
            if (target != 2) change_boot(target);
            break;
        }
        }
        if (err) {
            error = err;
            if (install_state() == NO_REQUEST) notice("Install stopped", err, NULL, 1);
        }
    }
}
