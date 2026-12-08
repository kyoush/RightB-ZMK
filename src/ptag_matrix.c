/*
 * Adjust mode with zmk-rgb-matrix (rightb_matrix shield): read and change the brightness of the
 * matrix, the hue / saturation / speed of the selected effect, and which effect is selected.
 *
 * Changes go through the module's own behaviors (&rgb_matrix, &zone), so it repaints and saves as
 * with a key press. The module saves on/off, brightness and the selected effect, but not hue,
 * saturation and speed: those are saved here ("rightb_ptag/fx"), with the same 60 s debounce.
 * ptag_matrix_save_now() writes both without waiting (used before power off).
 */

#include <string.h>

#include <zephyr/device.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/settings/settings.h>
#include <zephyr/sys/util.h>

#include <zmk/behavior.h>
#include <zmk/rgb_selector.h>
#include <dt-bindings/keypaw/rgb_matrix.h>

#include <ptag.h>

/* The brightness has no public getter and the module no "save now": use its internal headers
 * (the module is pinned to a commit in config/west.yml). */
#include <rgb_matrix_internal.h>
#include <rgb_persist_internal.h>

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

#define ZONE_NODE DT_NODELABEL(zone)

/* The effects of the zone, in the order of rightb_matrix.overlay. */
static const struct device *const effects[] = {
    DT_FOREACH_CHILD_STATUS_OKAY_SEP(ZONE_NODE, DEVICE_DT_GET, (, ))};

/* Effects that ignore the period (duration) have no speed to adjust. */
#define HAS_SPEED(node)                                                                            \
    (!DT_NODE_HAS_COMPAT(node, keypaw_rgb_matrix_solid) &&                                         \
     !DT_NODE_HAS_COMPAT(node, keypaw_rgb_matrix_heatmap))
static const bool has_speed[] = {DT_FOREACH_CHILD_STATUS_OKAY_SEP(ZONE_NODE, HAS_SPEED, (, ))};

/* Speed 1-100 <-> period 10000-100 ms. */
#define SPEED_MAX 100
#define SPEED_MS 100
BUILD_ASSERT(CONFIG_KEYPAW_RGB_MATRIX_DURATION_MIN_MS == SPEED_MS &&
             CONFIG_KEYPAW_RGB_MATRIX_DURATION_MAX_MS == SPEED_MAX * SPEED_MS);

/* One entry per effect. def_*: the value in the overlay when saved; if it was edited since, the
 * saved value is dropped and the new one wins. */
struct fx_saved {
    uint16_t h, def_h;
    uint16_t period, def_period;
    uint8_t s, def_s;
};

static void effects_save_work_cb(struct k_work *work) {
    struct fx_saved rec[ARRAY_SIZE(effects)] = {0};
    kp_rgb_matrix_lock();
    for (int i = 0; i < ARRAY_SIZE(effects); i++) {
        const struct kp_rgb_effect_common_data *def = &kp_rgb_effect_cfg(effects[i])->defaults;
        const struct kp_rgb_effect_common_data *cur = kp_rgb_effect_data(effects[i]);
        rec[i] = (struct fx_saved){.h = cur->color.h,
                                   .def_h = def->color.h,
                                   .period = cur->duration_ms,
                                   .def_period = def->duration_ms,
                                   .s = cur->color.s,
                                   .def_s = def->color.s};
    }
    kp_rgb_matrix_unlock();
    int rc = settings_save_one("rightb_ptag/fx", rec, sizeof(rec));
    if (rc < 0) {
        LOG_ERR("ptag: failed to save the effect settings (%d)", rc);
    }
}
static K_WORK_DELAYABLE_DEFINE(effects_save_work, effects_save_work_cb);

static void effects_request_save(void) {
    k_work_reschedule(&effects_save_work, K_MSEC(CONFIG_ZMK_SETTINGS_SAVE_DEBOUNCE));
}

int ptag_matrix_load_effects(size_t len, settings_read_cb read_cb, void *cb_arg) {
    struct fx_saved rec[ARRAY_SIZE(effects)];
    if (len != sizeof(rec)) {
        return 0; /* the number of effects changed: keep the overlay values */
    }
    int rc = read_cb(cb_arg, rec, sizeof(rec));
    if (rc < 0) {
        return rc;
    }
    kp_rgb_matrix_lock();
    for (int i = 0; i < ARRAY_SIZE(effects); i++) {
        const struct kp_rgb_effect_common_data *def = &kp_rgb_effect_cfg(effects[i])->defaults;
        struct kp_rgb_effect_common_data *cur = kp_rgb_effect_data(effects[i]);
        if (rec[i].def_h == def->color.h && rec[i].def_s == def->color.s &&
            rec[i].h < KP_RGB_HUE_MAX && rec[i].s <= KP_RGB_SAT_MAX) {
            cur->color.h = rec[i].h;
            cur->color.s = rec[i].s;
        }
        if (rec[i].def_period == def->duration_ms &&
            rec[i].period >= CONFIG_KEYPAW_RGB_MATRIX_DURATION_MIN_MS &&
            rec[i].period <= CONFIG_KEYPAW_RGB_MATRIX_DURATION_MAX_MS) {
            cur->duration_ms = rec[i].period;
        }
    }
    kp_rgb_matrix_unlock();
    return 0;
}

void ptag_matrix_save_now(void) {
    if (k_work_delayable_is_pending(&effects_save_work)) {
        k_work_cancel_delayable(&effects_save_work);
        effects_save_work_cb(NULL);
    }

    /* The module's own record (on/off, brightness, selected effect), as its save work writes it.
     * Writing an unchanged record does not wear the flash. */
    uint8_t bytes[KP_RGB_PERSIST_SIZE(KP_RGB_SELECTOR_COUNT)];
    uint16_t selections[KP_RGB_SELECTOR_COUNT];
    kp_rgb_matrix_lock();
    struct kp_rgb_persist_state state = {
        .user_on = kp_rgb_global.user_on,
        .brightness = kp_rgb_global.brightness,
        .selection_count = KP_RGB_SELECTOR_COUNT,
    };
    for (int i = 0; i < KP_RGB_SELECTOR_COUNT; i++) {
        selections[i] = kp_rgb_selector_registry_at(i)->effect_index;
    }
    int rc = kp_rgb_persist_encode(&state, selections, bytes, sizeof(bytes));
    kp_rgb_matrix_unlock();
    if (rc == 0) {
        rc = settings_save_one(KP_RGB_PERSIST_KEY, bytes, sizeof(bytes));
    }
    if (rc < 0) {
        LOG_ERR("ptag: failed to save the RGB state (%d)", rc);
    }
}

/* Hue / saturation / brightness of the selected effect; false before the module has started. */
static bool effect_color(struct kp_rgb_hsb *color) {
    const struct device *fx = zmk_rgb_selector_get_selected(DEVICE_DT_GET(ZONE_NODE));
    if (fx == NULL) {
        return false;
    }
    kp_rgb_matrix_lock();
    *color = kp_rgb_effect_data(fx)->color;
    kp_rgb_matrix_unlock();
    return true;
}

static void invoke(const char *behavior, uint32_t command, uint32_t argument) {
    struct zmk_behavior_binding binding = {
        .behavior_dev = behavior, .param1 = command, .param2 = argument};
    struct zmk_behavior_binding_event event = {.position = INT32_MAX,
                                               .timestamp = k_uptime_get()};
    zmk_behavior_invoke_binding(&binding, event, true);
    zmk_behavior_invoke_binding(&binding, event, false);
}

static int selected_index(void) {
    const struct device *selected = zmk_rgb_selector_get_selected(DEVICE_DT_GET(ZONE_NODE));
    for (int i = 0; i < ARRAY_SIZE(effects); i++) {
        if (effects[i] == selected) {
            return i;
        }
    }
    return -1;
}

/* 1-100, or -1 when the selected effect has no speed. */
static int speed_value(void) {
    int i = selected_index();
    if (i < 0 || !has_speed[i]) {
        return -1;
    }
    kp_rgb_matrix_lock();
    int period = kp_rgb_effect_period(effects[i]);
    kp_rgb_matrix_unlock();
    return CLAMP(SPEED_MAX + 1 - (period + SPEED_MS / 2) / SPEED_MS, 1, SPEED_MAX);
}

int ptag_matrix_value(int item) {
    if (item == PTAG_ADJ_SPEED) {
        return speed_value();
    }
    if (item == PTAG_ADJ_BRT) {
        kp_rgb_matrix_lock();
        int brightness = kp_rgb_global.brightness;
        kp_rgb_matrix_unlock();
        return brightness;
    }
    struct kp_rgb_hsb color;
    if (!effect_color(&color)) {
        return 0;
    }
    return item == PTAG_ADJ_HUE ? color.h : color.s;
}

void ptag_matrix_change(int item, int delta) {
    if (item == PTAG_ADJ_SPEED) {
        int speed = speed_value();
        if (speed >= 0) {
            int period = (SPEED_MAX + 1 - CLAMP(speed + delta, 1, SPEED_MAX)) * SPEED_MS;
            /* SPI with an argument sets the period. */
            invoke(DEVICE_DT_NAME(ZONE_NODE), RGB_SPI_CMD, period);
            effects_request_save();
        }
        return;
    }
    if (item == PTAG_ADJ_BRT) {
        int brightness = CLAMP(ptag_matrix_value(item) + delta, 0, KP_RGB_BRT_MAX);
        invoke(DEVICE_DT_NAME(KP_RGB_NODE), RGB_BRT_SET_CMD, brightness);
        return;
    }
    struct kp_rgb_hsb color;
    if (!effect_color(&color)) {
        return;
    }
    if (item == PTAG_ADJ_HUE) {
        color.h = (color.h + delta + KP_RGB_HUE_MAX) % KP_RGB_HUE_MAX;
    } else {
        color.s = CLAMP(color.s + delta, 0, KP_RGB_SAT_MAX);
    }
    invoke(DEVICE_DT_NAME(ZONE_NODE), RGB_COLOR_HSB_CMD, RGB_COLOR_HSB_VAL(color.h, color.s, color.b));
    effects_request_save();
}

void ptag_matrix_effect_step(int dir) {
    invoke(DEVICE_DT_NAME(ZONE_NODE), dir > 0 ? RGB_EFF_CMD : RGB_EFR_CMD, 0);
}

void ptag_matrix_effect_info(int *index, int *count, char *name, size_t len) {
    const struct device *selected = zmk_rgb_selector_get_selected(DEVICE_DT_GET(ZONE_NODE));
    *count = ARRAY_SIZE(effects);
    *index = 0;
    name[0] = 0;
    for (int i = 0; i < ARRAY_SIZE(effects); i++) {
        if (effects[i] != selected) {
            continue;
        }
        *index = i;
        /* The name is the node name in rightb_matrix.overlay: "fx_digital_rain" -> "Digital rain" */
        const char *src = selected->name;
        if (strncmp(src, "fx_", 3) == 0) {
            src += 3;
        }
        size_t n = 0;
        for (; src[n] != 0 && n + 1 < len; n++) {
            name[n] = src[n] == '_' ? ' ' : src[n];
        }
        name[n] = 0;
        if (name[0] >= 'a' && name[0] <= 'z') {
            name[0] -= 'a' - 'A';
        }
    }
}
