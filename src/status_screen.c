/* Custom status screen: everything is drawn by ptag_widget.c. */

#include <lvgl.h>

#include <zmk/display/status_screen.h>

int ptag_widget_init(lv_obj_t *parent);

lv_obj_t *zmk_display_status_screen() {
    lv_obj_t *screen = lv_obj_create(NULL);

    ptag_widget_init(screen);
    return screen;
}
