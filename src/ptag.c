/*
 * Name tags for Bluetooth profiles, typed on the keyboard itself.
 *
 * Fn1 + Q (&ptk PTAG_EDIT) switches to the "Name" layer. On that layer every key is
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

/* OLED brightness: 8 steps of the SSD1306 contrast register, changed with Fn1 + Left/Right. */
static const uint8_t contrast_levels[] = {0x08, 0x18, 0x30, 0x50, 0x70, 0x98, 0xC8, 0xFF};
#define CONTRAST_LEVEL_COUNT ARRAY_SIZE(contrast_levels)
#define CONTRAST_LEVEL_DEFAULT 4
static uint8_t contrast_level = CONTRAST_LEVEL_DEFAULT;

uint8_t ptag_contrast(void) {
    return contrast_levels[contrast_level];
}

int ptag_brightness_step(int *total) {
    *total = CONTRAST_LEVEL_COUNT;
    return contrast_level + 1;
}

/* Writing flash on every key press would wear it out: save once, after the last change,
 * with the same debounce ZMK uses for its other settings (CONFIG_ZMK_SETTINGS_SAVE_DEBOUNCE). */
static void save_contrast_work_cb(struct k_work *work) {
    uint8_t level = contrast_level;
    int rc = settings_save_one("rightb_ptag/bri", &level, sizeof(level));
    if (rc < 0) {
        LOG_ERR("ptag: failed to save brightness (%d)", rc);
    }
}
static K_WORK_DELAYABLE_DEFINE(save_contrast_work, save_contrast_work_cb);

static void change_contrast(int delta) {
    int next = (int)contrast_level + delta;
    if (next < 0 || next >= (int)CONTRAST_LEVEL_COUNT) {
        return;
    }
    contrast_level = next;
    k_work_reschedule(&save_contrast_work, K_MSEC(CONFIG_ZMK_SETTINGS_SAVE_DEBOUNCE));
#if IS_ENABLED(CONFIG_RIGHTB_PTAG_DISPLAY)
    ptag_apply_contrast(ptag_contrast());
#endif
}

static int ptag_settings_set(const char *name, size_t len, settings_read_cb read_cb,
                             void *cb_arg) {
    if (strcmp(name, "bri") == 0) {
        uint8_t level = 0;
        int rc = read_cb(cb_arg, &level, MIN(len, sizeof(level)));
        if (rc < 0) {
            return rc;
        }
        if (level < CONTRAST_LEVEL_COUNT) {
            contrast_level = level;
        }
        return 0;
    }
    if (name[0] < '0' || name[0] >= '0' + PTAG_MAX_PROFILES || name[1] != '\0') {
        return -ENOENT;
    }
    int idx = name[0] - '0';
    char tmp[PTAG_NAME_LEN + 1] = {0};
    size_t n = MIN(len, (size_t)PTAG_NAME_LEN);
    int rc = read_cb(cb_arg, tmp, n);
    if (rc < 0) {
        return rc;
    }
    k_mutex_lock(&ptag_lock, K_FOREVER);
    memcpy(names[idx], tmp, sizeof(tmp));
    k_mutex_unlock(&ptag_lock);
    return 0;
}

SETTINGS_STATIC_HANDLER_DEFINE(rightb_ptag, "rightb_ptag", NULL, ptag_settings_set, NULL, NULL);

static void save_name(int idx) {
    char key[24];
    snprintf(key, sizeof(key), "rightb_ptag/%d", idx);
    int rc = settings_save_one(key, names[idx], strlen(names[idx]) + 1);
    if (rc < 0) {
        LOG_ERR("ptag: failed to save name %d (%d)", idx, rc);
    }
}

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
        save_name(edit_profile);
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

    if (param == PTAG_CMD_OLED_DOWN || param == PTAG_CMD_OLED_UP) {
        change_contrast(param == PTAG_CMD_OLED_UP ? 1 : -1);
        return ZMK_BEHAVIOR_OPAQUE;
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
    };                                                                                             \
    BEHAVIOR_DT_INST_DEFINE(n, NULL, NULL, NULL, &ptag_config_##n, POST_KERNEL,                    \
                            CONFIG_KERNEL_INIT_PRIORITY_DEFAULT, &ptk_driver_api);

DT_INST_FOREACH_STATUS_OKAY(PTK_INST)

#endif /* DT_HAS_COMPAT_STATUS_OKAY(DT_DRV_COMPAT) */
