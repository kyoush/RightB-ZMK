/*
 * OLED status screen contents (pixel font, no icons):
 *   top:    USB / BT<n> ok|--
 *   middle: name of the active Bluetooth profile (or the editor while typing)
 *   bottom: active layer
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

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

/* OLED brightness (SSD1306 contrast). Changes go through the display work queue so they
 * never interleave with LVGL's own writes to the panel. */
static const struct device *const oled_dev = DEVICE_DT_GET(DT_CHOSEN(zephyr_display));
static uint8_t pending_contrast;

/* Brightness meter: 8 squares at the bottom right, shown for 2 s after each change. */
#define METER_MAX 8
#define METER_CELL_W 6
#define METER_CELL_H 10
#define METER_PITCH 8
#define METER_HIDE_MS 2000
static lv_obj_t *meter;
static lv_obj_t *meter_cells[METER_MAX];

static void meter_hide_cb(struct k_work *work) {
    if (meter != NULL) {
        lv_obj_add_flag(meter, LV_OBJ_FLAG_HIDDEN);
    }
}
static K_WORK_DELAYABLE_DEFINE(meter_hide_work, meter_hide_cb);

static void meter_show(void) {
    if (meter == NULL) {
        return;
    }
    int total;
    int step = ptag_brightness_step(&total);
    for (int i = 0; i < METER_MAX; i++) {
        lv_obj_set_style_bg_opa(meter_cells[i], i < step ? LV_OPA_COVER : LV_OPA_TRANSP,
                                LV_PART_MAIN);
    }
    lv_obj_clear_flag(meter, LV_OBJ_FLAG_HIDDEN);
    k_work_reschedule_for_queue(zmk_display_work_q(), &meter_hide_work, K_MSEC(METER_HIDE_MS));
}

static void contrast_work_cb(struct k_work *work) {
    display_set_contrast(oled_dev, pending_contrast);
    meter_show();
}
K_WORK_DEFINE(contrast_work, contrast_work_cb);

void ptag_apply_contrast(uint8_t value) {
    pending_contrast = value;
    if (zmk_display_is_initialized()) {
        k_work_submit_to_queue(zmk_display_work_q(), &contrast_work);
    }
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

    /* Meter: drawn in the same colour as the text, hidden until the brightness changes. */
    lv_color_t fg = lv_obj_get_style_text_color(layer_label, LV_PART_MAIN);
    meter = lv_obj_create(parent);
    lv_obj_remove_style_all(meter);
    lv_obj_set_size(meter, METER_MAX * METER_PITCH, METER_CELL_H);
    lv_obj_align(meter, LV_ALIGN_BOTTOM_RIGHT, 0, -2);
    lv_obj_clear_flag(meter, LV_OBJ_FLAG_SCROLLABLE);
    for (int i = 0; i < METER_MAX; i++) {
        lv_obj_t *c = lv_obj_create(meter);
        lv_obj_remove_style_all(c);
        lv_obj_set_size(c, METER_CELL_W, METER_CELL_H);
        lv_obj_set_pos(c, i * METER_PITCH, 0);
        lv_obj_set_style_bg_color(c, fg, LV_PART_MAIN);
        lv_obj_set_style_border_color(c, fg, LV_PART_MAIN);
        lv_obj_set_style_border_width(c, 1, LV_PART_MAIN);
        lv_obj_set_style_bg_opa(c, LV_OPA_TRANSP, LV_PART_MAIN);
        meter_cells[i] = c;
    }
    lv_obj_add_flag(meter, LV_OBJ_FLAG_HIDDEN);

    widget_ptag_init();

    /* The screen is created while the display is being initialised: apply the saved level. */
    display_set_contrast(oled_dev, ptag_contrast());
    return 0;
}
