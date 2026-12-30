/* SPDX-License-Identifier: AGPL-3.0-or-later */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "menu.h"
#include "storage.h"
#include "snapshot.h"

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

static const char *const partition[] = {"MainOS", "Recovery", "SPL", "Userdata"};
enum { PARTITION_COUNT = sizeof partition / sizeof partition[0] };

static int choose_partition(const char *title) {
    struct page choices = {.title = title, .message = "Select a partition",
        .icon = {INSTALL_ICON, RESTORE_ICON, SPL_ICON, SD_CARD_ICON, BACK_ICON},
        .count = PARTITION_COUNT + 1, .icon_column = 1};
    for (int i = 0; i < PARTITION_COUNT; ++i) choices.row[i] = partition[i];
    choices.row[PARTITION_COUNT] = "Back";
    return choose(&choices, BACKUP_MAIN);
}

static void backup(void) {
    int target = choose_partition("Backup");
    if (target == PARTITION_COUNT) return;
    char prompt[48];
    snprintf(prompt, sizeof prompt, "Save %s to SD", partition[target]);
    const char *warning = target == BACKUP_USERDATA ? "Contains private data\nStored without encryption" :
                                                     "Keep the card inserted";
    if (!confirm("Backup", prompt, warning, NULL, "Save backup", BACKUP_ICON)) return;
    struct job job = {.op = SAVE, .target = target};
    const char *err = perform(&job, "Backing up");
    if (err) { notice("Backup failed", err, NULL, 1); return; }
    char digest[65];
    sha_text(job.sha, digest);
    char location[48];
    snprintf(location, sizeof location, "SD/%s", backup_folder[target]);
    int unknown = target == BACKUP_SPL && job.installed == BOOT_UNKNOWN;
    const struct page done = {.title = unknown ? "Backup saved" : "Backup verified",
        .message = location, .warning = unknown ? "Unknown SPL: can't restore" : NULL,
        .digest = digest, .row = {"Back"}, .icon = {BACK_ICON}, .count = 1};
    choose(&done, 0);
}

static const char *flash(struct job *job) {
    const char *err = perform(job, job->restore ? "Restoring" : "Installing");
    if (!err) err = restart(job->restore ? "Restored" : "Verified", 0);
    return err;
}

/* Entry zero goes up one level; it exits only at the card root. Never
 * append '..' to a pathname or keep an SD descriptor open across input. */
static int explore(const char *title, int filter, char path[PATH_MAX]) {
    char returning[NAME_MAX + 1] = "";
    strcpy(path, filter ? backup_folder[filter - 1] : "");
    int initial = 1;
    for (;;) {
        struct listing list;
        const char *err = list_files(&list, path, filter);
        if (err && initial && *path && list.missing) {
            /* Older cards may have only the legacy backups at the root. */
            char *slash = strrchr(path, '/');
            if (slash) *slash = 0;
            else *path = 0;
            continue;
        }
        if (err) { notice(title, err, NULL, 1); return 0; }
        initial = 0;
        struct page p = {.title = title, .message = path, .files = &list,
                         .count = list.count + 1, .restore = !!filter};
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

static const char *select_image(int restore, enum backup_target target) {
    char path[PATH_MAX];
    const char *title = restore ? "Restore" : "Install image";
    const char *name;
    struct job job = {.op = REVIEW, .restore = restore, .target = target};
    if (restore && target == BACKUP_MAIN && install_state() == RUNNING) {
        unsigned char sha[SHA_LEN];
        if (!main_backup_sha(sha)) {
            notice("Restore", "No verified backup", NULL, 1);
            return NULL;
        }
        name = "Previous MainOS";
    } else {
        if (!explore(title, restore ? target + 1 : 0, path)) return NULL;
        job.file = path;
        const char *slash = strrchr(path, '/');
        name = slash ? slash + 1 : path;
    }
    const char *err = perform(&job, "Checking image");
    if (err) { notice("Check failed", err, NULL, 1); return NULL; }
    char digest[65];
    sha_text(job.sha, digest);
    const char *warning = "This replaces MainOS", *action = restore ? "Restore MainOS" : "Install";
    if (target == BACKUP_RECOVERY) {
        warning = "This replaces Recovery";
        action = "Restore Recovery";
    } else if (target == BACKUP_USERDATA) {
        warning = "All current data will be lost";
        action = "Restore userdata";
    } else if (target == BACKUP_SPL) {
        warning = "Power loss can prevent boot";
        action = boot_custom(job.spl_target) ? "Restore custom SPL" : "Restore stock SPL";
    }
    if (!confirm(title, name, warning, digest, action, CHECK_ICON)) return NULL;
    job.op = APPLY;
    if (target == BACKUP_MAIN) return flash(&job);
    err = perform(&job, "Restoring");
    if (spl_unsafe()) return NULL;
    if (err) notice("Restore failed", err, NULL, 1);
    else if (target == BACKUP_RECOVERY) {
        /* The new Recovery may be stock. Do not start a MainOS or userdata
         * write whose interruption would rely on the old SDCR still booting. */
        const struct page done = {.title = "Restored", .message = "Recovery verified",
            .digest = digest, .row = {"Boot MainOS"}, .icon = {RESTART_ICON}, .count = 1};
        for (;;) {
            choose(&done, 0);
            err = restart("Rebooting", 0);
            if (err) notice("Reboot failed", err, NULL, 1);
        }
    } else notice("Restored", partition[target], digest, 0);
    return NULL;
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
    if (restore ? boot_stock(job.installed) : boot_custom(job.installed)) {
        if (restore) notice("No change", "Stock SPL already installed", NULL, 0);
        else custom_spl_status("No change");
        return;
    }
    if (job.installed == BOOT_UNKNOWN) {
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
    const char *base = strrchr(job.rescue, '/');
    if (!confirm(restore ? "Restore SPL" : "Custom SPL",
                 restore ? (base ? base + 1 : job.rescue) : "Replace the stock SPL?",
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
    const struct page p = {.title = "Advanced", .icon_column = 1, .count = 7,
        .row = {"View log", "Mount SD", "Eject SD", "Restore stock SPL", "Set device RTC", "About", "Back"},
        .icon = {LOG_ICON, SD_CARD_ICON, EJECT_ICON, RESTORE_ICON, CLOCK_ICON, INFO_ICON, BACK_ICON}};
    int item = choose(&p, 0);
    while (item == 4 || item == 5) {
        if (item == 4) {
            edit_clock(0);
            item = choose(&p, item);
            continue;
        }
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
    case 1: return select_image(0, BACKUP_MAIN);
    case 2: return select_image(1, BACKUP_MAIN);
    case 3: show_log(); break;
    case 4:
        if (untouched && confirm("Cancel install", "MainOS was not erased", "Discard pending request?",
                                 NULL, "Boot MainOS", RESTART_ICON)) change_boot(0);
        break;
    }
    return NULL;
}

static void interrupted_restore(int data) {
    struct page stopped = {.title = "Restore stopped", .error = 1,
        .message = data ? "Userdata incomplete" : "Recovery incomplete",
        .warning = data ? "Use the same backup" : "Boot MainOS or retry",
        .row = {"Retry restore", "View log", "Eject SD", "Boot MainOS"},
        .icon = {RESTORE_ICON, LOG_ICON, EJECT_ICON, RESTART_ICON}, .count = data ? 3 : 4};
    switch (choose(&stopped, 0)) {
    case 0: select_image(1, data ? BACKUP_USERDATA : BACKUP_RECOVERY); break;
    case 1: show_log(); break;
    case 2: {
        const char *err = eject_card();
        notice("SD card", err ? err : "Safe to remove SD", NULL, !!err);
        break;
    }
    case 3: change_boot(0); break;
    }
}

void recovery_menu(const char *lock_error) {
    if (lock_error) {
        const struct page locked = {.title = "Recovery locked", .message = lock_error,
            .warning = "No writes allowed", .error = 1, .row = {"Retry"}, .count = 1};
        choose(&locked, 0);
        return;
    }
    /* READY can create a backup without opening the main menu. */
    edit_clock(1);
    enum install_state state = userdata_interrupted() ? NO_REQUEST : install_state();
    const char *error = state == CHECKING ? "Image check interrupted" : "Install interrupted";
    if (state == READY) error = flash(&(struct job){.op = AUTO});
    else if (state == NO_REQUEST) mount_card();

    int focus = 0;
    for (;;) {
        int data = userdata_interrupted();
        if (data || recovery_incomplete()) {
            interrupted_restore(data);
            continue;
        }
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
        case 0: err = select_image(0, BACKUP_MAIN); break;
        case 1: backup(); break;
        case 2: {
            int target = choose_partition("Restore");
            if (target != PARTITION_COUNT) err = select_image(1, target);
            break;
        }
        case 3: bootloader(0); break;
        case 4: advanced(); break;
        case 5: {
            const struct page reboot = {.title = "Reboot", .count = 5,
                .row = {"MainOS", "Recovery", "Mask ROM (USB)", "Power off", "Back"},
                .icon = {[4] = BACK_ICON}};
            switch (choose(&reboot, 0)) {
            case 0: change_boot(0); break;
            case 1: change_boot(1); break;
            case 2: notice("Mask ROM failed", power_action(ENTER_MASK_ROM), NULL, 1); break;
            case 3: notice("Power off failed", power_action(POWER_OFF), NULL, 1); break;
            }
            break;
        }
        }
        if (err) {
            error = err;
            if (install_state() == NO_REQUEST) notice("Install stopped", err, NULL, 1);
        }
    }
}
