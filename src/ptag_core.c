#include <string.h>

#include <ptag_core.h>

#define ADJ_STEP_COARSE_OLED 16

char ptag_hid_to_char(uint16_t id, bool shift) {
    if (id >= 0x04 && id <= 0x1D) {
        return (shift ? 0x41 : 0x61) + (id - 0x04);
    }
    if (id >= 0x1E && id <= 0x26) {
        return 0x31 + (id - 0x1E);
    }
    switch (id) {
    case 0x27:
        return 0x30;
    case 0x2C:
        return 0x20;
    case 0x2D:
        return shift ? 0x5F : 0x2D;
    case 0x37:
        return 0x2E;
    default:
        return 0;
    }
}

void ptag_name_key(char *buf, uint16_t id, bool shift) {
    size_t n = strlen(buf);
    if (id == 0x2A) { /* Backspace */
        if (n > 0) {
            buf[n - 1] = 0;
        }
        return;
    }
    char c = ptag_hid_to_char(id, shift);
    if (c != 0 && n < PTAG_NAME_LEN) {
        buf[n] = c;
        buf[n + 1] = 0;
    }
}

void ptag_name_trim(char *buf) {
    size_t n = strlen(buf);
    while (n > 0 && buf[n - 1] == 0x20) {
        buf[--n] = 0;
    }
}

int ptag_adj_max(int item) {
    switch (item) {
    case PTAG_ADJ_HUE:
        return 359;
    case PTAG_ADJ_SAT:
    case PTAG_ADJ_BRT:
    case PTAG_ADJ_SPEED:
    case PTAG_ADJ_POWER: /* percent of the hold */
    case PTAG_ADJ_BOOT:
        return 100;
    default:
        return 255;
    }
}

int ptag_oled_step(int cur, int dir, bool coarse) {
    int next = cur + dir * (coarse ? ADJ_STEP_COARSE_OLED : 1);
    return next < 0 ? 0 : (next > 255 ? 255 : next);
}

void ptag_settings_defaults(struct ptag_settings *s) {
    memset(s, 0, sizeof(*s));
    s->oled = PTAG_OLED_DEFAULT;
}

void ptag_cfg_encode(const struct ptag_settings *s, struct ptag_cfg *out) {
    memset(out, 0, sizeof(*out));
    out->version = PTAG_CFG_VERSION;
    out->oled = s->oled;
    memcpy(out->names, s->names, sizeof(out->names));
}

enum ptag_cfg_result ptag_cfg_decode(const void *data, size_t len, struct ptag_settings *s) {
    struct ptag_cfg cfg;
    if (len != sizeof(cfg)) {
        return PTAG_CFG_BAD_SIZE;
    }
    memcpy(&cfg, data, sizeof(cfg));
    if (cfg.version != PTAG_CFG_VERSION) {
        return PTAG_CFG_BAD_VERSION;
    }
    s->oled = cfg.oled;
    memcpy(s->names, cfg.names, sizeof(s->names));
    for (int i = 0; i < PTAG_MAX_PROFILES; i++) {
        s->names[i][PTAG_NAME_LEN] = 0;
    }
    return PTAG_CFG_OK;
}

int ptag_legacy_name_index(const char *key) {
    if (key[0] >= 0x30 && key[0] < 0x30 + PTAG_MAX_PROFILES && key[1] == 0) {
        return key[0] - 0x30;
    }
    return -1;
}

void ptag_legacy_set_name(struct ptag_legacy *l, int idx, const char *data, size_t len) {
    if (idx < 0 || idx >= PTAG_MAX_PROFILES) {
        return;
    }
    if (len > PTAG_NAME_LEN) {
        len = PTAG_NAME_LEN;
    }
    memset(l->names[idx], 0, sizeof(l->names[idx]));
    memcpy(l->names[idx], data, len);
    /* A name ends at its first NUL (the old record included it). */
    l->names[idx][PTAG_NAME_LEN] = 0;
    l->name_seen[idx] = true;
    l->seen = true;
}

void ptag_legacy_apply(const struct ptag_legacy *l, struct ptag_settings *s) {
    for (int i = 0; i < PTAG_MAX_PROFILES; i++) {
        if (l->name_seen[i]) {
            memcpy(s->names[i], l->names[i], sizeof(s->names[i]));
        }
    }
    if (l->oled_seen) {
        s->oled = l->oled;
    }
}
