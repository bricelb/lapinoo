cmake_minimum_required(VERSION 3.16)
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
# which board: 85B (default) or 06, e.g. idf.py -B build06 -DLAPINOO_BOARD=06 -DSDKCONFIG=build06/sdkconfig
#   -DSDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.defaults.06" build
if(LAPINOO_BOARD STREQUAL "06")
    add_compile_definitions(BOARD_06=1)
endif()
project(avatar_fw)
