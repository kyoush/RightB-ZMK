target_sources_ifdef(CONFIG_RIGHTB_PTAG app PRIVATE src/ptag.c src/ptag_core.c)
target_sources_ifdef(CONFIG_RIGHTB_PTAG_DISPLAY app PRIVATE src/ptag_widget.c src/status_screen.c
    src/fonts/terminus_14v.c src/fonts/terminus_12.c src/fonts/terminus_16b.c src/fonts/xmisc_5x7.c)

zephyr_include_directories(include)
