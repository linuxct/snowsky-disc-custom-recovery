/* SPDX-License-Identifier: AGPL-3.0-or-later */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "menu.h"
#include "storage.h"

static void notice(const char *title, const char *message, const char *sha, int failed) {
    struct page p = {.title = title, .message = message, .digest = sha, .error = failed,
                     .row = {"Back"}, .count = 1};
    choose(&p, 0);
}

static int confirm(const char *title, const char *message, const char *warning,
                   const char *sha, const char *action) {
    struct page p = {.title = title, .message = message, .warning = warning,
                     .digest = sha, .row = {"Cancel", action}, .count = 2,
                     .confirm = 1};
    return choose(&p, 0) == 1;
}

static int browse_log(const char *const *labels, int count) {
    enum { PER_PAGE = ROWS - 3 };
    int pages = (count + PER_PAGE - 1) / PER_PAGE;
    int number = pages - 1;
    for (;;) {
        char position[40];
        snprintf(position, sizeof position, "Page %d of %d", number + 1, pages);
        struct page p = {.title = "Recovery log", .message = position};
        int start = number * PER_PAGE;
        int n = count - start < PER_PAGE ? count - start : PER_PAGE;
        for (int i = 0; i < n; ++i) p.row[p.count++] = labels[start + i];
        int next = -1;
        if (number + 1 < pages) {
            next = p.count;
            p.row[p.count++] = "Newer";
        }
        if (number) p.row[p.count++] = "Older";
        p.row[p.count++] = "Back";
        int pick = choose(&p, n - 1);
        if (pick < n) return start + pick;
        if (pick == p.count - 1) return -1;
        number += pick == next ? 1 : -1;
    }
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
    int i = browse_log(lines + first, 96 - first);
    if (i >= 0) notice("Log entry", lines[first + i], NULL, 0);
}

static void backup(void) {
    if (!confirm("Backup", "Save MainOS to SD", "Keep the card inserted", NULL, "Save backup")) return;
    struct job job = {.op = SAVE};
    const char *err = perform(&job, "Backing up");
    if (err) { notice("Backup failed", err, NULL, 1); return; }
    char digest[65];
    sha_text(job.sha, digest);
    notice("Backup verified", "SD / mainos-backups", digest, 0);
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
                 digest, restore ? "Restore MainOS" : "Install")) return NULL;
    job.op = APPLY;
    return flash(&job);
}

static void custom_spl_status(const char *title) {
    const struct page p = {.title = title, .message = "Custom SPL installed",
                           .warning = "Hold PLAY for Recovery", .footer = "Default: MainOS",
                           .row = {"Back"}, .count = 1};
    choose(&p, 0);
}

static void bootloader(int restore) {
    struct job job = {.op = CHECK_SPL};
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
    if (!confirm(restore ? "Restore SPL" : "Custom SPL",
                 restore ? "Remove Custom SPL" : "Hold PLAY for Recovery",
                 "Power loss can prevent boot", NULL,
                 restore ? "Restore stock SPL" : "Install Custom SPL")) return;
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
    const struct page p = {.title = "Advanced", .row = {"View log", "Mount SD", "Eject SD",
                           "Restore stock SPL", "Back"}, .count = 5};
    const char *err;
    switch (choose(&p, 0)) {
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
                     .footer = card_mounted() ? "Keep SD inserted" : "Safe to remove SD"};
    if (untouched) p.row[p.count++] = "Boot MainOS";
    switch (choose(&p, 0)) {
    case 0: return flash(&(struct job){.op = state == READY ? AUTO : RETRY});
    case 1: return select_image(0);
    case 2: return select_image(1);
    case 3: show_log(); break;
    case 4:
        if (untouched && confirm("Cancel install", "MainOS was not erased", "Discard pending request?",
                                 NULL, "Boot MainOS")) change_boot(0);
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
        const struct page home = {.title = "Disc Recovery", .live_status = 1, .count = 6,
            .row = {"Install", "Backup", "Restore", "Install Custom SPL", "Advanced", "Reboot"}};
        focus = choose(&home, focus);
        const char *err = NULL;
        switch (focus) {
        case 0: case 2: err = select_image(focus == 2); break;
        case 1: backup(); break;
        case 3: bootloader(0); break;
        case 4: advanced(); break;
        case 5: {
            const struct page reboot = {.title = "Reboot", .message = "Select boot target",
                .row = {"MainOS", "Recovery", "Back"}, .count = 3};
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
