#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define PTAG_MAX_PROFILES 8
#define PTAG_NAME_LEN 12

/* Special parameters for &ptk (not HID keycodes). */
#define PTAG_CMD_EDIT 0x000F0001 /* start editing the active profile's name */

/* Adjust mode: enter with an item, then change the value (Left/Right = fine, Up/Down = coarse,
 * encoder = fine, encoder pushed while turning = coarse). */
#define PTAG_CMD_ADJ_HUE 0x000F0010
#define PTAG_CMD_ADJ_SAT 0x000F0011
#define PTAG_CMD_ADJ_BRT 0x000F0012
#define PTAG_CMD_ADJ_OLED 0x000F0013
#define PTAG_CMD_ADJ_DEC 0x000F0014        /* fine - */
#define PTAG_CMD_ADJ_INC 0x000F0015        /* fine + */
#define PTAG_CMD_ADJ_COARSE_DEC 0x000F0016 /* coarse - */
#define PTAG_CMD_ADJ_COARSE_INC 0x000F0017 /* coarse + */
#define PTAG_CMD_ADJ_ROT_DEC 0x000F0018    /* encoder turned: fine, or coarse while pushed */
#define PTAG_CMD_ADJ_ROT_INC 0x000F0019
#define PTAG_CMD_ADJ_COARSE_HOLD 0x000F001A /* encoder pushed (held = coarse) */
#define PTAG_CMD_BRT_ROT_DEC 0x000F001B     /* Fn1 + encoder: enter RGB brightness, then step */
#define PTAG_CMD_BRT_ROT_INC 0x000F001C
#define PTAG_CMD_ADJ_EXIT 0x000F001D        /* leave the adjust mode now */
#define PTAG_CMD_ADJ_EFFECT 0x000F001E /* next RGB effect, then arrows / encoder step through them */
#define PTAG_CMD_ADJ_SPEED 0x000F001F  /* speed of the RGB effect (zmk-rgb-matrix only) */
#define PTAG_CMD_POWER_OFF 0x000F0030 /* hold to power off (progress screen, then OLED and RGB off) */
#define PTAG_CMD_BOOTLOADER 0x000F0031 /* hold to restart into the UF2 bootloader */
#define PTAG_CMD_OUT_BLE 0x000F0021  /* output: BLE (and tell the user if it is not connected) */

enum ptag_adjust_item {
    PTAG_ADJ_HUE,
    PTAG_ADJ_SAT,
    PTAG_ADJ_BRT,
    PTAG_ADJ_OLED,
    PTAG_ADJ_EFFECT, /* zmk-rgb-matrix only: value = index of the effect, max = their number */
    PTAG_ADJ_SPEED,  /* zmk-rgb-matrix only: 1-100, -1 = the effect has no speed */
    PTAG_ADJ_POWER, /* not adjustable: the progress of the power-off hold, same screen */
    PTAG_ADJ_BOOT,  /* the same for the bootloader hold */
    PTAG_ADJ_COUNT,
};

struct ptag_adjust_view {
    bool active;
    int item; /* enum ptag_adjust_item */
    int value;
    int max;
    bool power_done; /* PTAG_ADJ_POWER / BOOT: the hold is complete */
    char name[20];   /* PTAG_ADJ_EFFECT / SPEED: name of the selected effect */
};

/* zmk-rgb-matrix side of the adjust mode (ptag_matrix.c). item: PTAG_ADJ_HUE / SAT / BRT / SPEED. */
int ptag_matrix_value(int item);
void ptag_matrix_change(int item, int delta);
void ptag_matrix_save_now(void); /* write pending RGB settings without waiting */
/* Select the next (dir > 0) or previous effect. */
void ptag_matrix_effect_step(int dir);
/* Index and number of the effects, and the name of the selected one. */
void ptag_matrix_effect_info(int *index, int *count, char *name, size_t len);

/* Current OLED contrast (SSD1306 register value 0-255), restored from settings. */
uint8_t ptag_contrast(void);

/* Set the OLED contrast; implemented by the widget (runs on the display work queue). */
void ptag_apply_contrast(uint8_t value);

/* Turn the OLED off and wait until it is (implemented by the widget). */
void ptag_display_blank(void);

/* Adjust mode state for the screen (implemented by ptag.c). */
void ptag_adjust_snapshot(struct ptag_adjust_view *view);

/* Called by ptag.c when the adjust mode changed or its value moved (implemented by the widget). */
void ptag_adjust_notify(void);

/* Show a short message in the middle of the screen for 3 s (implemented by the widget). */
void ptag_notice_show(const char *msg);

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
