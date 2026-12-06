target_sources_ifdef(CONFIG_RIGHTB_PTAG app PRIVATE src/ptag.c)
target_sources_ifdef(CONFIG_RIGHTB_PTAG_DISPLAY app PRIVATE src/ptag_widget.c src/status_screen.c
    src/fonts/terminus_14v.c)

zephyr_include_directories(include)
