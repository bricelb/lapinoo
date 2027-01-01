cmake_minimum_required(VERSION 3.16)
# codec_board (Espressif) is shared with the 1.85B firmware: its board_cfg.txt lists both boards
set(EXTRA_COMPONENT_DIRS "${CMAKE_CURRENT_LIST_DIR}/../firmware/components")
add_compile_definitions(BOARD_43C=1)   # the watch faces (components/clockface) are drawn for 466 px
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(avatar_fw)
