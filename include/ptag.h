#pragma once

#include <stdbool.h>
#include <stddef.h>

#define PTAG_MAX_PROFILES 8
#define PTAG_NAME_LEN 12

/* Special parameter for &ptk: start editing the active profile's name. */
#define PTAG_CMD_EDIT 0x000F0001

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
