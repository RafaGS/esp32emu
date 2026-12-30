# Emulator runtime for Waveshare ESP32-P4.
set(srcs "emu.c" "hid_manager.c" "hid_adapter.c" "hid_runtime.c" "hid_boot_id.c" "hid_boot_identity.c" "hid_physical.c" "hid_requester.c" "console.c" "console_framing.c" "console_policy.c" "hid_protocol.c" "hid_dispatch.c" "disks.c" "heap_watch.c" "json.c" "sdcard.c" "touch.c")
# Portable combined HID core: existing runtime, dispatcher and requester
# reference these objects even when the legacy console is selected.
list(APPEND srcs "hid_mouse_owner.c" "hid_mouse_protocol.c"
                 "hid_mouse_session.c" "hid_mouse_ingress.c"
                 "hid_touchpad_bridge.c" "hid_bundle.c")
if(CONFIG_EMU_HID_GUEST_TOUCH_TRIAL)
    list(APPEND srcs "touch_gt911_strict.c" "hid_touch_route.c" "hid_touch_acquisition.c")
endif()
set(embed "")
if(CONFIG_EMU_HID_FIRMWARE_IDENTITY)
    list(APPEND srcs "firmware_identity.c")
endif()
if(NOT IDF_TARGET STREQUAL "esp32p4")
    message(FATAL_ERROR "Waveshare requires IDF_TARGET=esp32p4")
endif()

list(APPEND srcs "lcd_waveshare.c")

set(board_requires
    waveshare__esp32_p4_platform
    espressif__esp_lcd_touch
    # IDF expands component dependencies before sdkconfig is available.
    espressif__esp_lcd_touch_gt911
    espressif__esp_codec_dev
    esp_driver_ppa
    esp_mm
)
if(CONFIG_EMU_WIFI)
    list(APPEND srcs "net.c" "setup_ui.c" "lv_mem_psram.c")
endif()
if(CONFIG_EMU_BLE_HID)
    list(APPEND srcs "ble_hid.c" "hid_ble_mouse_bridge.c" "hid_ble_keyboard_bridge.c")
endif()
if(CONFIG_EMU_SPEAKER)
    list(APPEND srcs "speaker.c")
endif()
if(CONFIG_EMU_WEB)
    list(APPEND srcs "web.c")
    list(APPEND embed "web/index.html")
endif()

idf_component_register(SRCS ${srcs}
                       INCLUDE_DIRS "include"
                       EMBED_FILES ${embed}
                       REQUIRES esp_driver_gpio esp_timer
                       PRIV_REQUIRES esp_app_format esp_hw_support emudbg esp_psram esp_partition esp_lcd
                                     esp_driver_usb_serial_jtag vfs nvs_flash bt fatfs sdmmc
                                     esp_driver_sdmmc esp_driver_i2s esp_driver_uart esp_driver_i2c
                                     esp_wifi esp_netif esp_event lwip esp_http_server esp_driver_tsens
                                     esp_driver_gptimer ${board_requires})

if(CONFIG_EMU_WIFI)
    # LVGL calls lv_mem_psram.c's allocator: make the linker take it from here
    target_link_libraries(${COMPONENT_LIB} INTERFACE "-u lv_mem_init")
endif()
