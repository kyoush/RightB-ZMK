/*
 * Name tags for Bluetooth profiles, typed on the keyboard itself.
 *
 * Fn1 + E (&ptk PTAG_EDIT) switches to the "Name" layer. On that layer every key is
 * &ptk <keycode>: letters/digits/space/-/. are appended to the name, Backspace deletes,
 * Enter saves, Esc cancels. Nothing is sent to the host while editing.
 * Names are stored with the Zephyr settings subsystem ("rightb_ptag/<profile>").
 */

#define DT_DRV_COMPAT rightb_behavior_ptag_key

#include <string.h>
#include <stdio.h>

#include <zephyr/device.h>
#include <zephyr/kernel.h>
#include <zephyr/settings/settings.h>
#include <zephyr/logging/log.h>
#include <drivers/behavior.h>

#include <zmk/behavior.h>
#include <zmk/keymap.h>
#include <zmk/ble.h>
#include <zmk/endpoints.h>
#include <zmk/pm.h>
#if IS_ENABLED(CONFIG_ZMK_RGB_UNDERGLOW)
#include <zmk/rgb_underglow.h>
#endif
#if IS_ENABLED(CONFIG_KEYPAW_RGB_MATRIX)
#include <zmk/rgb_matrix.h>
/* ptag_matrix.c (not in ptag.h: the host tests include that without Zephyr) */
int ptag_matrix_load_effects(size_t len, settings_read_cb read_cb, void *cb_arg);
#endif

#include <ptag.h>
#include <ptag_core.h>

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

#if DT_HAS_COMPAT_STATUS_OKAY(DT_DRV_COMPAT)

#define HID_ENTER 0x28
#define HID_ESC 0x29
#define HID_BSPC 0x2A
#define HID_RIGHT 0x4F
#define HID_LEFT 0x50
#define HID_LSHIFT 0xE1
#define HID_RSHIFT 0xE5

static K_MUTEX_DEFINE(ptag_lock);
static struct ptag_settings cfg_ram = {.oled = PTAG_OLED_DEFAULT};
#define names (cfg_ram.names)
#define oled_contrast (cfg_ram.oled)
static char edit_buf[PTAG_NAME_LEN + 1];
static int edit_profile;
static bool editing;
static bool shift_held;

struct ptag_config {
    int edit_layer;
    int adjust_layer;
};

static int active_profile(void) {
    int p = zmk_ble_active_profile_index();
    return (p >= 0 && p < PTAG_MAX_PROFILES) ? p : 0;
}

void ptag_snapshot(struct ptag_view *view) {
    k_mutex_lock(&ptag_lock, K_FOREVER);
    view->editing = editing;
    view->profile = editing ? edit_profile : active_profile();
    if (editing) {
        snprintf(view->text, sizeof(view->text), "%s_", edit_buf);
    } else {
        snprintf(view->text, sizeof(view->text), "%s", names[active_profile()]);
    }
    k_mutex_unlock(&ptag_lock);
}

/* OLED brightness: the SSD1306 contrast register itself (0-255), changed in the adjust mode. */
uint8_t ptag_contrast(void) {
    return oled_contrast;
}

/* ---- Saved settings: one record, "rightb_ptag/cfg" ----
 * The OLED brightness and the profile names are small and change rarely, so they share one
 * fixed-size record with a version byte. The settings subsystem (NVS) appends records to its
 * flash sectors and erases the oldest sector only when it needs room: writing is spread over the
 * whole settings partition. What matters is how often we write, hence the 60 s debounce (the
 * same CONFIG_ZMK_SETTINGS_SAVE_DEBOUNCE ZMK uses). Names are written at once: Enter is rare. */
static bool cfg_save_now_pending;

static void cfg_save_work_cb(struct k_work *work) {
    struct ptag_cfg cfg;
    k_mutex_lock(&ptag_lock, K_FOREVER);
    cfg_save_now_pending = false;
    ptag_cfg_encode(&cfg_ram, &cfg);
    k_mutex_unlock(&ptag_lock);
    int rc = settings_save_one("rightb_ptag/cfg", &cfg, sizeof(cfg));
    if (rc < 0) {
        LOG_ERR("ptag: failed to save settings (%d)", rc);
    }
}
static K_WORK_DELAYABLE_DEFINE(cfg_save_work, cfg_save_work_cb);

/* now: write at once (a name was entered); otherwise wait until nothing changed for 60 s. */
static void cfg_request_save(bool now) {
    if (now) {
        cfg_save_now_pending = true;
        k_work_reschedule(&cfg_save_work, K_NO_WAIT);
    } else if (!cfg_save_now_pending) {
        k_work_reschedule(&cfg_save_work, K_MSEC(CONFIG_ZMK_SETTINGS_SAVE_DEBOUNCE));
    }
}

/* ---- Adjust mode: hue / saturation / brightness of the RGB LEDs, the OLED brightness, and (with
 * zmk-rgb-matrix) the effect and its speed ---- */

#define ADJ_TIMEOUT_MS 3000
#define ADJ_STEP_COARSE_RGB 10
#define ADJ_STEP_COARSE_HUE 15

static int adj_item = -1; /* -1: not in the adjust mode */
static int adj_layer = -1;
static bool adj_coarse_held;

static void adj_leave(void) {
    k_mutex_lock(&ptag_lock, K_FOREVER);
    adj_item = -1;
    adj_coarse_held = false;
    int layer = adj_layer;
    k_mutex_unlock(&ptag_lock);
    if (layer >= 0) {
        zmk_keymap_layer_deactivate(layer, false);
    }
#if IS_ENABLED(CONFIG_RIGHTB_PTAG_DISPLAY)
    ptag_adjust_notify();
#endif
}
static void adj_timeout_cb(struct k_work *work) {
    adj_leave();
}
static K_WORK_DELAYABLE_DEFINE(adj_timeout_work, adj_timeout_cb);

static int adj_value(int item) {
#if IS_ENABLED(CONFIG_ZMK_RGB_UNDERGLOW)
    switch (item) {
    case PTAG_ADJ_HUE:
        return zmk_rgb_underglow_calc_hue(0).h;
    case PTAG_ADJ_SAT:
        return zmk_rgb_underglow_calc_sat(0).s;
    case PTAG_ADJ_BRT:
        return zmk_rgb_underglow_calc_brt(0).b;
    default:
        break;
    }
#elif IS_ENABLED(CONFIG_KEYPAW_RGB_MATRIX)
    if (item == PTAG_ADJ_HUE || item == PTAG_ADJ_SAT || item == PTAG_ADJ_BRT ||
        item == PTAG_ADJ_SPEED) {
        return ptag_matrix_value(item);
    }
#endif
    return oled_contrast;
}

/* ---- Power off / bootloader: hold the key for 3 s (progress on the adjust screen) ----
 * Power off turns OLED and RGB off. The bootloader turns RGB off but leaves the message on the
 * OLED, which stays powered while the bootloader waits for the UF2 file. */

#define POWER_HOLD_MS 3000
#define POWER_TICK_MS 33
#define POWER_BYE_MS 700

enum { PO_IDLE, PO_HOLDING, PO_DONE };
static int po_state = PO_IDLE;
static int po_item = PTAG_ADJ_POWER; /* or PTAG_ADJ_BOOT */
static int64_t po_start;

static void po_notify(void) {
#if IS_ENABLED(CONFIG_RIGHTB_PTAG_DISPLAY)
    ptag_adjust_notify();
#endif
}

static void po_off_cb(struct k_work *work) {
    /* Do not lose what is still waiting for the 60 s debounce. */
    if (k_work_delayable_is_pending(&cfg_save_work)) {
        k_work_cancel_delayable(&cfg_save_work);
        cfg_save_work_cb(NULL);
    }
#if IS_ENABLED(CONFIG_KEYPAW_RGB_MATRIX)
    ptag_matrix_save_now();
#endif
#if IS_ENABLED(CONFIG_ZMK_RGB_UNDERGLOW)
    zmk_rgb_underglow_off();
#endif
#if IS_ENABLED(CONFIG_KEYPAW_RGB_MATRIX)
    zmk_rgb_matrix_set_inhibited(true); /* blank the strip, keep the saved on/off state */
#endif
    if (po_item == PTAG_ADJ_BOOT) {
        k_msleep(100); /* let the LED strip be cleared: it keeps its colours over the reset */
        struct zmk_behavior_binding binding = {
            .behavior_dev = DEVICE_DT_NAME(DT_NODELABEL(bootloader))};
        struct zmk_behavior_binding_event event = {.position = INT32_MAX,
                                                   .timestamp = k_uptime_get()};
        zmk_behavior_invoke_binding(&binding, event, true); /* does not return */
        return;
    }
#if IS_ENABLED(CONFIG_RIGHTB_PTAG_DISPLAY)
    ptag_display_blank();
#endif
    zmk_pm_soft_off(); /* waits 100 ms first: the LED strip is cleared by then */
}
static K_WORK_DELAYABLE_DEFINE(po_off_work, po_off_cb);

static void po_tick_cb(struct k_work *work);
static K_WORK_DELAYABLE_DEFINE(po_tick_work, po_tick_cb);

static void po_tick_cb(struct k_work *work) {
    k_mutex_lock(&ptag_lock, K_FOREVER);
    if (po_state != PO_HOLDING) {
        k_mutex_unlock(&ptag_lock);
        return;
    }
    bool done = k_uptime_get() - po_start >= POWER_HOLD_MS;
    if (done) {
        po_state = PO_DONE;
    }
    k_mutex_unlock(&ptag_lock);
    po_notify();
    if (done) {
        k_work_schedule(&po_off_work, K_MSEC(POWER_BYE_MS));
    } else {
        k_work_reschedule(&po_tick_work, K_MSEC(POWER_TICK_MS));
    }
}

static void po_press(int item) {
    k_mutex_lock(&ptag_lock, K_FOREVER);
    if (po_state == PO_IDLE) {
        po_item = item;
        po_state = PO_HOLDING;
        po_start = k_uptime_get();
        k_work_reschedule(&po_tick_work, K_NO_WAIT);
    }
    k_mutex_unlock(&ptag_lock);
}

static void po_release(int item) {
    k_mutex_lock(&ptag_lock, K_FOREVER);
    bool cancel = po_state == PO_HOLDING && po_item == item;
    if (cancel) {
        po_state = PO_IDLE;
    }
    k_mutex_unlock(&ptag_lock);
    if (cancel) {
        k_work_cancel_delayable(&po_tick_work);
        po_notify();
    }
}

void ptag_adjust_snapshot(struct ptag_adjust_view *view) {
    k_mutex_lock(&ptag_lock, K_FOREVER);
    view->power_done = po_state == PO_DONE;
    view->name[0] = 0;
    if (po_state != PO_IDLE) {
        view->active = true;
        view->item = po_item;
        view->max = ptag_adj_max(po_item);
        view->value = po_state == PO_DONE
                          ? view->max
                          : MIN(view->max, (int)((k_uptime_get() - po_start) * view->max /
                                                 POWER_HOLD_MS));
        k_mutex_unlock(&ptag_lock);
        return;
    }
    view->active = adj_item >= 0;
    view->item = adj_item >= 0 ? adj_item : 0;
    k_mutex_unlock(&ptag_lock);
#if IS_ENABLED(CONFIG_KEYPAW_RGB_MATRIX)
    if (view->active && view->item == PTAG_ADJ_EFFECT) {
        ptag_matrix_effect_info(&view->value, &view->max, view->name, sizeof(view->name));
        return;
    }
#endif
    view->max = ptag_adj_max(view->item);
    view->value = adj_value(view->item);
#if IS_ENABLED(CONFIG_KEYPAW_RGB_MATRIX)
    if (view->active && view->item == PTAG_ADJ_SPEED) {
        int index, count;
        ptag_matrix_effect_info(&index, &count, view->name, sizeof(view->name));
    }
#endif
}

static void adj_enter(int item, int layer) {
    k_mutex_lock(&ptag_lock, K_FOREVER);
    bool was_off = adj_item < 0;
    adj_item = item;
    adj_layer = layer;
    k_mutex_unlock(&ptag_lock);
    if (was_off) {
        zmk_keymap_layer_activate(layer, false);
    }
    k_work_reschedule(&adj_timeout_work, K_MSEC(ADJ_TIMEOUT_MS));
#if IS_ENABLED(CONFIG_RIGHTB_PTAG_DISPLAY)
    ptag_adjust_notify();
#endif
}

/* dir: -1 or +1. */
static void adj_step(int dir, bool coarse) {
    k_mutex_lock(&ptag_lock, K_FOREVER);
    int item = adj_item;
    k_mutex_unlock(&ptag_lock);
    if (item < 0) {
        return;
    }
    switch (item) {
#if IS_ENABLED(CONFIG_ZMK_RGB_UNDERGLOW)
    case PTAG_ADJ_HUE:
        zmk_rgb_underglow_change_hue(dir * (coarse ? ADJ_STEP_COARSE_HUE : 1));
        break;
    case PTAG_ADJ_SAT:
        zmk_rgb_underglow_change_sat(dir * (coarse ? ADJ_STEP_COARSE_RGB : 1));
        break;
    case PTAG_ADJ_BRT:
        zmk_rgb_underglow_change_brt(dir * (coarse ? ADJ_STEP_COARSE_RGB : 1));
        break;
#elif IS_ENABLED(CONFIG_KEYPAW_RGB_MATRIX)
    case PTAG_ADJ_HUE:
        ptag_matrix_change(item, dir * (coarse ? ADJ_STEP_COARSE_HUE : 1));
        break;
    case PTAG_ADJ_SAT:
    case PTAG_ADJ_BRT:
    case PTAG_ADJ_SPEED:
        ptag_matrix_change(item, dir * (coarse ? ADJ_STEP_COARSE_RGB : 1));
        break;
    case PTAG_ADJ_EFFECT:
        ptag_matrix_effect_step(dir); /* one at a time, also with the coarse keys */
        break;
#endif
    case PTAG_ADJ_OLED: {
        oled_contrast = ptag_oled_step(oled_contrast, dir, coarse);
        cfg_request_save(false);
#if IS_ENABLED(CONFIG_RIGHTB_PTAG_DISPLAY)
        ptag_apply_contrast(oled_contrast);
#endif
        break;
    }
    default:
        break;
    }
    k_work_reschedule(&adj_timeout_work, K_MSEC(ADJ_TIMEOUT_MS));
#if IS_ENABLED(CONFIG_RIGHTB_PTAG_DISPLAY)
    ptag_adjust_notify();
#endif
}

/* Old format (before the single record): "0".."7" = a name each, "oled" = 1 byte, "bri" = the
 * old 8-step level. They are read once, copied into the new record and deleted. */
static struct ptag_legacy legacy;
static bool cfg_loaded;

static int ptag_settings_set(const char *name, size_t len, settings_read_cb read_cb,
                             void *cb_arg) {
    if (strcmp(name, "cfg") == 0) {
        uint8_t raw[sizeof(struct ptag_cfg)];
        if (len != sizeof(raw)) {
            LOG_WRN("ptag: settings record has size %d, expected %d: ignored", (int)len,
                    (int)sizeof(raw));
            return 0;
        }
        int rc = read_cb(cb_arg, raw, sizeof(raw));
        if (rc < 0) {
            return rc;
        }
        k_mutex_lock(&ptag_lock, K_FOREVER);
        enum ptag_cfg_result res = ptag_cfg_decode(raw, sizeof(raw), &cfg_ram);
        k_mutex_unlock(&ptag_lock);
        if (res == PTAG_CFG_OK) {
            cfg_loaded = true;
        } else {
            LOG_WRN("ptag: settings record not usable (%d): ignored", res);
        }
        return 0;
    }
#if IS_ENABLED(CONFIG_KEYPAW_RGB_MATRIX)
    if (strcmp(name, "fx") == 0) {
        return ptag_matrix_load_effects(len, read_cb, cb_arg);
    }
#endif
    if (strcmp(name, "oled") == 0) {
        legacy.seen = true;
        if (read_cb(cb_arg, &legacy.oled, MIN(len, sizeof(legacy.oled))) >= 0) {
            legacy.oled_seen = true;
        }
        return 0;
    }
    if (strcmp(name, "bri") == 0) {
        legacy.seen = true; /* the old 8-step level is not worth converting */
        return 0;
    }
    int idx = ptag_legacy_name_index(name);
    if (idx >= 0) {
        char tmp[PTAG_NAME_LEN + 1] = {0};
        int rc = read_cb(cb_arg, tmp, MIN(len, (size_t)PTAG_NAME_LEN));
        if (rc < 0) {
            return rc;
        }
        ptag_legacy_set_name(&legacy, idx, tmp, sizeof(tmp));
        return 0;
    }
    return -ENOENT;
}

/* Settings are writable only after they are all loaded: migrate a little after boot. */
static void migrate_work_cb(struct k_work *work) {
    cfg_save_work_cb(NULL);
    char key[24];
    for (int i = 0; i < PTAG_MAX_PROFILES; i++) {
        snprintf(key, sizeof(key), "rightb_ptag/%d", i);
        settings_delete(key);
    }
    settings_delete("rightb_ptag/oled");
    settings_delete("rightb_ptag/bri");
    LOG_INF("ptag: settings moved to rightb_ptag/cfg");
}
static K_WORK_DELAYABLE_DEFINE(migrate_work, migrate_work_cb);

static int ptag_settings_commit(void) {
    if (!legacy.seen) {
        return 0;
    }
    if (!cfg_loaded) {
        k_mutex_lock(&ptag_lock, K_FOREVER);
        ptag_legacy_apply(&legacy, &cfg_ram);
        k_mutex_unlock(&ptag_lock);
    }
    k_work_schedule(&migrate_work, K_SECONDS(5));
    return 0;
}

SETTINGS_STATIC_HANDLER_DEFINE(rightb_ptag, "rightb_ptag", NULL, ptag_settings_set,
                               ptag_settings_commit, NULL);

static void finish_edit(const struct ptag_config *cfg, bool save) {
    k_mutex_lock(&ptag_lock, K_FOREVER);
    if (save) {
        /* Trim trailing spaces. */
        ptag_name_trim(edit_buf);
        memcpy(names[edit_profile], edit_buf, sizeof(edit_buf));
        cfg_request_save(true);
    }
    editing = false;
    shift_held = false;
    k_mutex_unlock(&ptag_lock);
    zmk_keymap_layer_to(0, false);
#if IS_ENABLED(CONFIG_RIGHTB_PTAG_DISPLAY)
    ptag_notify();
#endif
}

static int ptk_pressed(struct zmk_behavior_binding *binding,
                       struct zmk_behavior_binding_event event) {
    const struct ptag_config *cfg = zmk_behavior_get_binding(binding->behavior_dev)->config;
    uint32_t param = binding->param1;

    if (param == PTAG_CMD_EDIT) {
        k_mutex_lock(&ptag_lock, K_FOREVER);
        edit_profile = active_profile();
        memcpy(edit_buf, names[edit_profile], sizeof(edit_buf));
        editing = true;
        shift_held = false;
        k_mutex_unlock(&ptag_lock);
        zmk_keymap_layer_to(cfg->edit_layer, false);
#if IS_ENABLED(CONFIG_RIGHTB_PTAG_DISPLAY)
        ptag_notify();
#endif
        return ZMK_BEHAVIOR_OPAQUE;
    }

    switch (param) {
    case PTAG_CMD_ADJ_HUE:
        adj_enter(PTAG_ADJ_HUE, cfg->adjust_layer);
        return ZMK_BEHAVIOR_OPAQUE;
    case PTAG_CMD_ADJ_SAT:
        adj_enter(PTAG_ADJ_SAT, cfg->adjust_layer);
        return ZMK_BEHAVIOR_OPAQUE;
    case PTAG_CMD_ADJ_BRT:
        adj_enter(PTAG_ADJ_BRT, cfg->adjust_layer);
        return ZMK_BEHAVIOR_OPAQUE;
    case PTAG_CMD_ADJ_OLED:
        adj_enter(PTAG_ADJ_OLED, cfg->adjust_layer);
        return ZMK_BEHAVIOR_OPAQUE;
    case PTAG_CMD_ADJ_EFFECT:
        adj_enter(PTAG_ADJ_EFFECT, cfg->adjust_layer);
        adj_step(1, false);
        return ZMK_BEHAVIOR_OPAQUE;
    case PTAG_CMD_ADJ_SPEED:
        adj_enter(PTAG_ADJ_SPEED, cfg->adjust_layer);
        return ZMK_BEHAVIOR_OPAQUE;
    case PTAG_CMD_ADJ_DEC:
        adj_step(-1, false);
        return ZMK_BEHAVIOR_OPAQUE;
    case PTAG_CMD_ADJ_INC:
        adj_step(1, false);
        return ZMK_BEHAVIOR_OPAQUE;
    case PTAG_CMD_ADJ_COARSE_DEC:
        adj_step(-1, true);
        return ZMK_BEHAVIOR_OPAQUE;
    case PTAG_CMD_ADJ_COARSE_INC:
        adj_step(1, true);
        return ZMK_BEHAVIOR_OPAQUE;
    case PTAG_CMD_ADJ_ROT_DEC:
    case PTAG_CMD_ADJ_ROT_INC:
        adj_step(param == PTAG_CMD_ADJ_ROT_INC ? 1 : -1, adj_coarse_held);
        return ZMK_BEHAVIOR_OPAQUE;
    case PTAG_CMD_ADJ_COARSE_HOLD:
        adj_coarse_held = true;
        k_work_reschedule(&adj_timeout_work, K_MSEC(ADJ_TIMEOUT_MS));
        return ZMK_BEHAVIOR_OPAQUE;
    case PTAG_CMD_BRT_ROT_DEC:
    case PTAG_CMD_BRT_ROT_INC:
        adj_enter(PTAG_ADJ_BRT, cfg->adjust_layer);
        adj_step(param == PTAG_CMD_BRT_ROT_INC ? 1 : -1, false);
        return ZMK_BEHAVIOR_OPAQUE;
    case PTAG_CMD_ADJ_EXIT:
        k_work_cancel_delayable(&adj_timeout_work);
        adj_leave();
        return ZMK_BEHAVIOR_OPAQUE;
    case PTAG_CMD_POWER_OFF:
        po_press(PTAG_ADJ_POWER);
        return ZMK_BEHAVIOR_OPAQUE;
    case PTAG_CMD_BOOTLOADER:
        po_press(PTAG_ADJ_BOOT);
        return ZMK_BEHAVIOR_OPAQUE;
    case PTAG_CMD_OUT_BLE:
        zmk_endpoint_set_preferred_transport(ZMK_TRANSPORT_BLE);
#if IS_ENABLED(CONFIG_RIGHTB_PTAG_DISPLAY)
        if (!zmk_ble_active_profile_is_connected()) {
            ptag_notice_show("not connected!");
        }
#endif
        return ZMK_BEHAVIOR_OPAQUE;
    default:
        break;
    }

    if (!editing) {
        return ZMK_BEHAVIOR_OPAQUE;
    }

    uint16_t id = param & 0xFFFF;
    if (id == HID_LSHIFT || id == HID_RSHIFT) {
        shift_held = true;
        return ZMK_BEHAVIOR_OPAQUE;
    }
    if (id == HID_ENTER) {
        finish_edit(cfg, true);
        return ZMK_BEHAVIOR_OPAQUE;
    }
    if (id == HID_ESC) {
        finish_edit(cfg, false);
        return ZMK_BEHAVIOR_OPAQUE;
    }
    if (id == HID_LEFT || id == HID_RIGHT) {
        /* Choose which profile gets the name (the connection is not switched). */
        const int count = MIN(ZMK_BLE_PROFILE_COUNT, PTAG_MAX_PROFILES);
        k_mutex_lock(&ptag_lock, K_FOREVER);
        edit_profile = (edit_profile + (id == HID_RIGHT ? 1 : count - 1)) % count;
        memcpy(edit_buf, names[edit_profile], sizeof(edit_buf));
        k_mutex_unlock(&ptag_lock);
#if IS_ENABLED(CONFIG_RIGHTB_PTAG_DISPLAY)
        ptag_notify();
#endif
        return ZMK_BEHAVIOR_OPAQUE;
    }

    k_mutex_lock(&ptag_lock, K_FOREVER);
    ptag_name_key(edit_buf, id, shift_held);
    k_mutex_unlock(&ptag_lock);
#if IS_ENABLED(CONFIG_RIGHTB_PTAG_DISPLAY)
    ptag_notify();
#endif
    return ZMK_BEHAVIOR_OPAQUE;
}

static int ptk_released(struct zmk_behavior_binding *binding,
                        struct zmk_behavior_binding_event event) {
    if (binding->param1 == PTAG_CMD_POWER_OFF || binding->param1 == PTAG_CMD_BOOTLOADER) {
        po_release(binding->param1 == PTAG_CMD_BOOTLOADER ? PTAG_ADJ_BOOT : PTAG_ADJ_POWER);
        return ZMK_BEHAVIOR_OPAQUE;
    }
    if (binding->param1 == PTAG_CMD_ADJ_COARSE_HOLD) {
        adj_coarse_held = false;
        return ZMK_BEHAVIOR_OPAQUE;
    }
    uint16_t id = binding->param1 & 0xFFFF;
    if (binding->param1 != PTAG_CMD_EDIT && (id == HID_LSHIFT || id == HID_RSHIFT)) {
        shift_held = false;
    }
    return ZMK_BEHAVIOR_OPAQUE;
}

static const struct behavior_driver_api ptk_driver_api = {
    .binding_pressed = ptk_pressed,
    .binding_released = ptk_released,
};

#define PTK_INST(n)                                                                                \
    static const struct ptag_config ptag_config_##n = {                                            \
        .edit_layer = DT_INST_PROP(n, edit_layer),                                                 \
        .adjust_layer = DT_INST_PROP(n, adjust_layer),                                             \
    };                                                                                             \
    BEHAVIOR_DT_INST_DEFINE(n, NULL, NULL, NULL, &ptag_config_##n, POST_KERNEL,                    \
                            CONFIG_KERNEL_INIT_PRIORITY_DEFAULT, &ptk_driver_api);

DT_INST_FOREACH_STATUS_OKAY(PTK_INST)

#endif /* DT_HAS_COMPAT_STATUS_OKAY(DT_DRV_COMPAT) */
