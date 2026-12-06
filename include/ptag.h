#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define PTAG_MAX_PROFILES 8
#define PTAG_NAME_LEN 12

/* Special parameters for &ptk (not HID keycodes). */
#define PTAG_CMD_EDIT 0x000F0001      /* start editing the active profile's name */
#define PTAG_CMD_OLED_DOWN 0x000F0002 /* OLED darker */
#define PTAG_CMD_OLED_UP 0x000F0003   /* OLED brighter */

/* Current OLED contrast (SSD1306 register value), restored from settings. */
uint8_t ptag_contrast(void);

/* Current brightness as a step (1-based) of `*total` steps, for the screen. */
int ptag_brightness_step(int *total);

/* Set the OLED contrast; implemented by the widget (runs on the display work queue). */
void ptag_apply_contrast(uint8_t value);

struct ptag_view {
    bool editing;
    int profile; /* 0-based: the profile being edited, or the active one */
    /* Editing: the text typed so far plus a cursor. Otherwise: the stored name. */
    char text[PTAG_NAME_LEN + 2];
};

/* Copy what to show for the active Bluetooth profile. */
void ptag_snapshot(struct ptag_view *view);

/* Called by ptag.c when the text or edit mode changed; implemented by the widget. */
void ptag_notify(void);
