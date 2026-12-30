/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Exercise the actual display, GPIO startup and LVGL flush. Script only
 * navigation and storage operations: this also runs on the DISC itself. */
#define _GNU_SOURCE
#include "../recovery/platform.c"
#include "menu.h"
static enum key scripted_poll(void);
static void capture_busy(const char *title, const char *message);
static void capture_power(enum power_action action);
/* The RAM diagnostic must never touch the actual CPM or reboot the DISC. */
static volatile uint32_t simulated_slpc;
#define platform_mask_rom() reboot_to_rom(&simulated_slpc)
#define view_busy capture_busy
#define view_power capture_power
#define platform_poll scripted_poll
#define main hardware_main
#include "../recovery/main.c"
#undef main
#undef platform_poll
#undef view_busy
#undef view_power
#undef platform_mask_rom
#include <assert.h>
#include <setjmp.h>
#include <string.h>

static lv_color_t frame[SIDE][SIDE];
static enum install_state state;
static enum boot_image spl;
static enum backup_target saved_target;
static int unsafe, mounted, injected, saved, writes, reviewed, restored, rebooted;
static int synced, powered_off, boot_selected, fail_reboot;
static int interrupted_data, interrupted_recovery, missing_folders;
static const char *sequence, *capture;
static int collect, missing_backup, no_sd, busy_sd, no_gauge, empty, many;
static enum operation fail_op;
static const char *failure;
static const char *expected_path;
static jmp_buf end;
static int clock_invalid, clock_failed, clock_writes;
static struct rtc_date last_clock;

int __wrap_rtc_load(struct rtc_date *date) {
    *date = (struct rtc_date){{2026, 12, 22, 9, 54, 0}};
    return clock_invalid;
}

const char *__wrap_rtc_save(const struct rtc_date *date) {
    ++clock_writes;
    if (clock_failed) return "Cannot verify RTC";
    last_clock = *date;
    return NULL;
}

static void snapshot(void) {
    assert(platform_ready() && !await_frame);
    assert(mode.bits_per_pixel == 32 && !mode.xoffset && !mode.yoffset);
    assert(fixed.line_length == sizeof frame[0]);
    const lv_color_t *pixels = (const lv_color_t *)memory;
    for (int y = 0; y < SIDE; ++y)
        for (int x = 0; x < SIDE; ++x)
            frame[SIDE - 1 - y][SIDE - 1 - x] = *pixels++;
}

static void shot(const char *name) {
    snapshot();
    char path[80];
    snprintf(path, sizeof path, ".build/recovery/%s.bgra", name);
    FILE *f = fopen(path, "wb");
    assert(f && fwrite(frame, sizeof frame, 1, f) == 1 && !fclose(f));
    for (int y = 0; y < SIDE; y++) {
        for (int x = 0; x < SIDE; x++) {
            int dx = x - 180, dy = y - 180;
            if (dx * dx + dy * dy >= 180 * 180) assert(frame[y][x].full == frame[0][0].full);
        }
    }
}

static void capture_busy(const char *title, const char *message) {
    view_busy(title, message);
    if (collect) shot(!strcmp(title, "Rebooting") ? message : title);
}

static void capture_power(enum power_action action) {
    view_power(action);
    if (collect) shot(action == POWER_OFF ? "Powering off" : "Entering Mask ROM");
}

/* A nonzero centre permits changes only within the scrolling row. */
static void compare_frame(int centre) {
    const lv_color_t *pixels = (const lv_color_t *)memory;
    unsigned changed = 0;
    for (int y = SIDE - 1; y >= 0; --y) {
        for (int x = SIDE - 1; x >= 0; --x) {
            if (frame[y][x].full == (pixels++)->full) continue;
            assert(centre && abs(y - centre) < 20);
            ++changed;
        }
    }
    assert(!centre || changed > 0);
}

static void check_motion(int centre) {
    snapshot();
    for (int i = 0; i < 10; ++i) { lv_tick_inc(100); lv_timer_handler(); }
    compare_frame(centre);
}

/* Feed held GPIO levels through the same gate as the live menu. No writes
 * to the device's GPIO files, including in the RAM-only diagnostic. */
static struct gate held;
static uint32_t held_time;
static enum key hold(int mask) {
    if (held.sample != mask) {
        held = (struct gate){.armed = true};
        assert(edge(&held, mask, held_time, false) == NAV_NONE);
        held_time += 30;
    } else held_time += 550;
    return edge(&held, mask, held_time, false);
}

static enum key scripted_poll(void) {
    assert(platform_poll() != NAV_LOST);
    if (await_frame) return NAV_NONE;
    switch (*sequence++) {
    case 'X': {
        shot("startup");
        FILE *f = fopen(".build/recovery/startup.raw", "wb");
        assert(f && fwrite(memory, sizeof frame, 1, f) == 1 && !fclose(f));
        break;
    }
    case 'u': return NAV_PREV;
    case 'd': return NAV_NEXT;
    case 'p': return NAV_SELECT;
    case 'b': return NAV_BACK;
    case '+': return hold(1);
    case '-': return hold(2);
    case '*': return hold(4);
    case 'H':
        shot("home");
        /* Icons alone aren't enough: every menu row needs distinct text
         * between the left glyph and the right edge of the selection. */
        for (int i = 0; i < 6; ++i) {
            unsigned ink = 0;
            for (int y = 101 + i * 34; y < 120 + i * 34; ++y)
                for (int x = 89; x < 272; ++x)
                    ink += frame[y][x].ch.red > 160;
            assert(ink > 60);
        }
        break;
    case 'P': shot("custom-spl"); break;
    case 'F': shot("failed"); break;
    case 'I': shot("install"); break;
    case 'L': shot("log"); break;
    case 'S': shot("spl"); break;
    case 'B': shot("backup"); break;
    case 'R': shot("restore"); break;
    case 'W': shot("locked"); break;
    case 'M': check_motion(186); break;
    case 'N': check_motion(218); break;
    case 'T': check_motion(0); break;
    case '[': snapshot(); break;
    case ']': compare_frame(0); break;
    case 0:
        if (capture) shot(capture);
        longjmp(end, 1);
    default: assert(0);
    }
    return NAV_NONE;
}

int __wrap_system(const char *command) { assert(strstr(command, "cmd_watchdog")); return 0; }
void __wrap_sync(void) { synced = 1; }
unsigned __wrap_sleep(unsigned seconds) { (void)seconds; return 0; }
int __wrap_reboot(int cmd) {
    assert(synced && !unsafe && !mounted && state == NO_REQUEST);
    if (cmd == RB_POWER_OFF) ++powered_off;
    else {
        assert(cmd == RB_AUTOBOOT);
        ++rebooted;
    }
    if (fail_reboot) return -1;
    longjmp(end, 1);
}

enum install_state install_state(void) { return state; }
int spl_unsafe(void) { return unsafe; }
int userdata_interrupted(void) { return interrupted_data; }
int recovery_incomplete(void) { return interrupted_recovery; }
int main_backup_sha(unsigned char sha[SHA_LEN]) {
    memset(sha, 0x11, SHA_LEN);
    return state == RUNNING && !missing_backup;
}
const char *mount_card(void) {
    if (no_sd) return "Insert SD card";
    mounted = 1;
    return NULL;
}
const char *eject_card(void) {
    if (busy_sd) return "Cannot unmount SD";
    mounted = 0;
    return NULL;
}
int card_mounted(void) { return mounted; }
void status_line(char text[64]) {
    snprintf(text, 64, "%s  ·  %s", no_sd ? "USB power" : no_gauge ? "Battery unknown" : "Battery 77%",
             no_sd ? "No SD" : mounted ? "SD mounted" : "SD unmounted");
}
const char *list_files(struct listing *files, const char *folder, int restore) {
    static const char *const root[] = {"Archives", "Empty", "Music", "Photos", "Updates",
        "DiscOS-2.71.squashfs", "DiscOS-2.72.squashfs", "DiscOS-2.73.squashfs",
        "MainOS-December.squashfs", "Stock.squashfs"};
    *files = (struct listing){0};
    if (restore && *folder && (!strncmp(folder, "backup/", 7) || !strcmp(folder, "backup"))) {
        int parent = !strcmp(folder, "backup");
        const char *start = backup_folder[restore - 1];
        assert(parent || !strcmp(folder, start));
        if (missing_folders > parent) {
            files->missing = 1;
            return "Cannot open SD folder";
        }
        if (empty) return eject_card();
        files->count = parent ? 1 : 2;
        files->entries = calloc(files->count, sizeof *files->entries);
        assert(files->entries);
        if (parent) {
            files->entries[0].folder = 1;
            strcpy(files->entries[0].name, strrchr(start, '/') + 1);
        } else {
            const char *ext[] = {"squashfs", "squashfs", "bin", "ubifs"};
            for (int i = 0; i < files->count; ++i)
                snprintf(files->entries[i].name, NAME_MAX, "2026-12-22T09-54-%02dZ.%s", i, ext[restore - 1]);
        }
        return eject_card();
    }
    if (empty || !strcmp(folder, "Empty")) return eject_card();
    int count = many ? (*folder ? 1 : 10) : restore ? 2 : 1;
    files->entries = calloc(count, sizeof *files->entries);
    assert(files->entries);
    files->count = count;
    for (int i = 0; i < count; ++i) {
        struct card_entry *item = files->entries + i;
        if (many && !*folder) {
            item->folder = i < 5;
            if (restore && !item->folder) snprintf(item->name, sizeof item->name, "MainOS-%d.mtd", 20 + i);
            else strcpy(item->name, root[i]);
        } else if (!strcmp(folder, "Archives")) {
            item->folder = 1;
            strcpy(item->name, "2026");
        } else if (*folder) {
            assert(!strcmp(folder, "Archives/2026"));
            strcpy(item->name, restore ? "MainOS.mtd" : "DiscOS-2.73-December.squashfs");
        } else if (restore) {
            unsigned char hash[SHA_LEN];
            char hex[65];
            for (unsigned j = 0; j < SHA_LEN; ++j) hash[j] = j * 7 + i;
            sha_text(hash, hex);
            snprintf(item->name, sizeof item->name, "%s.squashfs", hex);
        } else strcpy(item->name, "DiscOS-2.73.squashfs");
    }
    return eject_card();
}
const char *read_log(char *text, size_t capacity) {
    if (no_sd) return "No recovery log on SD";
    snprintf(text, capacity, "%s", empty ? "" : many ?
             "Image found\nReading MainOS\nBackup verified\nChecking image: DiscOS-December.squashfs\nImage verified\n"
             "Writing MainOS\nWrite interrupted\nNAND verification failed\n" :
             "Backup verified\nWrite interrupted\nNAND verification failed\n");
    return eject_card();
}

const char *run_job(struct job *job) {
    assert(!unsafe);
    mounted = 0;
    if (failure && job->op == fail_op) return failure;
    switch (job->op) {
    case AUTO: assert(state == READY); break;
    case RETRY: assert(state == RUNNING || state == CHECKING); break;
    case REVIEW: case SAVE:
        if (job->op == REVIEW) {
            if (expected_path) assert(job->file && !strcmp(job->file, expected_path));
            job->installed = spl;
            if (job->target == BACKUP_SPL)
                job->spl_target = boot_custom(spl) ? BOOT_JUL_STOCK : BOOT_JUL_CUSTOM;
            ++reviewed;
        } else {
            assert(state == NO_REQUEST && job->target < BACKUP_COUNT);
            saved_target = job->target;
            job->installed = spl;
            ++saved;
        }
        for (unsigned i = 0; i < SHA_LEN; ++i) job->sha[i] = i * 7;
        return NULL;
    case APPLY:
        assert(reviewed && job->sha[31] == 217 && (job->file || state == RUNNING));
        restored += job->restore;
        saved_target = job->target;
        if (job->target == BACKUP_SPL) spl = job->spl_target;
        if (job->target == BACKUP_USERDATA) interrupted_data = 0;
        if (job->target == BACKUP_RECOVERY) interrupted_recovery = 0;
        break;
    case BOOT_MAIN: case BOOT_RECOVERY:
        assert(state == NO_REQUEST || (job->op == BOOT_MAIN && state == CHECKING));
        state = NO_REQUEST;
        boot_selected = job->op;
        return NULL;
    case CHECK_SPL:
        job->installed = spl;
        if (job->restore) {
            memset(job->sha, 0x8c, SHA_LEN);
            strcpy(job->rescue, "backup/SPL/2026-12-22T09-54-00Z.bin");
        }
        return NULL;
    case CHANGE_SPL:
        assert(job->installed == spl && state == NO_REQUEST);
        spl = boot_custom(spl) ? BOOT_JUL_STOCK : BOOT_JUL_CUSTOM;
        ++writes;
        return NULL;
    }
    ++writes;
    if (injected) { state = RUNNING; injected = 0; return "NAND verification failed"; }
    state = NO_REQUEST;
    return NULL;
}

static void drive(enum install_state initial, const char *commands) {
    sequence = commands;
    state = initial;
    rebooted = writes = reviewed = restored = saved = 0;
    synced = powered_off = boot_selected = 0;
    simulated_slpc = 0;
    if (!setjmp(end)) recovery_menu(NULL);
}

static void screen(const char *name, enum install_state initial, const char *keys) {
    capture = name;
    drive(initial, keys);
    capture = NULL;
}

static void error_screen(const char *name, const char *keys, enum operation op, const char *error) {
    fail_op = op;
    failure = error;
    screen(name, NO_REQUEST, keys);
    failure = NULL;
}

/* Optional QEMU review pass. The RAM diagnostic runs only the assertions. */
static void review_menus(void) {
    unsafe = 0;
    spl = BOOT_JUL_STOCK;
    screen("advanced", NO_REQUEST, "uup");
    screen("advanced-mount", NO_REQUEST, "uupd");
    screen("advanced-eject", NO_REQUEST, "uupdd");
    screen("advanced-restore", NO_REQUEST, "uupddd");
    screen("advanced-clock", NO_REQUEST, "uupuuu");
    screen("clock-manual", NO_REQUEST, "uupuuup");
    clock_invalid = 1;
    screen("clock-year", NO_REQUEST, "");
    screen("clock-month", NO_REQUEST, "p");
    screen("clock-day", NO_REQUEST, "pp");
    screen("clock-hour", NO_REQUEST, "ppp");
    screen("clock-minute", NO_REQUEST, "pppp");
    screen("clock-second", NO_REQUEST, "ppppp");
    screen("clock-skip", NO_REQUEST, "b");
    clock_failed = 1;
    screen("clock-failed", NO_REQUEST, "pppppp");
    clock_failed = clock_invalid = 0;
    screen("advanced-about", NO_REQUEST, "uupuu");
    screen("advanced-back", NO_REQUEST, "uupu");
    screen("about", NO_REQUEST, "uupuup");
    screen("reboot", NO_REQUEST, "up");
    screen("reboot-recovery", NO_REQUEST, "upd");
    screen("reboot-usb", NO_REQUEST, "updd");
    screen("power-off", NO_REQUEST, "upddd");
    fail_reboot = 1;
    screen("usb-failed", NO_REQUEST, "upddp");
    screen("power-failed", NO_REQUEST, "updddp");
    fail_reboot = 0;
    screen("images", NO_REQUEST, "p");
    screen("install-action", NO_REQUEST, "ppd");
    screen("backup-targets", NO_REQUEST, "dp");
    screen("backup-prompt", NO_REQUEST, "dpp");
    screen("backup-action", NO_REQUEST, "dppd");
    screen("backup-recovery", NO_REQUEST, "dpdp");
    screen("backup-spl", NO_REQUEST, "dpddp");
    screen("backup-userdata", NO_REQUEST, "dpdddp");
    screen("recovery-saved", NO_REQUEST, "dpdpdp");
    screen("stock-saved", NO_REQUEST, "dpddpdp");
    screen("userdata-saved", NO_REQUEST, "dpdddpdp");
    screen("restore-targets", NO_REQUEST, "ddp");
    screen("backups", NO_REQUEST, "ddpp");
    screen("backups-next", NO_REQUEST, "ddppd");
    screen("restore-action", NO_REQUEST, "ddpppd");
    screen("recovery-picker", NO_REQUEST, "ddpdp");
    screen("recovery-action", NO_REQUEST, "ddpdppd");
    screen("recovery-done", NO_REQUEST, "ddpdppdp");
    screen("spl-picker", NO_REQUEST, "ddpddp");
    screen("custom-action", NO_REQUEST, "ddpddppd");
    screen("userdata-picker", NO_REQUEST, "ddpdddp");
    screen("userdata-action", NO_REQUEST, "ddpdddppd");
    screen("backup-parent", NO_REQUEST, "ddpdddpup");
    interrupted_data = 1;
    screen("userdata-retry", NO_REQUEST, "");
    interrupted_data = 0;
    interrupted_recovery = 1;
    screen("recovery-retry", NO_REQUEST, "");
    interrupted_recovery = 0;
    screen("log-entry", NO_REQUEST, "uuppp");
    screen("mount", NO_REQUEST, "uupdp");
    screen("eject", NO_REQUEST, "uupddp");
    screen("unmounted", NO_REQUEST, "uupddpp");
    no_gauge = 1;
    screen("unknown-charge", NO_REQUEST, "uupddppT");
    no_gauge = 0;
    busy_sd = 1;
    screen("busy", NO_REQUEST, "uupddp");
    screen("keep-sd", RUNNING, "");
    busy_sd = 0;
    mounted = 0;
    no_sd = 1;
    screen("no-sd", NO_REQUEST, "");
    screen("mount-error", NO_REQUEST, "uupdp");
    screen("log-missing", NO_REQUEST, "uupp");
    no_sd = 0;
    many = 1;
    screen("images-first", NO_REQUEST, "p");
    screen("images-middle", NO_REQUEST, "pddddd");
    screen("images-tail", NO_REQUEST, "puuuu");
    screen("images-last", NO_REQUEST, "puu");
    screen("images-wrap", NO_REQUEST, "puud");
    screen("nested", NO_REQUEST, "ppp");
    screen("folder-up", NO_REQUEST, "pppu");
    screen("empty-folder", NO_REQUEST, "pdp");
    screen("folder-return", NO_REQUEST, "pdpp");
    screen("long-confirm", NO_REQUEST, "pppp");
    screen("backup-folders", NO_REQUEST, "ddppupupddddd");
    screen("nested-backup", NO_REQUEST, "ddppupuppp");
    screen("log-last", NO_REQUEST, "uupp");
    screen("log-middle", NO_REQUEST, "uuppuuuu");
    screen("log-back", NO_REQUEST, "uuppd");
    screen("log-first", NO_REQUEST, "uuppdd");
    many = 0;
    empty = 1;
    screen("no-images", NO_REQUEST, "p");
    screen("no-backups", NO_REQUEST, "ddpp");
    screen("log-empty", NO_REQUEST, "uupp");
    empty = 0;
    screen("stock-present", NO_REQUEST, "uupdddp");
    screen("spl-info", NO_REQUEST, "dddp");
    screen("spl-continue", NO_REQUEST, "dddpd");
    screen("spl-action", NO_REQUEST, "dddpdpd");
    screen("spl-installed", NO_REQUEST, "dddpdpdp");
    screen("custom-present", NO_REQUEST, "dddp");
    screen("custom-saved", NO_REQUEST, "dpddpdp");
    screen("stock-prompt", NO_REQUEST, "uupdddp");
    screen("stock-action", NO_REQUEST, "uupdddpd");
    error_screen("spl-failed", "uupdddpdp", CHANGE_SPL, "Need stock SPL backup");
    screen("stock-restored", NO_REQUEST, "uupdddpdp");
    spl = BOOT_UNKNOWN;
    screen("unknown-saved", NO_REQUEST, "dpddpdp");
    assert(saved == 1 && saved_target == BACKUP_SPL && !writes);
    screen("unknown-spl", NO_REQUEST, "dddp");
    error_screen("spl-check", "dddp", CHECK_SPL, "SPL ECC check failed");
    error_screen("check-failed", "pp", REVIEW, "Selected file changed");
    error_screen("install-stopped", "ppdp", APPLY, "Image changed on SD");
    error_screen("backup-failed", "dppdp", SAVE, "Cannot mount SD card");
    error_screen("reboot-failed", "upp", BOOT_MAIN, "Unsafe boot target");
    screen("untouched", CHECKING, "");
    screen("boot-mainos", CHECKING, "u");
    screen("cancel-prompt", CHECKING, "up");
    screen("cancel-action", CHECKING, "upd");
    screen("interrupted", RUNNING, "");
    screen("choose-image", RUNNING, "d");
    screen("failed-restore", RUNNING, "dd");
    screen("rollback", RUNNING, "ddp");
    screen("rollback-action", RUNNING, "ddpd");
    missing_backup = 1;
    screen("no-rollback", RUNNING, "ddp");
    unsafe = 1;
    screen("unsafe", NO_REQUEST, "");
}

int main(int argc, char **argv) {
    collect = argc == 2 && !strcmp(argv[1], "--review");
    assert(!platform_open() && !view_init() && !platform_open_controls());
    sequence = "X";
    if (!setjmp(end)) recovery_menu("Userdata not mounted");
    /* A pending auto-install cannot start under a bad RTC until the user
     * sets or explicitly skips the clock. POWER crosses back from hour to day. */
    clock_invalid = 1;
    drive(READY, "ppppp");
    assert(!writes && !rebooted && !clock_writes);
    drive(READY, "updpupbdpupdpdp");
    assert(clock_writes == 1 && writes == 1 && rebooted);
    assert(!memcmp(last_clock.value, (int[]){2027, 11, 22, 10, 53, 59}, sizeof last_clock.value));
    clock_failed = 1;
    drive(READY, "pppppp");
    assert(clock_writes == 2 && !writes && !rebooted);
    clock_failed = 0;
    drive(READY, "bdp");
    assert(clock_writes == 2 && writes == 1 && rebooted);
    clock_invalid = 0;
    drive(NO_REQUEST, "uupuuu[pupbb]");
    assert(clock_writes == 2 && !writes);
    drive(NO_REQUEST, "uupuuu[ppppppp]");
    assert(clock_writes == 3 && !writes);
    drive(NO_REQUEST, "HTppITp");
    assert(reviewed == 1 && !writes && !rebooted); /* Cancel by default */
    missing_folders = 2;
    drive(NO_REQUEST, "ddppMdNdT"); /* Legacy card: two overflowing names, then Back. */
    missing_folders = 0;
    many = 1;
    /* PLAY must leave the new folder list alone. Each volume hold must
     * move exactly as far as three separate taps in the other direction. */
    drive(NO_REQUEST, "*[**][---uuu]ddd[+++ddd]");
    assert(!reviewed && !writes);
    expected_path = "Archives/2026/DiscOS-2.73-December.squashfs";
    drive(NO_REQUEST, "puuddppp"); /* Last -> Back -> first -> nested image. */
    assert(reviewed == 1 && !writes);
    expected_path = "Archives/2026/MainOS.mtd";
    drive(NO_REQUEST, "ddppupupppp"); /* MainOS -> backup -> SD -> Archives -> 2026 */
    assert(reviewed == 1 && !writes);
    missing_folders = 1;
    drive(NO_REQUEST, "ddppupppp"); /* Start in backup/ when MainOS/ isn't there. */
    assert(reviewed == 1 && !writes);
    missing_folders = 2;
    drive(NO_REQUEST, "ddppppp"); /* No backup/ either: start at SD root. */
    assert(reviewed == 1 && !writes);
    missing_folders = 0;
    expected_path = "DiscOS-2.71.squashfs";
    drive(NO_REQUEST, "pdppddddp"); /* Empty, .., refocus Empty, then first file. */
    assert(reviewed == 1 && !writes);
    expected_path = NULL;
    drive(NO_REQUEST, "pppupupup"); /* Ascend twice; Back returns to the main menu. */
    assert(!reviewed && !writes);
    /* The newest line scrolls. Compare full frames on the stationary Back
     * row after each trip through all eight entries, independent of timing. */
    drive(NO_REQUEST, "uuppd[ddddddddd][uuuuuuuuu]"
                      "uuuu[pp]uMdT"); /* Return in place, then check focused-only motion. */
    assert(!writes && !rebooted);
    many = 0;
    drive(NO_REQUEST, "ppdp");
    assert(writes == 1 && rebooted && !restored);
    drive(NO_REQUEST, "dpup");
    assert(!saved && !writes);
    drive(NO_REQUEST, "dppp");
    assert(!saved && !writes);
    drive(NO_REQUEST, "dppdpB");
    assert(saved == 1 && saved_target == BACKUP_MAIN && !writes);
    drive(NO_REQUEST, "dpdpdp");
    assert(saved == 1 && saved_target == BACKUP_RECOVERY && !writes);
    drive(NO_REQUEST, "dpddpdp");
    assert(saved == 1 && saved_target == BACKUP_SPL && !writes);
    drive(NO_REQUEST, "dpdddpdp");
    assert(saved == 1 && saved_target == BACKUP_USERDATA && !writes);
    drive(NO_REQUEST, "ddpup");
    assert(!reviewed && !writes && !saved);
    expected_path = "backup/MainOS/2026-12-22T09-54-00Z.squashfs";
    drive(NO_REQUEST, "ddpppRTdp");
    assert(restored && saved_target == BACKUP_MAIN && rebooted);
    expected_path = "backup/Recovery/2026-12-22T09-54-00Z.squashfs";
    drive(NO_REQUEST, "ddpdppp");
    assert(reviewed == 1 && !writes);
    drive(NO_REQUEST, "ddpdppdp");
    assert(restored && saved_target == BACKUP_RECOVERY && !rebooted);
    interrupted_recovery = 1;
    drive(NO_REQUEST, "ppdpp");
    assert(restored && !interrupted_recovery && rebooted);
    expected_path = "backup/userdata/2026-12-22T09-54-00Z.ubifs";
    drive(NO_REQUEST, "ddpdddppp");
    assert(reviewed == 1 && !writes);
    drive(NO_REQUEST, "ddpdddppdp");
    assert(restored && saved_target == BACKUP_USERDATA && !rebooted);
    interrupted_data = 1;
    drive(READY, "up"); /* No boot action when userdata is incomplete. */
    assert(!writes && !rebooted && interrupted_data);
    drive(NO_REQUEST, "ppdp");
    assert(restored && !interrupted_data && !rebooted);
    expected_path = NULL;
    drive(NO_REQUEST, "uuppL");
    assert(!writes && !rebooted);
    /* About -> Back restores the same Advanced selection, not the home screen. */
    drive(NO_REQUEST, "uupuu[pp]pTpdp");
    assert(!writes && !rebooted && !saved && !reviewed);
    spl = BOOT_JUL_STOCK;
    drive(NO_REQUEST, "dddpp"); /* Cancel the explanation. */
    assert(!writes && spl == BOOT_JUL_STOCK);
    drive(NO_REQUEST, "dddpdpp"); /* Continue, then default Cancel at the write warning. */
    assert(!writes && spl == BOOT_JUL_STOCK);
    drive(NO_REQUEST, "dddPpdpSdp");
    assert(writes == 1 && spl == BOOT_JUL_CUSTOM && !rebooted);
    drive(NO_REQUEST, "dddpp");
    assert(!writes && spl == BOOT_JUL_CUSTOM);
    expected_path = "backup/SPL/2026-12-22T09-54-00Z.bin";
    drive(NO_REQUEST, "ddpddppp");
    assert(!writes && reviewed && spl == BOOT_JUL_CUSTOM);
    drive(NO_REQUEST, "ddpddppdp");
    assert(writes == 1 && restored && spl == BOOT_JUL_STOCK);
    drive(NO_REQUEST, "ddpddppdp");
    assert(writes == 1 && restored && spl == BOOT_JUL_CUSTOM);
    expected_path = NULL;
    drive(NO_REQUEST, "uupdddpdp");
    assert(writes == 1 && spl == BOOT_JUL_STOCK);
    drive(READY, "");
    assert(writes == 1 && !reviewed && rebooted);
    injected = 1;
    drive(READY, "Fp");
    assert(writes == 2 && rebooted);
    drive(CHECKING, "updp");
    assert(!writes && rebooted);
    drive(RUNNING, "upL"); /* wrap selects log, never a reboot */
    assert(!writes && !rebooted && state == RUNNING);
    drive(RUNNING, "dppdp");
    assert(writes == 1 && reviewed && rebooted);
    drive(RUNNING, "ddpdp");
    assert(writes == 1 && restored && rebooted);
    drive(NO_REQUEST, "upp");
    assert(!writes && rebooted && boot_selected == BOOT_MAIN && !simulated_slpc);
    drive(NO_REQUEST, "updp");
    assert(!writes && rebooted && boot_selected == BOOT_RECOVERY && !simulated_slpc);
    drive(NO_REQUEST, "upup");
    assert(!writes && !boot_selected && !rebooted && !powered_off && !simulated_slpc);
    drive(NO_REQUEST, "upddp");
    assert(!writes && !boot_selected && rebooted && !powered_off && simulated_slpc == 0x42575302);
    drive(NO_REQUEST, "updddp");
    assert(!writes && !boot_selected && !rebooted && powered_off && !simulated_slpc);
    busy_sd = 1;
    drive(NO_REQUEST, "upddp");
    assert(mounted && !boot_selected && !rebooted && !powered_off && !simulated_slpc);
    drive(NO_REQUEST, "updddp");
    assert(mounted && !boot_selected && !rebooted && !powered_off && !simulated_slpc);
    busy_sd = 0;
    fail_reboot = 1;
    drive(NO_REQUEST, "upddp");
    assert(rebooted == 1 && !boot_selected && !powered_off && !simulated_slpc);
    drive(NO_REQUEST, "updddp");
    assert(powered_off == 1 && !boot_selected && !rebooted && !simulated_slpc);
    fail_reboot = 0;
    drive(INVALID_REQUEST, "W");
    assert(!writes && !rebooted);
    unsafe = 1;
    drive(NO_REQUEST, "");
    assert(!writes && !rebooted);
    if (collect) review_menus();
    platform_close();
    puts("MIPS LVGL: menu, approvals, focused marquee, static digest, rollback, unsafe states and reboot passed");
    return 0;
}
