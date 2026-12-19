idf_component_register(
    SRCS "main.c" "sdcard.c"
    INCLUDE_DIRS "include"
    REQUIRES fatfs sdmmc esp_driver_sdmmc esp_hw_support
)
