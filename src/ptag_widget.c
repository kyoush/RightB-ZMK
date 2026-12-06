/*
 * OLED status screen contents (pixel font, no icons):
 *   top:    USB / BT<n> ok|--
 *   middle: name of the active Bluetooth profile (or the editor while typing)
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
LV_DRAW_BUF_DEFINE_STATIC(meter_buf, ADJ_W, METER_H, LV_COLOR_FORMAT_I1);

static lv_obj_t *bd_cont;
static lv_obj_t *bd_canvas;
LV_DRAW_BUF_DEFINE_STATIC(bd_buf, ADJ_W, ADJ_H, LV_COLOR_FORMAT_I1);
#define BOUNDARY_HIDE_MS 10000

static const char *const adj_titles[PTAG_ADJ_COUNT] = {
    [PTAG_ADJ_HUE] = "RGB hue",
    [PTAG_ADJ_SAT] = "RGB saturation",
    [PTAG_ADJ_BRT] = "RGB brightness",
    [PTAG_ADJ_OLED] = "OLED brightness",
};

static void px(lv_obj_t *canvas, int x, int y, bool on) {
    if (x < 0 || y < 0 || x >= ADJ_W) {
        return;
    }
    lv_canvas_set_px(canvas, x, y, on ? lv_color_white() : lv_color_black(), LV_OPA_COVER);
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
    rect(adj_meter, 0, 0, ADJ_W, METER_H, false);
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
    char buf[24];
    lv_label_set_text(adj_title, adj_titles[v.item]);
    snprintf(buf, sizeof(buf), "%d/%d", v.value, v.max);
    lv_label_set_text(adj_value, buf);
    meter_draw(v.value, v.max);
    lv_obj_clear_flag(adj_cont, LV_OBJ_FLAG_HIDDEN);
}
K_WORK_DEFINE(adjust_work, adjust_work_cb);

void ptag_adjust_notify(void) {
    if (zmk_display_is_initialized() && adj_cont != NULL) {
        k_work_submit_to_queue(zmk_display_work_q(), &adjust_work);
    }
}

static void boundary_hide_cb(struct k_work *work) {
    if (bd_cont != NULL) {
        lv_obj_add_flag(bd_cont, LV_OBJ_FLAG_HIDDEN);
    }
}
static K_WORK_DELAYABLE_DEFINE(boundary_hide_work, boundary_hide_cb);

static void boundary_show_cb(struct k_work *work) {
    if (bd_cont == NULL) {
        return;
    }
    lv_obj_clear_flag(bd_cont, LV_OBJ_FLAG_HIDDEN);
    k_work_reschedule_for_queue(zmk_display_work_q(), &boundary_hide_work,
                                K_MSEC(BOUNDARY_HIDE_MS));
}
K_WORK_DEFINE(boundary_show_work, boundary_show_cb);

void ptag_boundary_show(void) {
    if (zmk_display_is_initialized() && bd_cont != NULL) {
        k_work_submit_to_queue(zmk_display_work_q(), &boundary_show_work);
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

static void adjust_screens_init(lv_obj_t *parent, lv_obj_t *text_ref) {
    lv_color_t fg = lv_obj_get_style_text_color(text_ref, LV_PART_MAIN);
    lv_color_t bg = lv_obj_get_style_bg_color(parent, LV_PART_MAIN);
    lv_color32_t fg32 = {.red = fg.red, .green = fg.green, .blue = fg.blue, .alpha = 255};

    LV_DRAW_BUF_INIT_STATIC(meter_buf);
    adj_cont = make_overlay(parent, bg);
    adj_title = make_label(adj_cont, &terminus_12, 1);
    adj_value = make_label(adj_cont, &terminus_16b, 17);
    adj_meter = make_canvas(adj_cont, &meter_buf, METER_Y, fg32);
    lv_obj_t *hint = make_label(adj_cont, &xmisc_5x7, 53);
    lv_label_set_text(hint, "rotate encoder");

    /* Boundary test: lines at rows 16, 32 and 48 (the yellow/blue boundary is expected at 48
     * when the screen is upside down) and 8-row ticks. */
    LV_DRAW_BUF_INIT_STATIC(bd_buf);
    bd_cont = make_overlay(parent, bg);
    bd_canvas = make_canvas(bd_cont, &bd_buf, 0, fg32);
    rect(bd_canvas, 0, 0, ADJ_W, ADJ_H, false);
    for (int y = 0; y < ADJ_H; y += 8) {
        int len = (y % 16 == 0) ? 128 : 6;
        for (int x = 0; x < len; x += (len == 128 ? 2 : 1)) {
            px(bd_canvas, x, y, true);
            px(bd_canvas, ADJ_W - 1 - x, y, len != 128);
        }
    }
    lv_obj_t *l16 = make_label(bd_cont, &xmisc_5x7, 9);
    lv_label_set_text(l16, "16");
    lv_obj_t *l32 = make_label(bd_cont, &xmisc_5x7, 25);
    lv_label_set_text(l32, "32");
    lv_obj_t *l48 = make_label(bd_cont, &xmisc_5x7, 41);
    lv_label_set_text(l48, "48 (boundary?)");
}

static lv_obj_t *top_label;
static lv_obj_t *name_label;
static lv_obj_t *layer_label;

struct ptag_widget_state {
    bool editing;
    char text[PTAG_NAME_LEN + 2];
    enum zmk_transport transport;
    int profile;
    int edit_profile;
    bool connected;
    int layer_index;
    const char *layer_name;
};

static struct ptag_widget_state get_state(const zmk_event_t *_eh) {
    struct ptag_view view;
    struct zmk_endpoint_instance sel = zmk_endpoint_get_selected();
    struct ptag_widget_state s = {.transport = sel.transport, .profile = sel.ble.profile_index};

    ptag_snapshot(&view);
    s.editing = view.editing;
    s.edit_profile = view.profile;
    snprintf(s.text, sizeof(s.text), "%s", view.text);
    if (s.transport == ZMK_TRANSPORT_NONE) {
        s.transport = zmk_endpoint_get_preferred_transport();
    }
    s.profile = zmk_ble_active_profile_index();
    s.connected = zmk_ble_active_profile_is_connected();
    s.layer_index = zmk_keymap_highest_layer_active();
    s.layer_name = zmk_keymap_layer_name(zmk_keymap_layer_index_to_id(s.layer_index));
    return s;
}

static void update_cb(struct ptag_widget_state s) {
    char top[24] = {};
    char mid[48] = {};
    char bottom[24] = {};

    if (s.transport == ZMK_TRANSPORT_BLE) {
        snprintf(top, sizeof(top), "BT%d %s", s.profile + 1, s.connected ? "ok" : "--");
    } else if (s.transport == ZMK_TRANSPORT_USB) {
        snprintf(top, sizeof(top), "USB");
    } else {
        snprintf(top, sizeof(top), "---");
    }

    if (s.editing) {
        snprintf(mid, sizeof(mid), "BT%d name:\n%s", s.edit_profile + 1, s.text);
    } else if (s.transport == ZMK_TRANSPORT_BLE) {
        snprintf(mid, sizeof(mid), "%s", s.text[0] != 0 ? s.text : "(no name)");
    }

    if (s.layer_name != NULL && s.layer_name[0] != 0) {
        snprintf(bottom, sizeof(bottom), "%s", s.layer_name);
    } else {
        snprintf(bottom, sizeof(bottom), "Layer %d", s.layer_index);
    }

    lv_label_set_text(top_label, top);
    lv_label_set_text(name_label, mid);
    lv_label_set_text(layer_label, bottom);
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

int ptag_widget_init(lv_obj_t *parent) {
    top_label = lv_label_create(parent);
    lv_obj_set_style_text_font(top_label, &terminus_14v, LV_PART_MAIN);
    lv_obj_align(top_label, LV_ALIGN_TOP_LEFT, 0, 0);

    name_label = lv_label_create(parent);
    lv_obj_set_style_text_font(name_label, &terminus_14v, LV_PART_MAIN);
    lv_obj_set_style_text_align(name_label, LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);
    lv_obj_align(name_label, LV_ALIGN_CENTER, 0, 0);

    layer_label = lv_label_create(parent);
    lv_obj_set_style_text_font(layer_label, &terminus_14v, LV_PART_MAIN);
    lv_obj_align(layer_label, LV_ALIGN_BOTTOM_LEFT, 0, 0);

    adjust_screens_init(parent, layer_label);

    widget_ptag_init();

    /* The screen is created while the display is being initialised: apply the saved level. */
    display_set_contrast(oled_dev, ptag_contrast());
    return 0;
}
