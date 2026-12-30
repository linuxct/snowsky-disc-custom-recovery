/* SPDX-License-Identifier: AGPL-3.0-or-later */
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/reboot.h>
#include <time.h>
#include <unistd.h>
#include <lvgl/lvgl.h>
#include "device.h"
#include "platform.h"
#include "rtc.h"
#include "storage.h"
#include "snapshot.h"

static uint32_t milliseconds(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)ts.tv_sec * 1000u + ts.tv_nsec / 1000000;
}

static void tick(void) {
    static uint32_t last;
    uint32_t now = milliseconds();
    if (last) lv_tick_inc(now - last);
    last = now;
    lv_timer_handler();
    usleep(10000);
}

static enum key next_key(void) {
    tick();
    enum key key = platform_poll();
    if (key == NAV_LOST || !platform_ready()) {
        fputs("Recovery controls unavailable; stopping\n", stderr);
        eject_card();
        exit(EXIT_FAILURE);
    }
    return key;
}

void edit_clock(int automatic) {
    struct rtc_date date;
    if (!rtc_load(&date) && automatic) return;
    int field = 0;
    for (;;) {
        view_clock(date.value, field, automatic);
        platform_release();
        for (;;) {
            enum key key = next_key();
            if (view_tapped() == 0) key = NAV_BACK;
            if (key == NAV_PREV || key == NAV_NEXT) {
                rtc_adjust(&date, field, key == NAV_PREV ? 1 : -1);
                view_clock(date.value, field, automatic);
            } else if (key == NAV_BACK) {
                if (field) --field;
                else if (!automatic) return;
                else {
                    const struct page skip = {.title = "Clock not set", .warning = "Backup dates may be wrong",
                        .row = {"Edit clock", "Continue"}, .icon = {CLOCK_ICON, CHECK_ICON}, .count = 2};
                    if (choose(&skip, 0) == 1) return;
                }
                break;
            } else if (key == NAV_SELECT) {
                if (field < 5) ++field;
                else {
                    const char *err = rtc_save(&date);
                    if (!err) return;
                    const struct page failed = {.title = "Clock not set", .error = 1, .message = err,
                        .warning = "Check backup dates", .row = {"Retry", "Continue"},
                        .icon = {CLOCK_ICON, CHECK_ICON}, .count = 2};
                    if (choose(&failed, 0) == 1) return;
                }
                break;
            }
        }
    }
}

int choose(const struct page *page, int focus) {
    char status[64];
    struct page current = *page;
    uint32_t updated = milliseconds();
    if (page->live_status) {
        status_line(status);
        current.message = status;
    }
    view_show(&current, focus);
    platform_release();
    for (;;) {
        enum key key = next_key();
        if (page->live_status && milliseconds() - updated > 5000) {
            char next[64];
            status_line(next);
            if (strcmp(status, next)) {
                strcpy(status, next);
                view_show(&current, focus);
            }
            updated = milliseconds();
        }
        if (page->confirm && milliseconds() - updated >= 45000) return 0;
        int tap = view_tapped();
        if (tap == SWIPE_NEXT) key = NAV_NEXT;
        if (tap == SWIPE_PREV) key = NAV_PREV;
        if (tap >= 0 && tap < page->count) {
            /* Tapping a destructive choice can focus it, never approve it.
             * Require release and a separate button press on that exact row. */
            if (!page->confirm || !tap) return tap;
            focus = tap;
            platform_release();
        } else if (key == NAV_SELECT) return focus;
        else if (key == NAV_NEXT) focus = (focus + 1) % page->count;
        else if (key == NAV_PREV) focus = (focus + page->count - 1) % page->count;
        else continue;
        view_show(&current, focus);
    }
}

struct work {
    struct job *job;
    const char *error;
};

static void *run(void *arg) {
    struct work *work = arg;
    work->error = run_job(work->job);
    return NULL;
}

/* The only thread that touches LVGL stays responsive during blocking MTD
 * calls. The worker inherits device_lock's blocked signals; no cancellation,
 * no overlapping card access, and no UI events accepted until it joins. */
const char *perform(struct job *job, const char *title) {
    const char *activity = "Verifying storage";
    switch (job->op) {
    case AUTO: case RETRY: activity = "Checking and writing MainOS"; break;
    case APPLY:
        activity = job->target == BACKUP_MAIN ? "Checking and writing MainOS" :
                   job->target == BACKUP_USERDATA ? "Writing userdata" :
                   job->target == BACKUP_SPL ? "Writing SPL" : "Writing Recovery";
        break;
    case SAVE: activity = "Saving and verifying on SD"; break;
    case CHECK_SPL: case CHANGE_SPL: activity = "Verifying SPL"; break;
    case REVIEW: activity = "Reading SHA-256"; break;
    case BOOT_MAIN: case BOOT_RECOVERY: activity = "Checking boot selection"; break;
    }
    view_busy(title, activity);
    if (!platform_ready()) return "Display unavailable";
    const char *err = "Watchdog unavailable";
    if (!system("/usr/bin/cmd_watchdog start 60000") && !system("/usr/bin/cmd_watchdog feed")) {
        struct work work = {.job = job};
        pthread_t thread;
        err = "Cannot start operation";
        if (!pthread_create(&thread, NULL, run, &work)) {
            uint32_t fed = milliseconds();
            int result;
            while ((result = pthread_tryjoin_np(thread, NULL)) == EBUSY) {
                tick();
                if (milliseconds() - fed >= 4000) {
                    if (system("/usr/bin/cmd_watchdog feed")) fputs("Watchdog feed failed\n", stdout);
                    fed = milliseconds();
                }
            }
            if (result) abort(); /* Never resume the menu with a live writer. */
            err = work.error;
        }
    }
    if (system("/usr/bin/cmd_watchdog stop")) fputs("Cannot stop watchdog\n", stderr);
    return err;
}

const char *restart(const char *title, int recovery) {
    if (spl_unsafe() || userdata_interrupted() || (recovery && recovery_incomplete()) ||
        (!recovery && install_state() != NO_REQUEST)) return "Unsafe boot target";
    const char *err = eject_card();
    if (err) return err;
    view_busy(title, recovery ? "Booting Recovery" : "Booting MainOS");
    sync();
    sleep(1);
    reboot(RB_AUTOBOOT);
    return "System reboot failed";
}

/* Neither operation selects a slot. Only the idle menu can request one. */
const char *power_action(enum power_action action) {
    if (spl_unsafe() || userdata_interrupted() || recovery_incomplete() ||
        install_state() != NO_REQUEST) return "Recovery is not idle";
    const char *err = eject_card();
    if (err) return err;
    view_power(action);
    sync();
    sleep(1);
    if (action == ENTER_MASK_ROM) return platform_mask_rom();
    reboot(RB_POWER_OFF);
    return "System did not power off";
}

int main(void) {
    const char *err = recovery_lock();
    if (platform_open() || view_init()) {
        fputs("Cannot initialize DISC recovery display\n", stderr);
    } else if (platform_open_controls()) {
        fputs("Cannot initialize DISC recovery buttons\n", stderr);
        const struct page locked = {.title = "Recovery locked", .message = "Buttons unavailable",
            .warning = "No writes allowed", .footer = "Power off to exit", .error = 1};
        view_show(&locked, 0);
    } else {
        for (;;) {
            recovery_menu(err);
            err = recovery_lock();
        }
    }
    platform_close();
    if (!err) device_unlock();
    return EXIT_FAILURE;
}
