/* SPDX-License-Identifier: AGPL-3.0-or-later */
#include <assert.h>
#include <linux/input.h>
#include <stdarg.h>
#include <sys/ioctl.h>
#include <string.h>

static unsigned char held[KEY_MAX / 8 + 1];
static int read_held(int fd, unsigned long request, ...) {
    assert(request == EVIOCGKEY(sizeof held));
    va_list ap;
    va_start(ap, request);
    unsigned char *bits = va_arg(ap, unsigned char *);
    va_end(ap);
    assert(fd >= 0);
    memcpy(bits, held, sizeof held);
    return sizeof held;
}

#define ioctl read_held
#include "../recovery/platform.c"
#undef ioctl

static void gpio_edges(void) {
    enum { UP = 1, DOWN = 2, PLAY = 4 };
    struct gate g = { .sample = BLOCKED };
    /* Cold boot into recovery with PLAY down. Even a bouncing release
     * must not select the initial menu item. */
    assert(edge(&g, PLAY, 0, false) == NAV_NONE);
    assert(edge(&g, PLAY, 2000, false) == NAV_NONE);
    assert(edge(&g, 0, 2010, false) == NAV_NONE);
    assert(edge(&g, PLAY, 2020, false) == NAV_NONE);
    assert(edge(&g, PLAY, 2100, false) == NAV_NONE);
    assert(edge(&g, 0, 2200, false) == NAV_NONE);
    assert(edge(&g, 0, 2300, false) == NAV_NONE);
    assert(edge(&g, PLAY, 2400, false) == NAV_NONE);
    assert(edge(&g, 0, 2410, false) == NAV_NONE);
    assert(edge(&g, PLAY, 2420, false) == NAV_NONE);
    assert(edge(&g, PLAY, 2435, false) == NAV_NONE);
    assert(edge(&g, PLAY, 2460, false) == NAV_SELECT);
    assert(edge(&g, PLAY, 4000, false) == NAV_NONE);

    /* A screen change while held, and a chord resolving to PLAY, both
     * require a full all-up interval before another selection. */
    g = (struct gate){ .sample = BLOCKED };
    assert(edge(&g, PLAY, 4001, false) == NAV_NONE);
    assert(edge(&g, PLAY, 5000, false) == NAV_NONE);
    assert(edge(&g, 0, 5100, false) == NAV_NONE);
    assert(edge(&g, 0, 5200, false) == NAV_NONE);
    assert(edge(&g, UP | PLAY, 5300, false) == NAV_NONE);
    assert(edge(&g, PLAY, 5310, false) == NAV_NONE);
    assert(edge(&g, PLAY, 5400, false) == NAV_NONE);
    assert(edge(&g, 0, UINT32_MAX - 100, false) == NAV_NONE);
    assert(edge(&g, 0, UINT32_MAX - 20, false) == NAV_NONE);
    assert(edge(&g, UP, UINT32_MAX - 10, false) == NAV_NONE);
    assert(edge(&g, UP, 30, false) == NAV_PREV);
    assert(edge(&g, DOWN, 100, false) == NAV_NONE);
    assert(edge(&g, DOWN, 200, false) == NAV_NONE);
    assert(edge(&g, 0, 300, false) == NAV_NONE);
    assert(edge(&g, 0, 400, false) == NAV_NONE);
    assert(edge(&g, DOWN, 500, false) == NAV_NONE);
    assert(edge(&g, DOWN, 550, false) == NAV_NEXT);
    assert(edge(&g, -1, 551, false) == NAV_LOST);
}

/* Only a failed, previously claimed optional input is unexported below. */
int gpio_write(const char *path, const char *pin) {
    assert(!strcmp(path, GPIO "unexport") && !strcmp(pin, "159"));
    return 0;
}

static void power_gpio(void) {
    enum { UP = 1, PLAY = 4, POWER = 8 };
    struct gate g = {.armed = true};
    assert(edge(&g, POWER, 0, false) == NAV_NONE);
    assert(edge(&g, 0, 10, false) == NAV_NONE); /* bounce */
    assert(edge(&g, POWER, 20, false) == NAV_NONE);
    assert(edge(&g, POWER, 80, false) == NAV_NONE);
    assert(edge(&g, 0, 140, false) == NAV_BACK);
    assert(edge(&g, POWER, 145, false) == NAV_NONE);
    assert(edge(&g, 0, 190, false) == NAV_NONE);
    assert(edge(&g, 0, 250, false) == NAV_NONE);
    assert(edge(&g, POWER, 300, false) == NAV_NONE);
    assert(edge(&g, POWER, 1000, false) == NAV_NONE);
    assert(edge(&g, 0, 3000, false) == NAV_NONE);
    assert(edge(&g, 0, 3100, false) == NAV_NONE);
    assert(edge(&g, POWER, 3200, false) == NAV_NONE);
    assert(edge(&g, POWER | PLAY, 3250, false) == NAV_NONE);
    assert(edge(&g, POWER, 3300, false) == NAV_NONE);
    assert(edge(&g, 0, 3400, false) == NAV_NONE);
    assert(edge(&g, 0, 3500, false) == NAV_NONE);
    assert(edge(&g, UP, 3550, false) == NAV_NONE);
    assert(edge(&g, UP, 3600, false) == NAV_PREV);
    assert(edge(&g, POWER, 3650, false) == NAV_NONE);
    assert(edge(&g, 0, 3750, false) == NAV_NONE);

    FILE *nav = tmpfile(), *power = tmpfile();
    assert(nav && power);
    assert(pwrite(fileno(nav), "1", 1, 0) == 1);
    for (int i = 0; i < POWER_BUTTON; ++i) buttons[i].fd = fileno(nav);
    assert(!read_buttons()); /* no optional pin */
    buttons[POWER_BUTTON].fd = dup(fileno(power));
    assert(buttons[POWER_BUTTON].fd >= 0);
    assert(pwrite(fileno(power), "0", 1, 0) == 1);
    assert(!read_buttons()); /* low at startup */
    assert(pwrite(fileno(power), "1", 1, 0) == 1);
    assert(!read_buttons());
    g = (struct gate){.armed = true};
    assert(pwrite(fileno(power), "0", 1, 0) == 1);
    assert(edge(&g, read_buttons(), 0, false) == NAV_NONE);
    assert(pwrite(fileno(power), "1", 1, 0) == 1);
    assert(edge(&g, read_buttons(), 100, false) == NAV_BACK);
    assert(edge(&g, read_buttons(), 200, false) == NAV_NONE);
    assert(pwrite(fileno(power), "0", 1, 0) == 1);
    assert(edge(&g, read_buttons(), 300, false) == NAV_NONE);
    assert(!ftruncate(fileno(power), 0));
    assert(edge(&g, read_buttons(), 400, false) == NAV_NONE);
    assert(!read_buttons());
    assert(!fclose(power));
    assert(!ftruncate(fileno(nav), 0));
    assert(read_buttons() < 0); /* required keys remain fail-closed */
    assert(!fclose(nav));
    for (int i = 0; i < POWER_BUTTON; ++i) buttons[i].fd = -1;
}

static void key_events(void) {
    struct input_event tap[] = {
        { .type = EV_KEY, .code = 250, .value = 1 },
        { .type = EV_SYN, .code = SYN_REPORT },
        { .type = EV_KEY, .code = 250, .value = 0 },
    };
    struct gate g = { .sample = BLOCKED };
    int play = event_mask(tap, 3);
    assert(edge(&g, play, 0, true) == NAV_NONE); /* queued on old page */
    assert(edge(&g, 0, 1, true) == NAV_NONE);
    assert(edge(&g, 0, 100, true) == NAV_NONE);
    assert(edge(&g, play, 110, true) == NAV_SELECT);
    assert(edge(&g, play, 111, true) == NAV_NONE);
    assert(edge(&g, 0, 112, true) == NAV_NONE);
    assert(edge(&g, play, 120, true) == NAV_NONE);
    tap[0].value = 2;
    assert(event_mask(tap, 1) == BLOCKED);
    tap[0].value = 1;
    tap[0].code = 268; /* PLAY gesture, not a new short press */
    assert(event_mask(tap, 1) == BLOCKED);
    tap[0].code = 269;
    assert(event_mask(tap, 1) == BLOCKED);
    tap[0].code = 251;
    assert(event_mask(tap, 3) == BLOCKED); /* different keys */
    assert(edge(&g, 0, 200, true) == NAV_NONE);
    assert(edge(&g, 0, 300, true) == NAV_NONE);
    assert(edge(&g, event_mask(tap, 1), 350, true) == NAV_PREV);
    tap[0].code = 252;
    assert(edge(&g, 0, 400, true) == NAV_NONE);
    assert(edge(&g, 0, 500, true) == NAV_NONE);
    assert(edge(&g, event_mask(tap, 1), 550, true) == NAV_NEXT);
    tap[1].code = SYN_DROPPED;
    assert(event_mask(tap, 2) == BLOCKED);
}

static void held_navigation(void) {
    for (unsigned i = 0; i < 2; ++i) {
        int volume = 1 << i;
        enum key move = i ? NAV_NEXT : NAV_PREV;
        struct gate g = {.armed = true};
        assert(edge(&g, volume, 0, false) == NAV_NONE);
        assert(edge(&g, volume, 30, false) == move);
        assert(edge(&g, volume, 529, false) == NAV_NONE);
        assert(edge(&g, volume, 530, false) == move);
        assert(edge(&g, volume, 709, false) == NAV_NONE);
        assert(edge(&g, volume, 710, false) == move);
        assert(edge(&g, volume, 3500, false) == move);
        assert(edge(&g, volume, 3510, false) == NAV_NONE);
        assert(edge(&g, 0, 3690, false) == NAV_NONE);
        assert(edge(&g, 0, 3800, false) == NAV_NONE);

        /* The kernel only sends 263/262 once the long press is recognized. */
        unsigned code = 263 - i;
        struct input_event ev = {.type = EV_KEY, .code = code, .value = 1};
        unsigned char down[KEY_MAX / 8 + 1] = {0};
        down[code / 8] = 1 << (code % 8);
        assert(edge(&g, event_mask(&ev, 1), UINT32_MAX - 100, true) == move);
        ev.value = 2;
        assert(!event_mask(&ev, 1));
        assert(edge(&g, held_mask(down), 78, true) == NAV_NONE);
        assert(edge(&g, held_mask(down), 79, true) == move);
        assert(edge(&g, held_mask(down), 259, true) == move);
        down[250 / 8] = 1 << (250 % 8);
        assert(edge(&g, held_mask(down), 439, true) == NAV_NONE);
        down[250 / 8] = 0;
        assert(edge(&g, held_mask(down), 650, true) == NAV_NONE);
        assert(edge(&g, held_mask(down), 900, true) == NAV_NONE);
        g = (struct gate){.sample = BLOCKED};
        assert(edge(&g, held_mask(down), 950, true) == NAV_NONE);
        assert(edge(&g, held_mask(down), 2000, true) == NAV_NONE);
        ev.value = 0;
        assert(edge(&g, event_mask(&ev, 1), 2100, true) == NAV_NONE);
        assert(edge(&g, 0, 2110, true) == NAV_NONE);
        assert(edge(&g, 0, 2200, true) == NAV_NONE);

        ev = (struct input_event){.type = EV_KEY, .code = 250, .value = 1};
        assert(edge(&g, event_mask(&ev, 1), 2300, true) == NAV_SELECT);
        assert(edge(&g, event_mask(&ev, 1), 3100, true) == NAV_NONE);
        ev.value = 2;
        assert(edge(&g, event_mask(&ev, 1), 4200, true) == NAV_NONE);
        ev.value = 1;
        assert(edge(&g, event_mask(&ev, 1), 6000, true) == NAV_NONE);
    }
}

/* Replay the applet's real event queue boundary, including the empty reads
 * between slow kernel repeats. A held key is not a new press on the next page. */
static void event_stream(void) {
    int pipefd[2];
    assert(!pipe(pipefd) && !fcntl(pipefd[0], F_SETFL, O_NONBLOCK));
    keys = pipefd[0];
    struct gate g = {.armed = true};
    struct input_event ev[2] = {{.type = EV_KEY, .code = 262, .value = 1},
                                {.type = EV_KEY, .code = 250, .value = 1}};
    held[262 / 8] = 1 << (262 % 8);
    assert(write(pipefd[1], ev, sizeof *ev) == sizeof *ev);
    assert(edge(&g, read_keys(g.armed), 0, true) == NAV_NEXT);
    ev[0].value = 2;
    assert(write(pipefd[1], ev, sizeof *ev) == sizeof *ev);
    assert(edge(&g, read_keys(g.armed), 30, true) == NAV_NONE);
    assert(edge(&g, read_keys(g.armed), 180, true) == NAV_NEXT);
    assert(write(pipefd[1], ev, sizeof ev) == sizeof ev);
    assert(edge(&g, read_keys(g.armed), 360, true) == NAV_NONE);
    held[262 / 8] = 0;
    assert(edge(&g, read_keys(g.armed), 400, true) == NAV_NONE);
    assert(edge(&g, read_keys(g.armed), 490, true) == NAV_NONE);
    held[250 / 8] = 1 << (250 % 8);
    assert(write(pipefd[1], ev + 1, sizeof *ev) == sizeof *ev);
    assert(edge(&g, read_keys(g.armed), 510, true) == NAV_SELECT);
    g = (struct gate){.sample = BLOCKED};
    assert(edge(&g, read_keys(g.armed), 520, true) == NAV_NONE);
    assert(edge(&g, read_keys(g.armed), 2520, true) == NAV_NONE);
    assert(write(pipefd[1], ev + 1, sizeof *ev) == sizeof *ev);
    assert(edge(&g, read_keys(g.armed), 2530, true) == NAV_NONE);
    held[250 / 8] = 0;
    assert(edge(&g, read_keys(g.armed), 2550, true) == NAV_NONE);
    assert(edge(&g, read_keys(g.armed), 2610, true) == NAV_NONE);
    assert(write(pipefd[1], ev + 1, sizeof *ev) == sizeof *ev);
    assert(edge(&g, read_keys(g.armed), 2700, true) == NAV_SELECT);
    assert(!close(pipefd[1]) && read_keys(false) < 0 && !close(keys));
    keys = -1;
}

static void power_events(void) {
    int pipefd[2];
    assert(!pipe(pipefd) && !fcntl(pipefd[0], F_SETFL, O_NONBLOCK));
    keys = pipefd[0];
    struct input_event tap[] = {
        {.type = EV_KEY, .code = 265, .value = 1},
        {.type = EV_KEY, .code = 265, .value = 0},
    };
    struct gate g = {.armed = true};
    assert(write(pipefd[1], tap, sizeof tap) == sizeof tap);
    assert(edge(&g, read_keys(g.armed), 0, true) == NAV_BACK);
    assert(edge(&g, event_mask(tap, 2), 500, true) == NAV_NONE);
    tap[0].value = 2;
    assert(event_mask(tap, 1) == BLOCKED);
    tap[0].value = 1;
    tap[0].code = 264;
    assert(event_mask(tap, 1) == BLOCKED);
    tap[0].code = 265;
    unsigned chord[] = {250, 262, 263};
    for (unsigned i = 0; i < sizeof chord / sizeof *chord; ++i) {
        unsigned code = chord[i];
        held[code / 8] = 1 << (code % 8);
        assert(write(pipefd[1], tap, sizeof tap) == sizeof tap);
        g = (struct gate){.armed = true};
        assert(edge(&g, read_keys(g.armed), 0, true) == NAV_NONE);
        held[code / 8] = 0;
    }
    assert(!close(pipefd[1]) && !close(keys));
    keys = -1;
}

static void frame_bounds(void) {
    struct fb_var_screeninfo v = {
        .xres = 360, .yres = 360, .xres_virtual = 368, .yres_virtual = 720,
        .xoffset = 8, .yoffset = 360, .bits_per_pixel = 32,
        .red = {16, 8, 0}, .green = {8, 8, 0}, .blue = {0, 8, 0},
    };
    struct fb_fix_screeninfo f = { .line_length = 368 * 4, .smem_len = 368 * 4 * 720 };
    assert(valid_layout(&v, &f));
    --f.smem_len;
    assert(!valid_layout(&v, &f));
    v.yoffset = 0;
    assert(valid_layout(&v, &f));
    v.yoffset = UINT32_MAX;
    assert(!valid_layout(&v, &f));
    v.yoffset = 0;
    f.line_length = 360 * 4;
    assert(!valid_layout(&v, &f));
    v.xoffset = 0;
    f.line_length = 0;
    assert(!valid_layout(&v, &f));
    v.bits_per_pixel = 16;
    v.red = (struct fb_bitfield){11, 5, 0};
    v.green = (struct fb_bitfield){5, 6, 0};
    v.blue.length = 5;
    f.line_length = 360 * 2;
    f.smem_len = f.line_length * 360;
    assert(valid_layout(&v, &f));
    v.bits_per_pixel = 24;
    assert(!valid_layout(&v, &f));
}

int main(void) {
    gpio_edges();
    power_gpio();
    key_events();
    power_events();
    held_navigation();
    event_stream();
    frame_bounds();
    return 0;
}
