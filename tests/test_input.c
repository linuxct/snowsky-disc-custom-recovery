/* SPDX-License-Identifier: AGPL-3.0-or-later */
#include <assert.h>
#include "../recovery/platform.c"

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
    key_events();
    frame_bounds();
    return 0;
}
