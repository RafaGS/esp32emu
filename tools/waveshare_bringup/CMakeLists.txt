cmake_minimum_required(VERSION 3.16)

# Hardware bring-up firmware for the Waveshare ESP32-P4-WIFI6-DEV-KIT with
# the 10.1-DSI-TOUCH-A panel. It calls the esp32emu runtime's own board
# code (lcd_init/lcd_flush/lcd_put_strip, touch, sdcard, speaker): no
# second driver, no machine, no ROMs. Build (ESP-IDF 5.5.6, see
# tools/setup_idf556.sh):
#
#   idf.py -B build-waveshare -DIDF_TARGET=esp32p4 \
#          -DSDKCONFIG=build-waveshare/sdkconfig build
set(EMU_ROOT "${CMAKE_CURRENT_LIST_DIR}/../..")

set(IDF_TARGET "esp32p4" CACHE STRING "Waveshare target")
if(NOT IDF_TARGET STREQUAL "esp32p4")
    message(FATAL_ERROR "Waveshare bring-up requires esp32p4")
endif()
set(SDKCONFIG_DEFAULTS "${CMAKE_CURRENT_LIST_DIR}/sdkconfig.defaults"
    "${EMU_ROOT}/boards/waveshare_esp32_p4_wifi6_dev_kit/sdkconfig.defaults")

include("${EMU_ROOT}/components.cmake")
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
idf_build_set_property(DEPENDENCIES_LOCK "${CMAKE_CURRENT_LIST_DIR}/dependencies.lock.waveshare")
idf_build_set_property(MINIMAL_BUILD ON)
project(waveshare_bringup)
