# esp32emu components for Waveshare ESP32-P4 projects.
# Include before ESP-IDF's project.cmake.
#
# Use ESP-IDF's official esp_lcd and esp32emu's FatFS override.

include($ENV{IDF_PATH}/tools/cmake/version.cmake)

if(NOT IDF_VERSION_MAJOR EQUAL 5 OR
   NOT IDF_VERSION_MINOR EQUAL 5 OR
   NOT IDF_VERSION_PATCH EQUAL 6)
    message(FATAL_ERROR
        "Waveshare runtime requires ESP-IDF 5.5.6")
endif()

list(APPEND EXTRA_COMPONENT_DIRS
    "${CMAKE_CURRENT_LIST_DIR}/components")
