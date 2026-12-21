/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Exercise the actual display, GPIO startup and LVGL flush. Script only
 * navigation and storage operations: this also runs on the DISC itself. */
#define _GNU_SOURCE
#include "../recovery/platform.c"
static enum key scripted_poll(void);
#define platform_poll scripted_poll
#define main hardware_main
#include "../recovery/main.c"
#undef main
#undef platform_poll
#include <assert.h>
#include <setjmp.h>
#include <string.h>

static lv_color_t frame[SIDE][SIDE];
static enum install_state state;
static enum boot_image spl;
static int unsafe, mounted, injected, saved, writes, reviewed, restored, rebooted;
static const char *sequence;
static jmp_buf end;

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
    case 'H':
        shot("home");
        /* Icons alone aren't enough: every menu row needs distinct text
         * between the left glyph and the right edge of the selection. */
        for (int i = 0; i < ROWS; ++i) {
            unsigned ink = 0;
            for (int y = 101 + i * 34; y < 120 + i * 34; ++y)
                for (int x = 89; x < 272; ++x)
                    ink += frame[y][x].ch.red > 160;
            assert(ink > 60);
        }
        break;
    case 'P': shot("play"); break;
    case 'F': shot("failed"); break;
    case 'I': shot("install"); break;
    case 'L': shot("log"); break;
    case 'S': shot("spl"); break;
    case 'B': shot("backup"); break;
    case 'R': shot("restore"); break;
    case 'W': shot("locked"); break;
    case 'M': {
        lv_color_t row[40][SIDE];
        snapshot();
        memcpy(row, &frame[150], sizeof row);
        for (int i = 0; i < 10; ++i) { lv_tick_inc(100); lv_timer_handler(); }
        shot("marquee");
        assert(memcmp(row, &frame[150], sizeof row)); /* actual digest pixels move */
        break;
    }
    case 0: longjmp(end, 1);
    default: assert(0);
    }
    return NAV_NONE;
}

int __wrap_system(const char *command) { assert(strstr(command, "cmd_watchdog")); return 0; }
void __wrap_sync(void) {}
unsigned __wrap_sleep(unsigned seconds) { (void)seconds; return 0; }
int __wrap_reboot(int cmd) {
    assert(cmd == RB_AUTOBOOT && !unsafe && !mounted && state == NO_REQUEST);
    ++rebooted;
    longjmp(end, 1);
}

enum install_state install_state(void) { return state; }
int spl_unsafe(void) { return unsafe; }
int main_backup_sha(unsigned char sha[SHA_LEN]) { memset(sha, 0x11, SHA_LEN); return state == RUNNING; }
const char *mount_card(void) { mounted = 1; return NULL; }
const char *eject_card(void) { mounted = 0; return NULL; }
int card_mounted(void) { return mounted; }
void status_line(char text[64]) { strcpy(text, "Battery 77%  ·  SD mounted"); }
const char *list_files(struct listing *files, int restore) {
    files->count = 1;
    if (restore) snprintf(files->path[0], FILE_BYTES, "mainos-backups/%064d.squashfs", 1);
    else strcpy(files->path[0], "DiscOS-2.73.squashfs");
    return eject_card();
}
const char *read_log(char *text, size_t capacity) {
    snprintf(text, capacity, "Backup verified\nWrite interrupted\nNAND verification failed\n");
    return eject_card();
}

const char *run_job(struct job *job) {
    assert(!unsafe);
    mounted = 0;
    switch (job->op) {
    case AUTO: assert(state == READY); break;
    case RETRY: assert(state == RUNNING || state == CHECKING); break;
    case REVIEW: case SAVE:
        if (job->op == REVIEW) ++reviewed;
        else ++saved;
        for (unsigned i = 0; i < SHA_LEN; ++i) job->sha[i] = i * 7;
        return NULL;
    case APPLY:
        assert(reviewed && job->sha[31] == 217 && job->file);
        restored += job->restore;
        break;
    case BOOT_MAIN: assert(state == CHECKING || state == NO_REQUEST); state = NO_REQUEST; return NULL;
    case BOOT_RECOVERY: assert(state == NO_REQUEST); return NULL;
    case CHECK_SPL: job->installed = spl; return NULL;
    case CHANGE_SPL:
        assert(job->installed == spl && state == NO_REQUEST);
        spl = spl == BOOT_PLAY ? BOOT_STOCK : BOOT_PLAY;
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
    if (!setjmp(end)) recovery_menu(NULL);
}

int main(void) {
    assert(!platform_open() && !view_init() && !platform_open_controls());
    sequence = "X";
    if (!setjmp(end)) recovery_menu("Userdata not mounted");
    drive(NO_REQUEST, "HppIMp");
    assert(reviewed == 1 && !writes && !rebooted); /* Cancel by default */
    drive(NO_REQUEST, "ppdp");
    assert(writes == 1 && rebooted && !restored);
    drive(NO_REQUEST, "dpdpB");
    assert(saved && !writes);
    drive(NO_REQUEST, "ddppRdp");
    assert(restored && rebooted);
    drive(NO_REQUEST, "uuppL");
    assert(!writes && !rebooted);
    spl = BOOT_STOCK;
    drive(NO_REQUEST, "dddpp");
    assert(!writes && spl == BOOT_STOCK);
    drive(NO_REQUEST, "dddPpSdp");
    assert(writes == 1 && spl == BOOT_PLAY && !rebooted);
    drive(NO_REQUEST, "dddpp");
    assert(!writes && spl == BOOT_PLAY);
    drive(NO_REQUEST, "uupdddpdp");
    assert(writes == 1 && spl == BOOT_STOCK);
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
    assert(!writes && rebooted);
    drive(NO_REQUEST, "updp");
    assert(!writes && rebooted);
    drive(INVALID_REQUEST, "W");
    assert(!writes && !rebooted);
    unsafe = 1;
    drive(NO_REQUEST, "");
    assert(!writes && !rebooted);
    platform_close();
    puts("MIPS LVGL: menu, approvals, scrolling digest, rollback, unsafe states and reboot passed");
    return 0;
}
