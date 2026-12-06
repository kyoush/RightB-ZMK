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
#if IS_ENABLED(CONFIG_ZMK_RGB_UNDERGLOW)
#include <zmk/rgb_underglow.h>
#endif

#include <ptag.h>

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
static char names[PTAG_MAX_PROFILES][PTAG_NAME_LEN + 1];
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
#define CONTRAST_DEFAULT 0x70
static uint8_t oled_contrast = CONTRAST_DEFAULT;

uint8_t ptag_contrast(void) {
    return oled_contrast;
}

/* ---- Saved settings: one record, "rightb_ptag/cfg" ----
 * The OLED brightness and the profile names are small and change rarely, so they share one
 * fixed-size record with a version byte. The settings subsystem (NVS) appends records to its
 * flash sectors and erases the oldest sector only when it needs room: writing is spread over the
 * whole settings partition. What matters is how often we write, hence the 60 s debounce (the
 * same CONFIG_ZMK_SETTINGS_SAVE_DEBOUNCE ZMK uses). Names are written at once: Enter is rare. */
#define CFG_VERSION 1
struct ptag_cfg {
    uint8_t version;
    uint8_t oled;
    char names[PTAG_MAX_PROFILES][PTAG_NAME_LEN + 1];
} __packed;

static bool cfg_save_now_pending;

static void cfg_save_work_cb(struct k_work *work) {
    struct ptag_cfg cfg = {.version = CFG_VERSION};
    k_mutex_lock(&ptag_lock, K_FOREVER);
    cfg_save_now_pending = false;
    cfg.oled = oled_contrast;
    memcpy(cfg.names, names, sizeof(cfg.names));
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

/* ---- Adjust mode: hue / saturation / brightness of the RGB LEDs and the OLED brightness ---- */

#define ADJ_TIMEOUT_MS 3000
#define ADJ_STEP_COARSE_RGB 10
#define ADJ_STEP_COARSE_HUE 15
#define ADJ_STEP_COARSE_OLED 16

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

static int adj_max(int item) {
    switch (item) {
    case PTAG_ADJ_HUE:
        return 359;
    case PTAG_ADJ_SAT:
    case PTAG_ADJ_BRT:
        return 100;
    default:
        return 255;
    }
}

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
#endif
    return oled_contrast;
}

void ptag_adjust_snapshot(struct ptag_adjust_view *view) {
    k_mutex_lock(&ptag_lock, K_FOREVER);
    view->active = adj_item >= 0;
    view->item = adj_item >= 0 ? adj_item : 0;
    k_mutex_unlock(&ptag_lock);
    view->max = adj_max(view->item);
    view->value = adj_value(view->item);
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
#endif
    case PTAG_ADJ_OLED: {
        int next = (int)oled_contrast + dir * (coarse ? ADJ_STEP_COARSE_OLED : 1);
        oled_contrast = CLAMP(next, 0, 255);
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
static char legacy_names[PTAG_MAX_PROFILES][PTAG_NAME_LEN + 1];
static bool legacy_name_seen[PTAG_MAX_PROFILES];
static uint8_t legacy_oled;
static bool legacy_oled_seen;
static bool legacy_seen;
static bool cfg_loaded;

static int ptag_settings_set(const char *name, size_t len, settings_read_cb read_cb,
                             void *cb_arg) {
    if (strcmp(name, "cfg") == 0) {
        struct ptag_cfg cfg;
        if (len != sizeof(cfg)) {
            LOG_WRN("ptag: settings record has size %d, expected %d: ignored", (int)len,
                    (int)sizeof(cfg));
            return 0;
        }
        int rc = read_cb(cb_arg, &cfg, sizeof(cfg));
        if (rc < 0) {
            return rc;
        }
        if (cfg.version != CFG_VERSION) {
            LOG_WRN("ptag: settings record version %d, expected %d: ignored", cfg.version,
                    CFG_VERSION);
            return 0;
        }
        k_mutex_lock(&ptag_lock, K_FOREVER);
        oled_contrast = cfg.oled;
        memcpy(names, cfg.names, sizeof(names));
        for (int i = 0; i < PTAG_MAX_PROFILES; i++) {
            names[i][PTAG_NAME_LEN] = '\0';
        }
        k_mutex_unlock(&ptag_lock);
        cfg_loaded = true;
        return 0;
    }
    if (strcmp(name, "oled") == 0) {
        legacy_seen = true;
        if (read_cb(cb_arg, &legacy_oled, MIN(len, sizeof(legacy_oled))) >= 0) {
            legacy_oled_seen = true;
        }
        return 0;
    }
    if (strcmp(name, "bri") == 0) {
        legacy_seen = true; /* the old 8-step level is not worth converting */
        return 0;
    }
    if (name[0] >= '0' && name[0] < '0' + PTAG_MAX_PROFILES && name[1] == '\0') {
        int idx = name[0] - '0';
        legacy_seen = true;
        char tmp[PTAG_NAME_LEN + 1] = {0};
        int rc = read_cb(cb_arg, tmp, MIN(len, (size_t)PTAG_NAME_LEN));
        if (rc < 0) {
            return rc;
        }
        memcpy(legacy_names[idx], tmp, sizeof(tmp));
        legacy_name_seen[idx] = true;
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
    if (!legacy_seen) {
        return 0;
    }
    if (!cfg_loaded) {
        k_mutex_lock(&ptag_lock, K_FOREVER);
        for (int i = 0; i < PTAG_MAX_PROFILES; i++) {
            if (legacy_name_seen[i]) {
                memcpy(names[i], legacy_names[i], sizeof(names[i]));
            }
        }
        if (legacy_oled_seen) {
            oled_contrast = legacy_oled;
        }
        k_mutex_unlock(&ptag_lock);
    }
    k_work_schedule(&migrate_work, K_SECONDS(5));
    return 0;
}

SETTINGS_STATIC_HANDLER_DEFINE(rightb_ptag, "rightb_ptag", NULL, ptag_settings_set,
                               ptag_settings_commit, NULL);

static char hid_to_char(uint16_t id, bool shift) {
    if (id >= 0x04 && id <= 0x1D) {
        return (shift ? 'A' : 'a') + (id - 0x04);
    }
    if (id >= 0x1E && id <= 0x26) {
        return '1' + (id - 0x1E);
    }
    switch (id) {
    case 0x27:
        return '0';
    case 0x2C:
        return ' ';
    case 0x2D:
        return shift ? '_' : '-';
    case 0x37:
        return '.';
    default:
        return 0;
    }
}

static void finish_edit(const struct ptag_config *cfg, bool save) {
    k_mutex_lock(&ptag_lock, K_FOREVER);
    if (save) {
        /* Trim trailing spaces. */
        size_t n = strlen(edit_buf);
        while (n > 0 && edit_buf[n - 1] == ' ') {
            edit_buf[--n] = '\0';
        }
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
    case PTAG_CMD_OUT_BLE:
        zmk_endpoint_set_preferred_transport(ZMK_TRANSPORT_BLE);
#if IS_ENABLED(CONFIG_RIGHTB_PTAG_DISPLAY)
        if (!zmk_ble_active_profile_is_connected()) {
            ptag_notice_show("not connected!");
        }
#endif
        return ZMK_BEHAVIOR_OPAQUE;
    case PTAG_CMD_BOUNDARY:
#if IS_ENABLED(CONFIG_RIGHTB_PTAG_DISPLAY)
        ptag_boundary_show();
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
    size_t n = strlen(edit_buf);
    if (id == HID_BSPC) {
        if (n > 0) {
            edit_buf[n - 1] = '\0';
        }
    } else {
        char c = hid_to_char(id, shift_held);
        if (c != 0 && n < PTAG_NAME_LEN) {
            edit_buf[n] = c;
            edit_buf[n + 1] = '\0';
        }
    }
    k_mutex_unlock(&ptag_lock);
#if IS_ENABLED(CONFIG_RIGHTB_PTAG_DISPLAY)
    ptag_notify();
#endif
    return ZMK_BEHAVIOR_OPAQUE;
}

static int ptk_released(struct zmk_behavior_binding *binding,
                        struct zmk_behavior_binding_event event) {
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
