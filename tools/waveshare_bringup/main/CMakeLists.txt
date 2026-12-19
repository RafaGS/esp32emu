# The BSP's version, as pinned in the lock file next to this project
set(bsp_version "unknown")
set(in_bsp FALSE)
file(STRINGS "${PROJECT_DIR}/dependencies.lock.waveshare" lock_lines)
foreach(line IN LISTS lock_lines)
    if(line MATCHES "^  waveshare/esp32_p4_platform:")
        set(in_bsp TRUE)
    elseif(in_bsp AND line MATCHES "^    version: (.*)$")
        set(bsp_version "${CMAKE_MATCH_1}")
        set(in_bsp FALSE)
    endif()
endforeach()

idf_component_register(SRCS "main.c"
                       REQUIRES emu
                       PRIV_REQUIRES waveshare__esp32_p4_platform esp_psram spi_flash
                                     nvs_flash esp_driver_uart esp_hw_support)
target_compile_definitions(${COMPONENT_LIB} PRIVATE BSP_PINNED_VERSION="${bsp_version}")
