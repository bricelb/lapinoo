cmake_minimum_required(VERSION 3.16)
# codec_board (Espressif) is shared with the 1.85B firmware: its board_cfg.txt lists both boards
set(EXTRA_COMPONENT_DIRS "${CMAKE_CURRENT_LIST_DIR}/../firmware/components")
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(avatar_fw)
