/* SPDX-License-Identifier: AGPL-3.0-or-later */
#include <stdint.h>
#include <lvgl/lvgl.h>
#include "menu.h"

#ifndef FONT_DIR
#define FONT_DIR "/usr/share/disc-recovery"
#endif
#define FACE(weight) FONT_DIR "/Nunito-" weight ".ttf"

enum type { SMALL, BODY, EMPHASIS, ITEM, SELECTED, TITLE };
static lv_ft_info_t fonts[] = {
    [SMALL]    = {.name = FACE("550"), .weight = 16},
    [BODY]     = {.name = FACE("550"), .weight = 18},
    [EMPHASIS] = {.name = FACE("750"), .weight = 18},
    [ITEM]     = {.name = FACE("550"), .weight = 20},
    [SELECTED] = {.name = FACE("750"), .weight = 20},
    [TITLE]    = {.name = FACE("750"), .weight = 26},
};

enum color { BLACK = 0x050912, WHITE = 0xf3f6fc, MUTED = 0xb1bdcc,
             GREEN = 0x43f4b0, RED = 0xff6865, AMBER = 0xffc04b };
static int tapped;

int view_init(void) {
    for (unsigned i = 0; i < sizeof fonts / sizeof *fonts; ++i)
        if (!lv_ft_font_init(&fonts[i])) return -1;
    lv_obj_t *screen = lv_scr_act();
    lv_obj_remove_style_all(screen);
    lv_obj_clear_flag(screen, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(screen, lv_color_hex(BLACK), 0);
    lv_obj_set_style_bg_opa(screen, LV_OPA_COVER, 0);
    return 0;
}

static void clear(void) {
    tapped = -1;
    lv_obj_clean(lv_scr_act());
}

static lv_obj_t *label(int y, int width, enum type type, enum color color, const char *text) {
    lv_obj_t *obj = lv_label_create(lv_scr_act());
    lv_obj_remove_style_all(obj);
    lv_obj_set_style_text_font(obj, fonts[type].font, 0);
    lv_obj_set_style_text_color(obj, lv_color_hex(color), 0);
    lv_obj_set_style_text_align(obj, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_base_dir(obj, LV_BASE_DIR_LTR, 0);
    lv_obj_set_style_anim_speed(obj, 42, 0);
    lv_label_set_long_mode(obj, LV_LABEL_LONG_SCROLL);
    lv_obj_set_size(obj, width, fonts[type].font->line_height);
    lv_label_set_text(obj, text);
    lv_obj_align(obj, LV_ALIGN_CENTER, 0, y - 180);
    return obj;
}

static lv_obj_t *box(int y, int width, int height) {
    lv_obj_t *obj = lv_obj_create(lv_scr_act());
    lv_obj_remove_style_all(obj);
    lv_obj_clear_flag(obj, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(obj, width, height);
    lv_obj_align(obj, LV_ALIGN_CENTER, 0, y - 180);
    return obj;
}

/* Consume touch after lv_timer_handler returns, not within the callback
 * walking the object tree. No event handler can invoke a write. */
static void select_row(lv_event_t *event) {
    tapped = (int)(intptr_t)lv_event_get_user_data(event);
}

int view_tapped(void) {
    int row = tapped;
    tapped = -1;
    return row;
}

/* Native LVGL strokes stay antialiased at the panel's actual pixel grid. */
static void icon(lv_event_t *event) {
    int index = (intptr_t)lv_event_get_user_data(event);
    lv_obj_t *obj = lv_event_get_target(event);
    lv_draw_ctx_t *ctx = lv_event_get_draw_ctx(event);
    lv_area_t bounds;
    lv_obj_get_coords(obj, &bounds);
    int x = 70, y = (bounds.y1 + bounds.y2) / 2;
    lv_draw_line_dsc_t pen;
    lv_draw_line_dsc_init(&pen);
    pen.width = 2;
    pen.round_start = pen.round_end = 1;
    int selected = lv_obj_get_style_border_width(obj, 0) != 0;
    pen.color = lv_color_hex(selected ? AMBER : MUTED);
    lv_draw_arc_dsc_t arc;
    lv_draw_arc_dsc_init(&arc);
    arc.color = pen.color;
    arc.width = 2;
    arc.rounded = 1;
    lv_point_t center = {x, y};
#define STROKE(a, b, c, d) lv_draw_line(ctx, &pen, &(lv_point_t){x+(a), y+(b)}, &(lv_point_t){x+(c), y+(d)})
    switch (index) {
    case 0: case 1: { /* Install / Backup */
        int to = index ? -8 : 3;
        STROKE(0, -8, 0, 3);
        STROKE(-4, -2, 0, to);
        STROKE(4, -2, 0, to);
        STROKE(-8, 4, -8, 8);
        STROKE(-8, 8, 8, 8);
        STROKE(8, 8, 8, 4);
        break;
    }
    case 2:
        lv_draw_arc(ctx, &arc, &center, 9, 215, 515);
        STROKE(-8, -8, -8, -3);
        STROKE(-8, -3, -3, -3);
        STROKE(0, -4, 0, 0);
        STROKE(0, 0, 3, 2);
        break;
    case 3:
        lv_draw_arc(ctx, &arc, &center, 10, 0, 360);
        STROKE(-2, -4, -2, 4);
        STROKE(-2, 4, 4, 0);
        STROKE(-2, -4, 4, 0);
        break;
    case 4:
        for (int i = -1; i <= 1; ++i) {
            int k = i ? -3 : 3;
            STROKE(-8, i * 6, k - 2, i * 6);
            STROKE(k + 2, i * 6, 8, i * 6);
            lv_draw_arc(ctx, &arc, &(lv_point_t){x + k, y + i * 6}, 3, 0, 360);
        }
        break;
    case 5:
        lv_draw_arc(ctx, &arc, &center, 9, 305, 595);
        STROKE(0, -9, 0, -1);
        break;
    }
    if (selected) {
        x = 290;
        STROKE(-2, -4, 2, 0);
        STROKE(2, 0, -2, 4);
    }
#undef STROKE
}

void view_show(const struct page *p, int focus) {
    clear();
    label(45, 208, TITLE, p->error ? RED : GREEN, p->title);
    if (p->message) label(74, 252, BODY, p->error ? WHITE : MUTED, p->message);
    if (p->warning) label(104, 286, BODY, AMBER, p->warning);
    if (p->digest) {
        label(146, 292, SMALL, MUTED, "SHA-256");
        label(172, 300, BODY, WHITE, p->digest);
    }

    /* Fixed chord-safe centres. Leave the bezel clear even when the sixth
     * item is highlighted or the title, path or digest has to scroll. */
    int step = p->count >= 6 ? 34 : p->count == 5 ? 37 : 42;
    int middle = p->digest ? 245 : p->warning ? 208 : 195;
    int first = middle - (p->count - 1) * step / 2;
    for (int i = 0; i < p->count; ++i) {
        int y = first + i * step;
        int width = p->live_status ? 266 : y > 265 || y < 112 ? 240 : 262;
        lv_obj_t *row = box(y, width, step - 1);
        if (i == focus) {
            lv_obj_set_style_border_width(row, 2, 0);
            lv_obj_set_style_border_color(row, lv_color_hex(AMBER), 0);
            lv_obj_set_style_radius(row, LV_RADIUS_CIRCLE, 0);
            lv_obj_set_style_bg_color(row, lv_color_hex(0x261e10), 0);
            lv_obj_set_style_bg_opa(row, LV_OPA_COVER, 0);
        }
        lv_obj_add_event_cb(row, select_row, LV_EVENT_CLICKED, (void *)(intptr_t)i);
        lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);
        enum type type = i == focus ? SELECTED : ITEM;
        if (p->live_status && i == 3) type = i == focus ? EMPHASIS : BODY;
        lv_obj_t *text = label(y, p->live_status ? 195 : width - 24, type,
                               i == focus ? AMBER : WHITE, p->row[i]);
        if (p->live_status) {
            lv_obj_add_event_cb(row, icon, LV_EVENT_DRAW_POST, (void *)(intptr_t)i);
            lv_obj_set_style_text_align(text, LV_TEXT_ALIGN_LEFT, 0);
            lv_obj_set_x(text, 7);
        }
        lv_obj_clear_flag(text, LV_OBJ_FLAG_CLICKABLE);
    }
    label(312, 202, SMALL, p->footer && !p->confirm ? MUTED : AMBER,
          p->footer ? p->footer : KEYS);
    lv_refr_now(NULL);
}

static void slide(void *obj, int32_t x) {
    lv_obj_set_x(obj, x);
}

void view_busy(const char *title, const char *message) {
    clear();
    label(107, 282, TITLE, GREEN, title);
    label(153, 298, BODY, WHITE, message);
    lv_obj_t *track = box(191, 226, 6);
    lv_obj_set_style_bg_color(track, lv_color_hex(0x283345), 0);
    lv_obj_set_style_bg_opa(track, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(track, 3, 0);
    lv_obj_t *segment = box(191, 64, 6);
    lv_obj_set_style_bg_color(segment, lv_color_hex(AMBER), 0);
    lv_obj_set_style_bg_opa(segment, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(segment, 3, 0);
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, segment);
    lv_anim_set_values(&a, -81, 81);
    lv_anim_set_exec_cb(&a, slide);
    lv_anim_set_time(&a, 950);
    lv_anim_set_playback_time(&a, 950);
    lv_anim_set_repeat_count(&a, LV_ANIM_REPEAT_INFINITE);
    lv_anim_start(&a);
    label(238, 275, BODY, AMBER, "Do not power off");
    lv_refr_now(NULL);
}
