/*
 * OLED status screen contents (pixel font, no icons):
 *   top:    "USB BT 1 2 3 4 5" with marks: dot above = connected, ring above = paired but not
 *           connected, frame = selected profile, filled box (inverted number) = in use
 *           (the selected number blinks while BLE is wanted but not connected)
 *   middle: name of the selected Bluetooth profile (or the editor while typing, or a notice)
 *   bottom: active layer
 * Adjust mode (hue / saturation / brightness / OLED brightness): a full-screen overlay with
 * title, value/max, a dot meter and a hint. The panel is yellow in its top quarter and blue in
 * the rest (seen upside down here, so the yellow band is the bottom 16 rows).
 */

#include <stdio.h>
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/display.h>
#include <zephyr/logging/log.h>
#include <lvgl.h>

#include <zmk/display.h>
#include <zmk/event_manager.h>
#include <zmk/events/endpoint_changed.h>
#include <zmk/events/ble_active_profile_changed.h>
#include <zmk/events/layer_state_changed.h>
#include <zmk/endpoints.h>
#include <zmk/ble.h>
#include <zmk/keymap.h>
#if IS_ENABLED(CONFIG_ZMK_USB)
#include <zmk/usb.h>
#endif

#include <ptag.h>

extern const lv_font_t terminus_14v;
extern const lv_font_t terminus_12;
extern const lv_font_t terminus_16b;
extern const lv_font_t xmisc_5x7;

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

/* OLED brightness (SSD1306 contrast). Changes go through the display work queue so they
 * never interleave with LVGL's own writes to the panel. */
static const struct device *const oled_dev = DEVICE_DT_GET(DT_CHOSEN(zephyr_display));
static uint8_t pending_contrast;

static void contrast_work_cb(struct k_work *work) {
    display_set_contrast(oled_dev, pending_contrast);
}
K_WORK_DEFINE(contrast_work, contrast_work_cb);

static K_SEM_DEFINE(blank_done, 0, 1);
static void blank_work_cb(struct k_work *work) {
    display_blanking_on(oled_dev);
    k_sem_give(&blank_done);
}
K_WORK_DEFINE(blank_work, blank_work_cb);

void ptag_display_blank(void) {
    if (zmk_display_is_initialized()) {
        k_sem_reset(&blank_done);
        k_work_submit_to_queue(zmk_display_work_q(), &blank_work);
        k_sem_take(&blank_done, K_MSEC(300));
    }
}

void ptag_apply_contrast(uint8_t value) {
    pending_contrast = value;
    if (zmk_display_is_initialized()) {
        k_work_submit_to_queue(zmk_display_work_q(), &contrast_work);
    }
}


/* ---- Adjust screen ---- */
#define ADJ_W 128
#define ADJ_H 64
#define METER_Y 36
#define METER_H 12
#define METER_SLOTS 16
#define METER_STEPS (METER_SLOTS * 8)
#define METER_X0 9
#define METER_PITCH 7

static lv_obj_t *adj_cont;
static lv_obj_t *adj_title;
static lv_obj_t *adj_value;
static lv_obj_t *adj_meter;
static lv_obj_t *adj_hint;
LV_DRAW_BUF_DEFINE_STATIC(meter_buf, ADJ_W, METER_H, LV_COLOR_FORMAT_I1);

/* Hue ring: only in the blue part (rows 0-47). Hue 0 sits at 10 o'clock, clockwise. */
#define RING_H 48
#define RING_CX 64
#define RING_CY 24
#define RING_R 22
#define RING_OFFSET 300 /* screen angle of hue 0, from 12 o'clock */
static lv_obj_t *hue_cont; /* everything that belongs to the ring screen */
static lv_obj_t *ring_canvas;
static lv_obj_t *ring_num;
LV_DRAW_BUF_DEFINE_STATIC(ring_buf, ADJ_W, RING_H, LV_COLOR_FORMAT_I1);

/* RGB effect screen: the name, and one dot per effect (the selected one is bigger). */
#define DOTS_H 4
#define DOT_PITCH 10
static lv_obj_t *fx_cont;
static lv_obj_t *fx_name;
static lv_obj_t *fx_dots;
LV_DRAW_BUF_DEFINE_STATIC(dots_buf, ADJ_W, DOTS_H, LV_COLOR_FORMAT_I1);

static const char *const adj_titles[PTAG_ADJ_COUNT] = {
    [PTAG_ADJ_HUE] = "RGB hue",
    [PTAG_ADJ_SAT] = "RGB saturation",
    [PTAG_ADJ_BRT] = "RGB brightness",
    [PTAG_ADJ_OLED] = "OLED brightness",
    [PTAG_ADJ_SPEED] = "RGB speed",
    [PTAG_ADJ_POWER] = "Power off",
    [PTAG_ADJ_BOOT] = "Bootloader",
};

/* Write a pixel of a 1-bit canvas straight into its buffer. lv_canvas_set_px() would mark the
 * object dirty for every pixel (thousands of times per redraw): whoever draws calls
 * lv_obj_invalidate() once when it is done. */
static void px(lv_obj_t *canvas, int x, int y, bool on) {
    lv_draw_buf_t *buf = lv_canvas_get_draw_buf(canvas);
    if (x < 0 || y < 0 || x >= ADJ_W || y >= (int)buf->header.h) {
        return;
    }
    uint8_t *byte = lv_draw_buf_goto_xy(buf, x, y);
    uint8_t mask = 0x80 >> (x & 7);
    *byte = on ? (*byte | mask) : (*byte & ~mask);
}

/* Clear a whole canvas at once (a per-pixel loop took 7 ms for the top row). */
static void canvas_clear(lv_obj_t *canvas) {
    lv_draw_buf_t *buf = lv_canvas_get_draw_buf(canvas);
    memset(lv_draw_buf_goto_xy(buf, 0, 0), 0, (size_t)buf->header.stride * buf->header.h);
}

static void rect(lv_obj_t *canvas, int x, int y, int w, int h, bool on) {
    for (int j = 0; j < h; j++) {
        for (int i = 0; i < w; i++) {
            px(canvas, x + i, y + j, on);
        }
    }
}

/* 16 slots x 8 dots (2 columns x 4 rows, filled from the bottom row up, left then right):
 * 128 steps. Lit dot = 2x2 px, dot not reached yet = 1 px. */
static void meter_draw(int value, int max) {
    int lit = max > 0 ? (value * METER_STEPS + max / 2) / max : 0;
    canvas_clear(adj_meter);
    for (int slot = 0; slot < METER_SLOTS; slot++) {
        for (int k = 0; k < 8; k++) {
            int row = 3 - (k / 2);
            int col = k % 2;
            int x = METER_X0 + slot * METER_PITCH + col * 3;
            int y = row * 3;
            if (slot * 8 + k < lit) {
                rect(adj_meter, x, y, 2, 2, true);
            } else {
                px(adj_meter, x, y + 1, true);
            }
        }
    }
    lv_obj_invalidate(adj_meter);
}

/* Point on the ring at a screen angle (degrees from 12 o'clock, clockwise), rounded. */
static void ring_pos(int deg, int *x, int *y) {
    deg = ((deg % 360) + 360) % 360;
    int sx = (int)lv_trigo_sin((int16_t)deg) * RING_R; /* +-32767 * r */
    int cy = (int)lv_trigo_cos((int16_t)deg) * RING_R;
    *x = RING_CX + (sx >= 0 ? (sx + 16384) / 32768 : -((-sx + 16384) / 32768));
    *y = RING_CY - (cy >= 0 ? (cy + 16384) / 32768 : -((-cy + 16384) / 32768));
}

/* 36 dots every 10 degrees (2x2 every 60 degrees = the primary/secondary colours),
 * and the current hue as a 5x5 dot with cut corners. */
static void ring_draw(int hue) {
    canvas_clear(ring_canvas);
    for (int k = 0; k < 36; k++) {
        int x, y;
        ring_pos(RING_OFFSET + k * 10, &x, &y);
        if (k % 6 == 0) {
            rect(ring_canvas, x - 1, y - 1, 2, 2, true);
        } else {
            px(ring_canvas, x, y, true);
        }
    }
    int x, y;
    ring_pos(RING_OFFSET + hue, &x, &y);
    rect(ring_canvas, x - 1, y - 2, 3, 5, true);
    rect(ring_canvas, x - 2, y - 1, 5, 3, true);
    lv_obj_invalidate(ring_canvas);
}

static void dots_draw(int index, int count) {
    canvas_clear(fx_dots);
    int x0 = (ADJ_W - count * DOT_PITCH) / 2 + 3;
    for (int i = 0; i < count; i++) {
        if (i == index) {
            rect(fx_dots, x0 + i * DOT_PITCH, 0, 4, 4, true);
        } else {
            rect(fx_dots, x0 + i * DOT_PITCH + 1, 1, 2, 2, true);
        }
    }
    lv_obj_invalidate(fx_dots);
}

static void adjust_work_cb(struct k_work *work) {
    if (adj_cont == NULL) {
        return;
    }
    struct ptag_adjust_view v;
    ptag_adjust_snapshot(&v);
    if (!v.active) {
        lv_obj_add_flag(adj_cont, LV_OBJ_FLAG_HIDDEN);
        return;
    }
    if (v.item == PTAG_ADJ_EFFECT) {
        lv_label_set_text(fx_name, v.name);
        dots_draw(v.value, v.max);
        lv_obj_add_flag(hue_cont, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(adj_title, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(adj_value, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(adj_meter, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(adj_hint, LV_OBJ_FLAG_HIDDEN);
        lv_obj_clear_flag(fx_cont, LV_OBJ_FLAG_HIDDEN);
        lv_obj_clear_flag(adj_cont, LV_OBJ_FLAG_HIDDEN);
        return;
    }
    lv_obj_add_flag(fx_cont, LV_OBJ_FLAG_HIDDEN);
    if (v.item == PTAG_ADJ_HUE) {
        char num[8];
        snprintf(num, sizeof(num), "%d", v.value);
        lv_label_set_text(ring_num, num);
        ring_draw(v.value);
        lv_obj_add_flag(adj_title, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(adj_value, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(adj_meter, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(adj_hint, LV_OBJ_FLAG_HIDDEN);
        lv_obj_clear_flag(hue_cont, LV_OBJ_FLAG_HIDDEN);
        lv_obj_clear_flag(adj_cont, LV_OBJ_FLAG_HIDDEN);
        return;
    }
    lv_obj_add_flag(hue_cont, LV_OBJ_FLAG_HIDDEN);
    lv_obj_clear_flag(adj_title, LV_OBJ_FLAG_HIDDEN);
    lv_obj_clear_flag(adj_value, LV_OBJ_FLAG_HIDDEN);
    lv_obj_clear_flag(adj_meter, LV_OBJ_FLAG_HIDDEN);
    lv_obj_clear_flag(adj_hint, LV_OBJ_FLAG_HIDDEN);
    char buf[32] = "";
    bool no_value = v.item == PTAG_ADJ_SPEED && v.value < 0;
    if (no_value) {
        lv_obj_add_flag(adj_meter, LV_OBJ_FLAG_HIDDEN);
    }
    if (v.item == PTAG_ADJ_SPEED) {
        /* The bottom line names the effect the speed belongs to. */
        snprintf(buf, sizeof(buf), no_value ? "%s: no speed" : "%s", v.name);
        lv_label_set_text(adj_title, adj_titles[v.item]);
        lv_label_set_text(adj_hint, buf);
        if (no_value) {
            snprintf(buf, sizeof(buf), "---");
        } else {
            snprintf(buf, sizeof(buf), "%d/%d", v.value, v.max);
        }
    } else if (v.item == PTAG_ADJ_POWER || v.item == PTAG_ADJ_BOOT) {
        bool boot = v.item == PTAG_ADJ_BOOT;
        if (v.power_done) {
            snprintf(buf, sizeof(buf), "%s...", adj_titles[v.item]);
            lv_label_set_text(adj_title, buf);
            buf[0] = 0;
        } else {
            lv_label_set_text(adj_title, adj_titles[v.item]);
        }
        lv_label_set_text(adj_hint, !v.power_done ? "keep holding" : boot ? "write uf2" : "bye");
    } else {
        lv_label_set_text(adj_title, adj_titles[v.item]);
        lv_label_set_text(adj_hint, "rotate encoder");
        snprintf(buf, sizeof(buf), "%d/%d", v.value, v.max);
    }
    lv_label_set_text(adj_value, buf);
    meter_draw(MAX(v.value, 0), v.max);
    lv_obj_clear_flag(adj_cont, LV_OBJ_FLAG_HIDDEN);
}
K_WORK_DEFINE(adjust_work, adjust_work_cb);

void ptag_adjust_notify(void) {
    if (zmk_display_is_initialized() && adj_cont != NULL) {
        k_work_submit_to_queue(zmk_display_work_q(), &adjust_work);
    }
}

static lv_obj_t *make_label(lv_obj_t *parent, const lv_font_t *font, int y) {
    lv_obj_t *l = lv_label_create(parent);
    lv_obj_set_style_text_font(l, font, LV_PART_MAIN);
    lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);
    lv_obj_set_width(l, ADJ_W);
    lv_obj_set_pos(l, 0, y);
    return l;
}

static lv_obj_t *make_overlay(lv_obj_t *parent, lv_color_t bg) {
    lv_obj_t *c = lv_obj_create(parent);
    lv_obj_remove_style_all(c);
    lv_obj_set_size(c, ADJ_W, ADJ_H);
    lv_obj_set_pos(c, 0, 0);
    lv_obj_clear_flag(c, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(c, bg, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(c, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_add_flag(c, LV_OBJ_FLAG_HIDDEN);
    return c;
}

static lv_obj_t *make_canvas(lv_obj_t *parent, lv_draw_buf_t *buf, int y, lv_color32_t fg) {
    lv_obj_t *cv = lv_canvas_create(parent);
    lv_canvas_set_draw_buf(cv, buf);
    lv_canvas_set_palette(cv, 0, (lv_color32_t){.red = 0, .green = 0, .blue = 0, .alpha = 0});
    lv_canvas_set_palette(cv, 1, fg);
    lv_obj_set_pos(cv, 0, y);
    return cv;
}

static lv_obj_t *small_label(lv_obj_t *parent, const lv_font_t *font, const char *text, int x,
                             int y, int w, lv_text_align_t align) {
    lv_obj_t *l = lv_label_create(parent);
    lv_obj_set_style_text_font(l, font, LV_PART_MAIN);
    lv_obj_set_style_text_align(l, align, LV_PART_MAIN);
    lv_obj_set_width(l, w);
    lv_obj_set_pos(l, x, y);
    lv_label_set_text(l, text);
    return l;
}

static void adjust_screens_init(lv_obj_t *parent, lv_obj_t *text_ref) {
    lv_color_t fg = lv_obj_get_style_text_color(text_ref, LV_PART_MAIN);
    lv_color_t bg = lv_obj_get_style_bg_color(parent, LV_PART_MAIN);
    lv_color32_t fg32 = {.red = fg.red, .green = fg.green, .blue = fg.blue, .alpha = 255};

    LV_DRAW_BUF_INIT_STATIC(meter_buf);
    adj_cont = make_overlay(parent, bg);
    adj_title = make_label(adj_cont, &terminus_12, 1);
    adj_value = make_label(adj_cont, &terminus_16b, 17);
    adj_meter = make_canvas(adj_cont, &meter_buf, METER_Y, fg32);
    adj_hint = make_label(adj_cont, &xmisc_5x7, 53);
    lv_label_set_text(adj_hint, "rotate encoder");

    /* Hue ring screen: fixed Red / Green marks next to the ring, Blue and the title in the
     * yellow band (rows 48-63). */
    LV_DRAW_BUF_INIT_STATIC(ring_buf);
    hue_cont = lv_obj_create(adj_cont);
    lv_obj_remove_style_all(hue_cont);
    lv_obj_set_size(hue_cont, ADJ_W, ADJ_H);
    lv_obj_set_pos(hue_cont, 0, 0);
    lv_obj_clear_flag(hue_cont, LV_OBJ_FLAG_SCROLLABLE);
    ring_canvas = make_canvas(hue_cont, &ring_buf, 0, fg32);
    ring_num = small_label(hue_cont, &terminus_16b, "", RING_CX - 32, RING_CY - 8, 64,
                           LV_TEXT_ALIGN_CENTER);
    small_label(hue_cont, &xmisc_5x7, "Red", 2, 8, 40, LV_TEXT_ALIGN_RIGHT);
    small_label(hue_cont, &xmisc_5x7, "Green", 87, 8, 40, LV_TEXT_ALIGN_LEFT);
    small_label(hue_cont, &xmisc_5x7, "Blue", 44, 52, 40, LV_TEXT_ALIGN_CENTER);
    small_label(hue_cont, &terminus_12, "RGB", 2, 50, 44, LV_TEXT_ALIGN_RIGHT);
    small_label(hue_cont, &terminus_12, "Hue", 82, 50, 44, LV_TEXT_ALIGN_LEFT);

    LV_DRAW_BUF_INIT_STATIC(dots_buf);
    fx_cont = lv_obj_create(adj_cont);
    lv_obj_remove_style_all(fx_cont);
    lv_obj_set_size(fx_cont, ADJ_W, ADJ_H);
    lv_obj_set_pos(fx_cont, 0, 0);
    lv_obj_clear_flag(fx_cont, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(fx_cont, LV_OBJ_FLAG_HIDDEN);
    fx_name = make_label(fx_cont, &terminus_16b, 10);
    fx_dots = make_canvas(fx_cont, &dots_buf, 34, fg32);
    small_label(fx_cont, &terminus_12, "RGB effect", 0, 50, ADJ_W, LV_TEXT_ALIGN_CENTER);
}

static lv_obj_t *top_tok[6]; /* USB, 1..5 */
static lv_obj_t *top_canvas;
static lv_obj_t *top_inv_label; /* the number in use, in the background colour */
static lv_obj_t *name_label;
static lv_obj_t *layer_label;

#define TOP_H 26
#define TOP_PROFILES 5
#define BT_LABEL_X 32
#define TOP_TEXT_Y 7
LV_DRAW_BUF_DEFINE_STATIC(top_buf, ADJ_W, TOP_H, LV_COLOR_FORMAT_I1);

/* Left edge and width of USB and the numbers 1..5 (the font is 8 px per character). The row is
 * 3 px from the left and 4 px from the right edge, so the frames around the ends stay on screen. */
static const uint8_t tok_x[1 + TOP_PROFILES] = {4, 55, 70, 85, 100, 115};
static const uint8_t tok_w[1 + TOP_PROFILES] = {24, 8, 8, 8, 8, 8};
static const char *const tok_text[1 + TOP_PROFILES] = {"USB", "1", "2", "3", "4", "5"};

struct top_view {
    int8_t output;   /* -1 none, 0 USB, 1..TOP_PROFILES = BT profile in use */
    int8_t selected; /* 1..TOP_PROFILES: selected BT profile */
    bool usb_on;
    uint8_t bt[TOP_PROFILES]; /* 0 empty, 1 paired (offline), 2 connected */
    bool waiting;             /* BLE wanted, selected profile not connected */
    bool blink_off;
};

static void blink_burst(void);

/* Notice shown instead of the name for a short while. */
#define NOTICE_MS 3000
static char notice_text[24];
static int64_t notice_until;

void ptag_notice_show(const char *msg) {
    snprintf(notice_text, sizeof(notice_text), "%s", msg);
    notice_until = k_uptime_get() + NOTICE_MS;
    blink_burst();
    ptag_notify();
}

struct ptag_widget_state {
    bool editing;
    char text[PTAG_NAME_LEN + 2];
    int edit_profile;
    int layer_index;
    const char *layer_name;
    struct top_view top;
};

static bool blink_phase;

static struct ptag_widget_state get_state(const zmk_event_t *_eh) {
    struct ptag_view view;
    struct ptag_widget_state s = {};

    ptag_snapshot(&view);
    s.editing = view.editing;
    s.edit_profile = view.profile;
    snprintf(s.text, sizeof(s.text), "%s", view.text);
    s.layer_index = zmk_keymap_highest_layer_active();
    s.layer_name = zmk_keymap_layer_name(zmk_keymap_layer_index_to_id(s.layer_index));

    struct zmk_endpoint_instance sel = zmk_endpoint_get_selected();
    struct top_view *t = &s.top;
    t->output = sel.transport == ZMK_TRANSPORT_USB   ? 0
                : sel.transport == ZMK_TRANSPORT_BLE ? sel.ble.profile_index + 1
                                                     : -1;
    if (t->output > TOP_PROFILES) {
        t->output = -1;
    }
    int selected = zmk_ble_active_profile_index();
    t->selected = (selected >= 0 && selected < TOP_PROFILES) ? selected + 1 : 0;
#if IS_ENABLED(CONFIG_ZMK_USB)
    t->usb_on = zmk_usb_is_hid_ready();
#endif
    for (int i = 0; i < TOP_PROFILES && i < ZMK_BLE_PROFILE_COUNT; i++) {
        t->bt[i] = zmk_ble_profile_is_connected(i) ? 2 : (zmk_ble_profile_is_open(i) ? 0 : 1);
    }
    t->waiting = zmk_endpoint_get_preferred_transport() == ZMK_TRANSPORT_BLE && t->selected > 0 &&
                 t->bt[t->selected - 1] != 2;
    t->blink_off = t->waiting && blink_phase;
    /* Selected another profile that is not connected: blink the number a few times. */
    static int last_selected;
    if (t->selected != last_selected) {
        last_selected = t->selected;
        if (t->waiting) {
            blink_burst();
        }
    }
    return s;
}

static void top_draw(const struct top_view *t) {
    static struct top_view last;
    static bool drawn;
    if (drawn && memcmp(&last, t, sizeof(last)) == 0) {
        return;
    }
    last = *t;
    drawn = true;

    /* Marks of a token (k = 0 USB, 1..5 BT profiles), all above or around its number:
     *   dot above        connected          ring above   paired, not connected
     *   frame            selected profile   filled box   in use (number drawn in the
     *                                                    background colour by inv_label)
     * While the selected profile blinks, all of its marks and its number are off. */
    int inv_k = -1;
    for (int k = 0; k <= TOP_PROFILES; k++) {
        bool hidden = t->blink_off && k == t->selected;
        const char *want = hidden ? "" : tok_text[k];
        if (strcmp(lv_label_get_text(top_tok[k]), want) != 0) {
            lv_label_set_text(top_tok[k], want);
        }
        if (!hidden && k == t->output) {
            inv_k = k;
        }
    }
    if (inv_k >= 0) {
        lv_obj_set_x(top_inv_label, tok_x[inv_k]);
        lv_label_set_text(top_inv_label, tok_text[inv_k]);
    } else {
        lv_label_set_text(top_inv_label, "");
    }

    canvas_clear(top_canvas);
    for (int k = 0; k <= TOP_PROFILES; k++) {
        if (t->blink_off && k == t->selected) {
            continue;
        }
        int w = tok_w[k];
        int x = tok_x[k];
        int cx = x + w / 2 - 1; /* left of the 3 px dot */
        int state = k == 0 ? (t->usb_on ? 2 : 0) : t->bt[k - 1];
        if (state == 2) {
            rect(top_canvas, cx, 1, 3, 3, true);
        } else if (state == 1) {
            /* 5x5 ring with cut corners: its middle stays dark. */
            rect(top_canvas, cx, 0, 3, 1, true);
            rect(top_canvas, cx, 4, 3, 1, true);
            rect(top_canvas, cx - 1, 1, 1, 3, true);
            rect(top_canvas, cx + 3, 1, 1, 3, true);
        }
        if (k == t->output) {
            rect(top_canvas, x - 1, 6, w + 2, 18, true);
        } else if (k > 0 && k == t->selected) {
            rect(top_canvas, x - 1, 6, w + 2, 1, true);
            rect(top_canvas, x - 1, 23, w + 2, 1, true);
            rect(top_canvas, x - 1, 6, 1, 18, true);
            rect(top_canvas, x + w, 6, 1, 18, true);
        }
    }
    lv_obj_invalidate(top_canvas);
}

static void update_cb(struct ptag_widget_state s) {
    char mid[48] = {};
    char bottom[24] = {};
    bool notice = !s.editing && k_uptime_get() < notice_until;

    top_draw(&s.top);

    if (s.editing) {
        snprintf(mid, sizeof(mid), "BT%d name:", s.edit_profile + 1);
    } else if (notice) {
        snprintf(mid, sizeof(mid), "%s", notice_text);
    } else {
        snprintf(mid, sizeof(mid), "%s", s.text[0] != 0 ? s.text : "(no name)");
    }

    if (s.editing) {
        /* The typed name goes in the bottom 16 rows (yellow): on a line across the boundary at
         * row 48 it would be half blue, half yellow. */
        snprintf(bottom, sizeof(bottom), "%s", s.text);
    } else if (s.layer_name != NULL && s.layer_name[0] != 0) {
        snprintf(bottom, sizeof(bottom), "%s", s.layer_name);
    } else {
        snprintf(bottom, sizeof(bottom), "Layer %d", s.layer_index);
    }

    /* Every change makes LVGL redraw and resend the panel over I2C: touch nothing that is the same. */
    int name_y = 30;
    if (lv_obj_get_y(name_label) != name_y) {
        lv_obj_set_y(name_label, name_y);
    }
    if (strcmp(lv_label_get_text(name_label), mid) != 0) {
        lv_label_set_text(name_label, mid);
    }
    if (strcmp(lv_label_get_text(layer_label), bottom) != 0) {
        lv_label_set_text(layer_label, bottom);
    }
}

ZMK_DISPLAY_WIDGET_LISTENER(widget_ptag, struct ptag_widget_state, update_cb, get_state)
ZMK_SUBSCRIPTION(widget_ptag, zmk_endpoint_changed);
ZMK_SUBSCRIPTION(widget_ptag, zmk_layer_state_changed);
#if defined(CONFIG_ZMK_BLE)
ZMK_SUBSCRIPTION(widget_ptag, zmk_ble_active_profile_changed);
#endif

void ptag_notify(void) {
    if (zmk_display_is_initialized() && name_label != NULL) {
        widget_ptag_refresh_state(NULL);
        k_work_submit_to_queue(zmk_display_work_q(), &widget_ptag_work);
    }
}

/* Connection changes of other profiles raise no event: look at the state every 2 s (nothing is
 * redrawn unless something changed). A blink burst is 3 blinks, 150 ms per half. */
#define SLOW_TICK_MS 2000
#define BLINK_MS 150
#define BLINK_TOGGLES 6
static int blink_left;
static void tick_cb(struct k_work *work);
static K_WORK_DELAYABLE_DEFINE(tick_work, tick_cb);

static void tick_cb(struct k_work *work) {
    int next = SLOW_TICK_MS;
    if (blink_left > 0) {
        blink_phase = !blink_phase;
        blink_left--;
        next = BLINK_MS;
        if (blink_left == 0) {
            blink_phase = false;
        }
    }
    update_cb(get_state(NULL));
    k_work_reschedule_for_queue(zmk_display_work_q(), &tick_work, K_MSEC(next));
}

static void blink_burst(void) {
    blink_left = BLINK_TOGGLES;
    k_work_reschedule_for_queue(zmk_display_work_q(), &tick_work, K_NO_WAIT);
}

int ptag_widget_init(lv_obj_t *parent) {
    for (int k = 0; k <= TOP_PROFILES; k++) {
        top_tok[k] = lv_label_create(parent);
        lv_obj_set_style_text_font(top_tok[k], &terminus_14v, LV_PART_MAIN);
        lv_obj_set_pos(top_tok[k], tok_x[k], TOP_TEXT_Y);
        lv_label_set_text(top_tok[k], tok_text[k]);
    }
    lv_obj_t *bt_label = lv_label_create(parent);
    lv_obj_set_style_text_font(bt_label, &terminus_14v, LV_PART_MAIN);
    lv_obj_set_pos(bt_label, BT_LABEL_X, TOP_TEXT_Y);
    lv_label_set_text(bt_label, "BT");

    name_label = lv_label_create(parent);
    lv_obj_set_style_text_font(name_label, &terminus_14v, LV_PART_MAIN);
    lv_obj_set_style_text_align(name_label, LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);
    lv_obj_set_width(name_label, ADJ_W);
    lv_obj_set_pos(name_label, 0, 30);

    layer_label = lv_label_create(parent);
    lv_obj_set_style_text_font(layer_label, &terminus_14v, LV_PART_MAIN);
    lv_obj_align(layer_label, LV_ALIGN_BOTTOM_LEFT, 0, 0);

    adjust_screens_init(parent, layer_label);

    /* Marks of the top row are drawn on a canvas over its text. */
    lv_color_t fg = lv_obj_get_style_text_color(layer_label, LV_PART_MAIN);
    lv_color32_t fg32 = {.red = fg.red, .green = fg.green, .blue = fg.blue, .alpha = 255};
    LV_DRAW_BUF_INIT_STATIC(top_buf);
    top_canvas = make_canvas(parent, &top_buf, 0, fg32);
    top_inv_label = lv_label_create(parent);
    lv_obj_set_style_text_font(top_inv_label, &terminus_14v, LV_PART_MAIN);
    lv_obj_set_style_text_color(top_inv_label, lv_obj_get_style_bg_color(parent, LV_PART_MAIN),
                                LV_PART_MAIN);
    lv_obj_set_pos(top_inv_label, tok_x[0], TOP_TEXT_Y);
    lv_label_set_text(top_inv_label, "");
    lv_obj_move_foreground(adj_cont);

    widget_ptag_init();
    k_work_reschedule_for_queue(zmk_display_work_q(), &tick_work, K_MSEC(SLOW_TICK_MS));

    /* The screen is created while the display is being initialised: apply the saved level. */
    display_set_contrast(oled_dev, ptag_contrast());
    return 0;
}
