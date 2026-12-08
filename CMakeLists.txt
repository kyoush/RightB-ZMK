target_sources_ifdef(CONFIG_RIGHTB_PTAG app PRIVATE src/ptag.c src/ptag_core.c)
target_sources_ifdef(CONFIG_RIGHTB_PTAG_DISPLAY app PRIVATE src/ptag_widget.c src/status_screen.c
    src/fonts/terminus_14v.c src/fonts/terminus_12.c src/fonts/terminus_16b.c src/fonts/xmisc_5x7.c)

if(CONFIG_RIGHTB_PTAG AND CONFIG_KEYPAW_RGB_MATRIX)
  target_sources(app PRIVATE src/ptag_matrix.c)
  # for the module's internal headers (current brightness, save before power off)
  target_include_directories(app PRIVATE ${ZEPHYR_ZMK_BEHAVIOR_RGB_MATRIX_MODULE_DIR}/src)
endif()

zephyr_include_directories(include)
