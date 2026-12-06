#pragma once

/* The logic of ptag.c that does not need Zephyr: name editing, adjust steps, the saved record.
 * It is built for the firmware and, unchanged, for the host tests in tests/. */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <ptag.h>

/* ---- Name editor ---- */

/* HID usage -> character (letters, digits, space, - _ .), or 0 for any other key. */
char ptag_hid_to_char(uint16_t id, bool shift);

/* Backspace removes the last character; other keys append their character (up to
 * PTAG_NAME_LEN). buf holds PTAG_NAME_LEN + 1 bytes. */
void ptag_name_key(char *buf, uint16_t id, bool shift);

/* Remove trailing spaces. */
void ptag_name_trim(char *buf);

/* ---- Adjust mode ---- */

/* Largest value of an enum ptag_adjust_item. */
int ptag_adj_max(int item);

/* OLED contrast after one step (dir -1/+1), kept within 0-255. */
int ptag_oled_step(int cur, int dir, bool coarse);

/* ---- Saved settings: record "rightb_ptag/cfg" ---- */

#define PTAG_CFG_VERSION 1
#define PTAG_OLED_DEFAULT 0x70

/* The values in RAM. */
struct ptag_settings {
    uint8_t oled;
    char names[PTAG_MAX_PROFILES][PTAG_NAME_LEN + 1];
};

/* The record as stored. Never reorder or resize it without raising PTAG_CFG_VERSION. */
struct ptag_cfg {
    uint8_t version;
    uint8_t oled;
    char names[PTAG_MAX_PROFILES][PTAG_NAME_LEN + 1];
} __attribute__((packed));

enum ptag_cfg_result {
    PTAG_CFG_OK,
    PTAG_CFG_BAD_SIZE,
    PTAG_CFG_BAD_VERSION,
};

void ptag_settings_defaults(struct ptag_settings *s);
void ptag_cfg_encode(const struct ptag_settings *s, struct ptag_cfg *out);

/* On anything but PTAG_CFG_OK, *s is not touched. Names are always NUL-terminated. */
enum ptag_cfg_result ptag_cfg_decode(const void *data, size_t len, struct ptag_settings *s);

/* Old format: keys "0".."7" (a name each), "oled" (1 byte), "bri" (dropped). */
struct ptag_legacy {
    char names[PTAG_MAX_PROFILES][PTAG_NAME_LEN + 1];
    bool name_seen[PTAG_MAX_PROFILES];
    uint8_t oled;
    bool oled_seen;
    bool seen; /* any old key was present: it has to be moved and deleted */
};

/* Index 0..7 for the key "0".."7", otherwise -1. */
int ptag_legacy_name_index(const char *key);

void ptag_legacy_set_name(struct ptag_legacy *l, int idx, const char *data, size_t len);

/* Copy what the old keys held into *s. */
void ptag_legacy_apply(const struct ptag_legacy *l, struct ptag_settings *s);
