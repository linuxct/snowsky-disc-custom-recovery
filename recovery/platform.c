/* SPDX-License-Identifier: AGPL-3.0-or-later */
#include <errno.h>
#include <fcntl.h>
#include <glob.h>
#include <linux/fb.h>
#include <linux/input.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/reboot.h>
#include <unistd.h>
#include "lvgl/lvgl.h"
#include "evdev.h"
#include "gpio.h"
#include "platform.h"

enum { SIDE = 360, PRESS_MS = 30, RELEASE_MS = 60, HOLD_MS = 500, STEP_MS = 180 };
_Static_assert(sizeof(lv_color_t) == 4, "DISC requires the SDK's 32-bit LVGL configuration");
static int fb = -1, keys = -1;
static struct fb_fix_screeninfo fixed;
static struct fb_var_screeninfo mode;
static unsigned char *memory = MAP_FAILED;
static lv_disp_t *display;
static lv_indev_t *touch;
static bool ready, await_frame;

/* The recovery kernel need not support two pages or WAITFORVSYNC. Use only
 * the visible rectangle, including its actual offset and scanline padding. */
static bool valid_layout(const struct fb_var_screeninfo *v, const struct fb_fix_screeninfo *f) {
    unsigned bytes = v->bits_per_pixel / 8;
    if (v->bits_per_pixel != 32 && v->bits_per_pixel != 16) return false;
    if (v->xres != SIDE || v->yres != SIDE ||
        v->xres_virtual < SIDE || v->xoffset > v->xres_virtual - SIDE ||
        v->yres_virtual < SIDE || v->yoffset > v->yres_virtual - SIDE ||
        f->line_length % bytes || f->line_length / bytes < SIDE ||
        v->xoffset > f->line_length / bytes - SIDE ||
        f->smem_len / f->line_length < SIDE ||
        v->yoffset > f->smem_len / f->line_length - SIDE) return false;
    if (v->red.msb_right || v->green.msb_right || v->blue.msb_right || v->blue.offset) return false;
    if (bytes == 2)
        return v->red.offset == 11 && v->green.offset == 5 && v->red.length == 5 &&
               v->green.length == 6 && v->blue.length == 5 && !v->transp.length;
    return v->red.offset == 16 && v->green.offset == 8 && v->red.length == 8 &&
           v->green.length == 8 && v->blue.length == 8 &&
           (!v->transp.length || (v->transp.offset == 24 && v->transp.length == 8));
}

static void flush(lv_disp_drv_t *drv, const lv_area_t *area, lv_color_t *pixels) {
    if (area->x1 < 0 || area->y1 < 0 || area->x2 >= SIDE || area->y2 >= SIDE ||
        area->x1 > area->x2 || area->y1 > area->y2) ready = false;
    if (ready) {
        unsigned width = area->x2 - area->x1 + 1;
        unsigned left = (mode.xoffset + area->x1) * (mode.bits_per_pixel / 8);
        for (int y = area->y1; y <= area->y2; ++y) {
            unsigned char *dst = memory + (mode.yoffset + y) * fixed.line_length + left;
            if (mode.bits_per_pixel == 32) memcpy(dst, pixels, width * sizeof *pixels);
            else for (unsigned x = 0; x < width; ++x) ((uint16_t *)dst)[x] = lv_color_to16(pixels[x]);
            pixels += width;
        }
        /* As in v18 cmd_fb display, submit the page only once per frame. */
        if (lv_disp_flush_is_last(drv)) {
            if (ioctl(fb, FBIOPAN_DISPLAY, &mode)) ready = false;
            else if (await_frame) {
                await_frame = false;
                lv_indev_wait_release(touch);
            }
        }
    }
    lv_disp_flush_ready(drv);
}

static void read_touch(lv_indev_drv_t *drv, lv_indev_data_t *data) {
    data->continue_reading = evdev_read(drv, data);
    if (!ready || await_frame) lv_indev_wait_release(touch);
}

/* DISC PB13/14/15 and optional PE31, active low. */
#define GPIO "/sys/class/gpio/"
enum { POWER_BUTTON = 3, POWER_MASK = 1 << POWER_BUTTON };
static bool power_idle;
static struct {
    const char *pin;
    int code;
    enum key action;
    int fd;
} buttons[] = {
    { "45", 251, NAV_PREV, -1 },
    { "46", 252, NAV_NEXT, -1 },
    { "47", 250, NAV_SELECT, -1 },
    [POWER_BUTTON] = { "159", 265, NAV_BACK, -1 },
};
enum { BUTTONS = sizeof buttons / sizeof *buttons, BLOCKED = 1 << BUTTONS };

static int open_button(int i) {
    const char *pin = buttons[i].pin;
    /* Never take over an already claimed pin. Only sample PE31 as-is;
     * unlike the navigation keys, do not set its direction or polarity. */
    if (gpio_write(GPIO "export", pin)) return -1;
    char path[64];
    snprintf(path, sizeof path, GPIO "gpio%s/direction", pin);
    if (i == POWER_BUTTON || !gpio_write(path, "in")) {
        snprintf(path, sizeof path, GPIO "gpio%s/value", pin);
        int fd = open(path, O_RDONLY | O_CLOEXEC);
        if (fd >= 0) return fd;
    }
    gpio_write(GPIO "unexport", pin);
    return -1;
}

static void close_button(int i) {
    if (buttons[i].fd < 0) return;
    close(buttons[i].fd);
    buttons[i].fd = -1;
    gpio_write(GPIO "unexport", buttons[i].pin);
}

static int read_buttons(void) {
    int mask = 0;
    for (int i = 0; i < BUTTONS; ++i) {
        if (i == POWER_BUTTON && buttons[i].fd < 0) continue;
        char level;
        if (pread(buttons[i].fd, &level, 1, 0) != 1 || (level != '0' && level != '1')) {
            if (i != POWER_BUTTON) return -1;
            close_button(i);
            return BLOCKED; /* loss during a press is not a release */
        }
        /* A boot hold or a line stuck low must not disable the other keys. */
        if (i == POWER_BUTTON && !power_idle) {
            power_idle = level == '1';
            continue;
        }
        if (level == '0') mask |= 1 << i;
    }
    return mask;
}

/* x2000_key reports a short press on release. Only volume accepts held
 * codes; long POWER (264) and PLAY gestures must never navigate. */
static int button_mask(unsigned code) {
    if (code == 263) code = 251;
    if (code == 262) code = 252;
    for (int i = 0; i < BUTTONS; ++i) if (buttons[i].code == (int)code) return 1 << i;
    return BLOCKED;
}
static int event_mask(const struct input_event *events, size_t count) {
    int press = 0, repeated = 0;
    for (size_t i = 0; i < count; ++i) {
        const struct input_event *e = &events[i];
        if (e->type == EV_SYN && e->code == SYN_DROPPED) return BLOCKED;
        if (e->type != EV_KEY) continue;
        /* Use the physical state, not the driver's repeat rate or backlog. */
        if (e->value == 2 && (e->code == 262 || e->code == 263)) {
            if ((press && press != e->code) || (repeated && repeated != e->code)) return BLOCKED;
            repeated = e->code;
            continue;
        }
        if (e->value == 1 && !press && !repeated) press = e->code;
        else if (e->value != 0 || e->code != press) return BLOCKED;
    }
    return press ? button_mask(press) : 0;
}

static int held_mask(const unsigned char *down) {
    int mask = 0;
    for (unsigned i = 0; i <= KEY_MAX / 8; ++i) {
        unsigned bits = down[i];
        if (!bits) continue;
        if (mask || (bits & (bits - 1))) return BLOCKED;
        unsigned code = i * 8 + __builtin_ctz(bits);
        if (code != 262 && code != 263) return BLOCKED;
        mask = button_mask(code);
    }
    return mask;
}

static int read_keys(bool armed) {
    struct input_event events[32];
    ssize_t n = read(keys, events, sizeof events);
    if (n == (ssize_t)sizeof events) return BLOCKED; /* backlog: drain before rearming */
    int mask = 0;
    if (n > 0 && n % sizeof *events == 0) mask = event_mask(events, n / sizeof *events);
    else if (n < 0 && errno == EINTR) return BLOCKED;
    else if (n >= 0 || errno != EAGAIN) return -1;
    if (mask != POWER_MASK && (mask || armed)) return mask;
    /* An empty queue isn't proof of release, especially at cold boot.
     * Also reject a short POWER event while another key is still down. */
    unsigned char down[KEY_MAX / 8 + 1] = {0};
    if (ioctl(keys, EVIOCGKEY(sizeof down), down) < 0) return -1;
    if (mask == POWER_MASK) {
        unsigned code = buttons[POWER_BUTTON].code;
        down[code / 8] &= ~(1 << (code % 8));
        return held_mask(down) ? BLOCKED : POWER_MASK;
    }
    return held_mask(down);
}

struct gate { int sample; uint32_t since, repeat_ms; bool armed; };
static struct gate gate;

static enum key edge(struct gate *g, int sample, uint32_t now, bool event) {
    if (sample < 0) return NAV_LOST;
    if (sample != g->sample) {
        /* GPIO has no short-press event. Decide only on release, before
         * resetting the timer, and never turn a held POWER into Back. */
        uint32_t held = now - g->since;
        bool power = !event && g->sample == POWER_MASK && held >= PRESS_MS;
        bool back = power && !sample && g->armed && held < HOLD_MS;
        if (power || (sample & (sample - 1)) || (sample && g->sample)) g->armed = false;
        g->sample = sample;
        g->since = now;
        g->repeat_ms = 0;
        if (back) return NAV_BACK;
    }
    if (!event && sample == POWER_MASK) return NAV_NONE;
    uint32_t elapsed = now - g->since;
    if (!sample) {
        if (elapsed >= RELEASE_MS) g->armed = true;
    } else if ((g->armed && (event || elapsed >= PRESS_MS)) ||
               (g->repeat_ms && elapsed >= g->repeat_ms)) {
        g->armed = false;
        for (int i = 0; i < BUTTONS; ++i) {
            if (sample != (1 << i)) continue;
            enum key action = buttons[i].action;
            if (action == NAV_PREV || action == NAV_NEXT) {
                /* x2000_key already waited for a hold. Start each interval
                 * from this move, never catch up after a slow redraw. */
                g->repeat_ms = event || g->repeat_ms ? STEP_MS : HOLD_MS;
                g->since = now;
            }
            return action;
        }
    }
    return NAV_NONE;
}

static void open_inputs(void) {
    glob_t paths = {0};
    bool pointer = false;
    if (!glob("/dev/input/event*", 0, NULL, &paths)) {
        for (size_t i = 0; i < paths.gl_pathc; ++i) {
            const char *path = paths.gl_pathv[i];
            int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
            if (fd < 0) continue;
            char name[64] = {0};
            if (ioctl(fd, EVIOCGNAME(sizeof name - 1), name) > 0) {
                if (keys < 0 && !strcmp(name, "x2000_key")) {
                    keys = fd;
                    continue;
                }
                if (!pointer && !strcmp(name, "cst816t")) pointer = evdev_set_file(path);
            }
            close(fd);
        }
    }
    globfree(&paths);
    if (pointer) {
        static lv_indev_drv_t drv;
        lv_indev_drv_init(&drv);
        drv.type = LV_INDEV_TYPE_POINTER;
        drv.read_cb = read_touch;
        touch = lv_indev_drv_register(&drv);
    }
}

int platform_open(void) {
    fb = open("/dev/fb0", O_RDWR | O_CLOEXEC);
    if (fb < 0 || ioctl(fb, FBIOBLANK, FB_BLANK_UNBLANK) ||
        ioctl(fb, FBIOGET_FSCREENINFO, &fixed) || ioctl(fb, FBIOGET_VSCREENINFO, &mode) ||
        !valid_layout(&mode, &fixed)) goto fail;
    memory = mmap(NULL, fixed.smem_len, PROT_READ | PROT_WRITE, MAP_SHARED, fb, 0);
    if (memory == MAP_FAILED) goto fail;
    /* The DISC Recovery kernel lights the panel without exposing a
     * backlight class device. Keep its brightness if we can't change it. */
    (void)gpio_write("/sys/class/backlight/backlight/brightness", "25");

    lv_init();
    static lv_color_t pixels[SIDE * 30];
    static lv_disp_draw_buf_t buffer;
    static lv_disp_drv_t drv;
    lv_disp_draw_buf_init(&buffer, pixels, NULL, SIDE * 30);
    lv_disp_drv_init(&drv);
    drv.draw_buf = &buffer;
    drv.hor_res = drv.ver_res = SIDE;
    drv.flush_cb = flush;
    drv.rotated = LV_DISP_ROT_180; /* LVGL also transforms pointer coordinates */
    drv.sw_rotate = 1;
    display = lv_disp_drv_register(&drv);
    if (!display) goto fail;
    ready = true;
    return 0;
fail:
    platform_close();
    return -1;
}

int platform_open_controls(void) {
    open_inputs();
    if (keys < 0) {
        for (int i = 0; i < BUTTONS; ++i) {
#ifdef SDCR_BUILD
            if (i == POWER_BUTTON) continue; /* MainOS installer applet */
#endif
            buttons[i].fd = open_button(i);
            if (buttons[i].fd < 0 && i != POWER_BUTTON) return -1;
        }
        power_idle = false;
    }
    /* Fail closed before even an automatic install, but leave the display
     * available so a missing key isn't mistaken for a stuck boot logo. */
    if ((keys >= 0 ? read_keys(false) : read_buttons()) < 0) return -1;
    platform_release();
    return 0;
}

void platform_release(void) {
    gate = (struct gate){ .sample = BLOCKED };
    if (touch) {
        lv_indev_reset(touch, NULL);
        lv_indev_wait_release(touch);
    }
    /* Never pump LVGL or wait inside a click callback. Require a completed
     * refresh of the new page before observing a fresh release. */
    await_frame = true;
    lv_obj_invalidate(lv_scr_act());
}

enum key platform_poll(void) {
    if (!ready) return NAV_LOST;
    if (await_frame) return NAV_NONE;
    int sample = keys >= 0 ? read_keys(gate.armed) : read_buttons();
    enum key key = edge(&gate, sample, lv_tick_get(), keys >= 0);
    if (key == NAV_LOST) ready = false;
    return key;
}

int platform_ready(void) { return ready; }

/* Ingenic XBurst2 enter_usb_boot_mode(): the ROM consumes the low byte
 * of CPM_SLPC on watchdog reset. This is not a persistent OTA flag. */
static const char *reboot_to_rom(volatile uint32_t *slpc) {
    const uint32_t usb_boot = 0x42575302;
    uint32_t saved = *slpc;
    *slpc = usb_boot;
    __sync_synchronize();
    if (*slpc == usb_boot) reboot(RB_AUTOBOOT);
    *slpc = saved;
    __sync_synchronize();
    return *slpc == saved ? "USB restart failed" : "Power off before retrying";
}

const char *platform_mask_rom(void) {
    int fd = open("/dev/mem", O_RDWR | O_SYNC | O_CLOEXEC);
    if (fd < 0) return "USB boot unavailable";
    uint32_t *cpm = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0x10000000);
    close(fd);
    if (cpm == MAP_FAILED) return "USB boot unavailable";
    const char *err = reboot_to_rom(&cpm[0xcc / 4]);
    munmap(cpm, 4096);
    return err;
}

void platform_close(void) {
    ready = false;
    if (touch) lv_indev_delete(touch);
    touch = NULL;
    evdev_close();
    if (keys >= 0) close(keys);
    keys = -1;
    for (int i = 0; i < BUTTONS; ++i) close_button(i);
    if (display) lv_disp_remove(display);
    display = NULL;
    if (memory != MAP_FAILED) munmap(memory, fixed.smem_len);
    memory = MAP_FAILED;
    if (fb >= 0) close(fb);
    fb = -1;
}
