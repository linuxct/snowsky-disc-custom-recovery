/* SPDX-License-Identifier: AGPL-3.0-or-later */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <lvgl/lvgl.h>
#include "menu.h"
#include "storage.h"

#define FACE(weight) "/usr/share/disc-recovery/Nunito-" weight ".ttf"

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

static lv_obj_t *text_box(int y, int width, enum type type, enum color color,
                          const char *text, int lines, int focused) {
    lv_obj_t *obj = lv_label_create(lv_scr_act());
    lv_obj_remove_style_all(obj);
    lv_obj_set_style_text_font(obj, fonts[type].font, 0);
    lv_obj_set_style_text_color(obj, lv_color_hex(color), 0);
    lv_obj_set_style_text_align(obj, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_base_dir(obj, LV_BASE_DIR_LTR, 0);
    int scroll = focused &&
                 lv_txt_get_width(text, strlen(text), fonts[type].font, 0, LV_TEXT_FLAG_NONE) > width;
    if (scroll) lv_obj_set_style_anim_speed(obj, 42, 0);
    lv_label_set_long_mode(obj, scroll ? LV_LABEL_LONG_SCROLL : LV_LABEL_LONG_DOT);
    lv_obj_set_size(obj, width, lines * fonts[type].font->line_height);
    lv_label_set_text(obj, text);
    lv_obj_align(obj, LV_ALIGN_CENTER, 0, y - 180);
    return obj;
}

static lv_obj_t *label(int y, int width, enum type type, enum color color, const char *text) {
    return text_box(y, width, type, color, text, 1, 0);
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
    if (tapped == -1) tapped = (int)(intptr_t)lv_event_get_user_data(event);
}

static void swipe(lv_event_t *event) {
    (void)event;
    lv_indev_t *input = lv_indev_get_act();
    lv_dir_t direction = lv_indev_get_gesture_dir(input);
    if (direction == LV_DIR_TOP) tapped = SWIPE_NEXT;
    if (direction == LV_DIR_BOTTOM) tapped = SWIPE_PREV;
    lv_indev_wait_release(input);
}

int view_tapped(void) {
    int row = tapped;
    tapped = -1;
    return row;
}

enum { SELECT_KEY = ROW_ICON_COUNT, FOLDER_ICON, FILE_ICON, UP_ICON };

/* Native LVGL strokes stay antialiased at the panel's actual pixel grid. */
static void icon(lv_event_t *event) {
    int index = (intptr_t)lv_event_get_user_data(event);
    lv_obj_t *obj = lv_event_get_target(event);
    lv_draw_ctx_t *ctx = lv_event_get_draw_ctx(event);
    lv_area_t bounds;
    lv_obj_get_coords(obj, &bounds);
    int y = (bounds.y1 + bounds.y2) / 2;
    int button = lv_obj_check_type(obj, &lv_label_class);
    int selected = lv_obj_get_style_border_width(obj, 0) != 0;
    int list = index >= FOLDER_ICON;
    int x = button ? bounds.x1 + 10 : list ? bounds.x1 + 22 : 70;
    lv_draw_line_dsc_t pen;
    lv_draw_line_dsc_init(&pen);
    pen.width = 2;
    pen.round_start = pen.round_end = 1;
    pen.color = button ? lv_obj_get_style_text_color(obj, 0) : lv_color_hex(selected ? AMBER : MUTED);
    lv_draw_arc_dsc_t arc;
    lv_draw_arc_dsc_init(&arc);
    arc.color = pen.color;
    arc.width = 2;
    arc.rounded = 1;
    lv_point_t center = {x, y};
#define STROKE(a, b, c, d) lv_draw_line(ctx, &pen, &(lv_point_t){x+(a), y+(b)}, &(lv_point_t){x+(c), y+(d)})
    switch (index) {
    case BACK_ICON:
        STROKE(-8, 0, 8, 0);
        STROKE(-8, 0, -2, -6);
        STROKE(-8, 0, -2, 6);
        break;
    case CANCEL_ICON:
        lv_draw_arc(ctx, &arc, &center, 10, 0, 360);
        STROKE(-3, -3, 3, 3);
        STROKE(-3, 3, 3, -3);
        break;
    case CHECK_ICON:
        STROKE(-8, 0, -3, 5);
        STROKE(-3, 5, 8, -6);
        break;
    case INSTALL_ICON: case BACKUP_ICON: {
        int to = index == BACKUP_ICON ? -8 : 3;
        STROKE(0, -8, 0, 3);
        STROKE(-4, -2, 0, to);
        STROKE(4, -2, 0, to);
        STROKE(-8, 4, -8, 8);
        STROKE(-8, 8, 8, 8);
        STROKE(8, 8, 8, 4);
        break;
    }
    case RESTORE_ICON:
        lv_draw_arc(ctx, &arc, &center, 9, 215, 515);
        STROKE(-8, -8, -8, -3);
        STROKE(-8, -3, -3, -3);
        STROKE(0, -4, 0, 0);
        STROKE(0, 0, 3, 2);
        break;
    case SPL_ICON:
        lv_draw_arc(ctx, &arc, &center, 10, 0, 360);
        STROKE(-2, -4, -2, 4);
        STROKE(-2, 4, 4, 0);
        STROKE(-2, -4, 4, 0);
        break;
    case ADVANCED_ICON:
        for (int i = -1; i <= 1; ++i) {
            int k = i ? -3 : 3;
            STROKE(-8, i * 6, k - 2, i * 6);
            STROKE(k + 2, i * 6, 8, i * 6);
            lv_draw_arc(ctx, &arc, &(lv_point_t){x + k, y + i * 6}, 3, 0, 360);
        }
        break;
    case RESTART_ICON:
        for (int d = -1; d <= 1; d += 2) {
            STROKE(0, d * 5, 0, d * 9);
            STROKE(d * 5, 0, d * 9, 0);
            STROKE(d * 4, 4, d * 7, 7);
            STROKE(d * 4, -4, d * 7, -7);
        }
        break;
    case REBOOT_ICON:
        lv_draw_arc(ctx, &arc, &center, 9, 305, 595);
        STROKE(0, -9, 0, -1);
        break;
    case SD_CARD_ICON:
        STROKE(-7, -3, -2, -8);
        STROKE(-2, -8, 7, -8);
        STROKE(7, -8, 7, 8);
        STROKE(7, 8, -7, 8);
        STROKE(-7, 8, -7, -3);
        STROKE(0, -4, 0, -1);
        STROKE(3, -4, 3, -1);
        break;
    case EJECT_ICON:
        STROKE(-8, 2, 0, -7);
        STROKE(0, -7, 8, 2);
        STROKE(-8, 2, 8, 2);
        STROKE(-8, 7, 8, 7);
        break;
    case CLOCK_ICON:
        lv_draw_arc(ctx, &arc, &center, 10, 0, 360);
        STROKE(0, -5, 0, 0);
        STROKE(0, 0, 4, 2);
        break;
    case INFO_ICON:
        lv_draw_arc(ctx, &arc, &center, 10, 0, 360);
        STROKE(0, -5, 0, -4);
        STROKE(-2, -1, 0, -1);
        STROKE(0, -1, 0, 5);
        STROKE(-2, 5, 2, 5);
        break;
    case FOLDER_ICON: case UP_ICON:
        STROKE(-9, -7, -3, -7);
        STROKE(-3, -7, 0, -4);
        STROKE(0, -4, 9, -4);
        STROKE(9, -4, 9, 7);
        STROKE(9, 7, -9, 7);
        STROKE(-9, 7, -9, -7);
        if (index == UP_ICON) {
            STROKE(0, 4, 0, -1);
            STROKE(-3, 2, 0, -1);
            STROKE(3, 2, 0, -1);
        }
        break;
    case LOG_ICON: case FILE_ICON:
        STROKE(-6, -8, 2, -8);
        STROKE(2, -8, 7, -3);
        STROKE(2, -8, 2, -3);
        STROKE(2, -3, 7, -3);
        STROKE(7, -3, 7, 8);
        STROKE(7, 8, -6, 8);
        STROKE(-6, 8, -6, -8);
        if (index == LOG_ICON) {
            STROKE(-2, 0, 3, 0);
            STROKE(-2, 4, 2, 4);
        }
        break;
    case SELECT_KEY: /* Physical select button, independent of font coverage. */
        x = (bounds.x1 + bounds.x2) / 2;
        pen.color = lv_color_hex(AMBER);
        STROKE(-3, -5, -3, 5);
        STROKE(-3, 5, 5, 0);
        STROKE(5, 0, -3, -5);
        break;
    }
    if (selected && !list && index != BACK_ICON) {
        x = 290;
        STROKE(-2, -4, 2, 0);
        STROKE(2, 0, -2, 4);
    }
#undef STROKE
}

static lv_obj_t *menu_row(int index, int y, int width, int height, int selected, int button) {
    lv_obj_t *row = box(y, width, height);
    if (selected || button) {
        lv_obj_set_style_border_width(row, selected ? 2 : 1, 0);
        lv_obj_set_style_border_color(row, lv_color_hex(selected ? AMBER : 0x526378), 0);
        lv_obj_set_style_radius(row, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(row, lv_color_hex(selected ? 0x261e10 : 0x101a29), 0);
        lv_obj_set_style_bg_opa(row, LV_OPA_COVER, 0);
    }
    lv_obj_add_event_cb(row, select_row, LV_EVENT_CLICKED, (void *)(intptr_t)index);
    lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);
    return row;
}

/* Never pass arbitrary directory bytes or directional overrides to LVGL.
 * Non-printable bytes have a reversible display spelling, not a path alias. */
#define DISPLAY_BYTES (3 * NAME_MAX + 1)
static void display_name(char out[DISPLAY_BYTES], const char *name) {
    static const char digits[] = "0123456789ABCDEF";
    for (const unsigned char *p = (const unsigned char *)name; *p; ++p) {
        if (*p >= 32 && *p < 127 && *p != '%') {
            *out++ = *p;
            continue;
        }
        /* Preserve supported UTF-8 letters. Escape malformed sequences,
         * invisible controls and missing glyphs rather than drawing boxes. */
        int bytes = *p >= 0xc2 && *p <= 0xdf ? 2 : *p >= 0xe0 && *p <= 0xef ? 3 : 0;
        unsigned cp = *p & (bytes == 2 ? 31 : 15);
        for (int i = 1; i < bytes; ++i) {
            if ((p[i] & 0xc0) != 0x80) { bytes = 0; break; }
            cp = (cp << 6) | (p[i] & 63);
        }
        lv_font_glyph_dsc_t glyph;
        if (bytes && cp >= (bytes == 2 ? 0xa1u : 0x800u) &&
            !(cp >= 0x2000 && cp <= 0x206f) && !(cp >= 0xd800 && cp <= 0xdfff) &&
            lv_font_get_glyph_dsc(fonts[BODY].font, &glyph, cp, 0) && glyph.box_w) {
            memcpy(out, p, bytes);
            out += bytes;
            p += bytes - 1;
        } else {
            *out++ = '%';
            *out++ = digits[*p >> 4];
            *out++ = digits[*p & 15];
        }
    }
    *out = 0;
}

static void folder_label(const char *folder) {
    const char *last = strrchr(folder, '/');
    char name[DISPLAY_BYTES], location[DISPLAY_BYTES + 16];
    int shorten = strlen(folder) > NAME_MAX;
    if (!shorten) {
        display_name(name, folder);
        snprintf(location, sizeof location, "SD/%s", name);
        shorten = last && lv_txt_get_width(location, strlen(location), fonts[SMALL].font,
                                           0, LV_TEXT_FLAG_NONE) > 234;
    }
    if (shorten) {
        display_name(name, last + 1);
        snprintf(location, sizeof location, "SD/.../%s", name);
    }
    label(61, 234, SMALL, MUTED, location);
}

static void show_list(const struct page *p, int focus) {
    enum { VISIBLE = 7 };
    const int parent = p->files && *p->message;
    label(35, 182, TITLE, GREEN, p->title);
    if (p->files) folder_label(p->message);
    else label(61, 234, SMALL, MUTED, p->message);
    int visible = p->count < VISIBLE ? p->count : VISIBLE;
    int start = focus - VISIBLE / 2;
    if (start > p->count - visible) start = p->count - visible;
    if (start < 0) start = 0;
    int more_above = start > 0;
    int more_below = start + visible < p->count;
    if (p->files && !p->files->count)
        label(134, 280, BODY, MUTED, p->restore ? "No matching backups" : "No .squashfs images");
    for (int i = 0; i < visible; ++i) {
        int index = start + i, selected = index == focus;
        int y = 186 + (2 * i - visible + 1) * 16;
        int distance = y > 180 ? y - 180 : 180 - y;
        int width = 338 - (distance * distance / 128);
        lv_obj_t *row = menu_row(index, y, width, 31, selected, 0);
        lv_obj_add_event_cb(row, swipe, LV_EVENT_GESTURE, NULL);
        const char *value = parent ? ".." : "Back";
        char name[DISPLAY_BYTES];
        int glyph = NO_ICON;
        if (!index) glyph = UP_ICON;
        else if (p->files) {
            const struct card_entry *entry = &p->files->entries[index - 1];
            glyph = entry->folder ? FOLDER_ICON : FILE_ICON;
            display_name(name, entry->name);
            value = name;
        } else value = p->log[index - 1];
        if (glyph) lv_obj_add_event_cb(row, icon, LV_EVENT_DRAW_POST, (void *)(intptr_t)glyph);
        int compact = distance >= 70 && (y < 180 ? more_above : more_below);
        enum type face = selected ? SELECTED : compact ? SMALL : BODY;
        lv_obj_t *text = text_box(y, width - (glyph ? 56 : 32), face,
                                  selected ? AMBER : WHITE, value, 1, selected);
        lv_obj_set_style_text_align(text, LV_TEXT_ALIGN_LEFT, 0);
        if (glyph) lv_obj_set_x(text, 10);
        lv_obj_clear_flag(text, LV_OBJ_FLAG_CLICKABLE);
    }
    char position[40];
    snprintf(position, sizeof position, "%d / %d", focus, p->count - 1);
    label(316, 180, SMALL, AMBER, focus ? position : parent ? "Parent folder" : "Back to menu");
}

void view_clock(const int values[6], int field, int automatic) {
    static const char *const names[] = {"Year", "Month", "Day", "Hour", "Minute", "Second"};
    clear();
    int time = field >= 3;
    label(51, 217, TITLE, GREEN, time ? "Adjust time" : "Adjust date");
    char subtitle[48];
    if (time) snprintf(subtitle, sizeof subtitle, "%04d-%02d-%02d  ·  UTC", values[0], values[1], values[2]);
    else snprintf(subtitle, sizeof subtitle, "%s", automatic ? "Device clock needs setting" : "Device clock  ·  UTC");
    label(82, 262, BODY, MUTED, subtitle);
    for (int i = 0; i < 3; ++i) {
        int n = (time ? 3 : 0) + i, active = field == n, x = (i - 1) * 99;
        enum color color = active ? AMBER : WHITE;
        lv_obj_set_x(label(126, 92, active ? EMPHASIS : BODY, active ? AMBER : MUTED, names[n]), x);
        lv_obj_t *cell = box(176, 90, 60);
        lv_obj_set_x(cell, x);
        lv_obj_set_style_bg_opa(cell, LV_OPA_COVER, 0);
        lv_obj_set_style_bg_color(cell, lv_color_hex(active ? 0x261e10 : 0x101a29), 0);
        lv_obj_set_style_radius(cell, 16, 0);
        if (active) {
            lv_obj_set_style_border_width(cell, 2, 0);
            lv_obj_set_style_border_color(cell, lv_color_hex(AMBER), 0);
        }
        char value[12];
        snprintf(value, sizeof value, "%02d", values[n]);
        lv_obj_set_x(label(176, 86, TITLE, color, value), x);
    }
    label(238, 250, BODY, WHITE, "Vol + / −  Adjust");
    label(268, 220, EMPHASIS, AMBER, field == 5 ? "PLAY  Save" : "PLAY  Next");
    lv_obj_t *back = label(303, 182, SMALL, MUTED, field ? "POWER  Back" :
                           automatic ? "POWER  Skip" : "POWER  Cancel");
    lv_obj_add_flag(back, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(back, select_row, LV_EVENT_CLICKED, NULL);
    lv_refr_now(NULL);
}

void view_show(const struct page *p, int focus) {
    clear();
    if (p->files || p->log) {
        show_list(p, focus);
        lv_refr_now(NULL);
        return;
    }
    const char *line2 = p->warning ? strchr(p->warning, '\n') : NULL;
    int long_warning = line2 && strchr(line2 + 1, '\n');
    /* Keep the three-line consent panel clear of the upper bezel.
     * The key legend stays in its usual position. */
    int inset = long_warning ? 12 : 0;
    label(45 + inset, 208, TITLE, p->error ? RED : GREEN, p->title);
    if (p->message) {
        int multiline = p->count == 1 && !p->warning && !p->digest;
        /* At y=74 the round panel has room for 266 px. Keep long live
         * statuses and failure reasons legible without scrolling them. */
        enum type face = BODY;
        char name[DISPLAY_BYTES];
        const char *message = p->message;
        if (p->digest && p->confirm) {
            display_name(name, message);
            message = name;
        }
        if (!multiline && lv_txt_get_width(message, strlen(message),
                                           fonts[BODY].font, 0, LV_TEXT_FLAG_NONE) > 266)
            face = SMALL;
        text_box(multiline ? 110 : 74 + inset, 266, face, p->error ? WHITE : MUTED,
                 message, multiline ? 3 : 1, 0);
    }
    if (p->detail) text_box(134, 290, BODY, WHITE, p->detail, 3, 0);
    if (long_warning) {
        text_box(134 + inset, 290, BODY, AMBER, p->warning, 3, 0);
    } else if (p->warning) {
        int y = line2 ? 120 : p->digest ? 98 : 104;
        text_box(y, 286, BODY, AMBER, p->warning, line2 ? 2 : 1, 0);
    }
    if (p->digest) {
        /* All 64 hex digits remain visible even while Cancel has focus. */
        label(125, 292, SMALL, MUTED, "SHA-256");
        for (int i = 0; i < 2; ++i) {
            char line[SHA_LEN + 1];
            memcpy(line, p->digest + i * SHA_LEN, SHA_LEN);
            line[SHA_LEN] = 0;
            label(148 + i * 21, 324, SMALL, WHITE, line);
        }
    }

    /* Fixed chord-safe centres. Leave the bezel clear even when the sixth
     * item is highlighted or a long filename scrolls. */
    int buttons = p->confirm || p->digest;
    int column = p->live_status || p->icon_column;
    int step = p->count == 7 ? 33 : p->count == 6 ? 34 : p->count == 5 ? 37 : buttons ? 44 : 42;
    int middle = p->count == 7 ? 180 : p->digest ? 251 :
                 (p->detail || long_warning) ? 231 + inset : p->warning ? 208 : 195;
    int first = middle - (p->count - 1) * step / 2;
    for (int i = 0; i < p->count; ++i) {
        int y = first + i * step;
        int width = buttons ? 244 : column ? 266 : y > 265 || y < 112 ? 240 : 262;
        lv_obj_t *row = menu_row(i, y, width, buttons ? 37 : step - 1, i == focus, buttons);
        enum type type = i == focus ? SELECTED : ITEM;
        int glyph = p->icon[i];
        if (column && glyph == SPL_ICON) type = i == focus ? EMPHASIS : BODY;
        int pad = glyph && !column ? 28 : 0;
        lv_obj_t *text = text_box(y, column ? 195 : width - 24 - pad, type,
                                  i == focus ? AMBER : WHITE, p->row[i], 1, i == focus);
        if (column) {
            lv_obj_add_event_cb(row, icon, LV_EVENT_DRAW_POST, (void *)(intptr_t)glyph);
            lv_obj_set_style_text_align(text, LV_TEXT_ALIGN_LEFT, 0);
            lv_obj_set_x(text, 7);
        } else if (glyph) {
            /* Center the symbol and caption together without changing the tap target. */
            lv_obj_set_style_pad_left(text, pad, 0);
            lv_obj_set_style_max_width(text, width - 24, 0);
            lv_obj_set_width(text, LV_SIZE_CONTENT);
            lv_obj_add_event_cb(text, icon, LV_EVENT_DRAW_POST, (void *)(intptr_t)glyph);
        }
        lv_obj_clear_flag(text, LV_OBJ_FLAG_CLICKABLE);
    }
    if (p->footer) label(312, 202, SMALL, MUTED, p->footer);
    else {
        if (!p->confirm) {
            lv_obj_set_x(label(312, 82, SMALL, AMBER, "Vol + / −"), -46);
            lv_obj_t *divider = box(312, 1, 14);
            lv_obj_set_x(divider, -4);
            lv_obj_set_style_bg_color(divider, lv_color_hex(AMBER), 0);
            lv_obj_set_style_bg_opa(divider, LV_OPA_70, 0);
        }
        lv_obj_t *key = box(312, 16, 16);
        lv_obj_set_x(key, p->confirm ? -34 : 15);
        lv_obj_add_event_cb(key, icon, LV_EVENT_DRAW_POST, (void *)(intptr_t)SELECT_KEY);
        lv_obj_set_x(label(312, 76, SMALL, AMBER, p->confirm ? "Confirm" : "Select"),
                     p->confirm ? 11 : 53);
    }
    lv_refr_now(NULL);
}

static void slide(void *obj, int32_t x) {
    lv_obj_set_x(obj, x);
}

void view_power(enum power_action action) {
    clear();
    if (action == POWER_OFF) {
        label(158, 310, TITLE, GREEN, "Powering off");
        label(201, 298, BODY, AMBER, "Unplug USB if connected");
    } else {
        label(180, 310, TITLE, GREEN, "Entering Mask ROM");
    }
    lv_refr_now(NULL);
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
