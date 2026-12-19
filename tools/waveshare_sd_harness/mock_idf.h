#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

#define CONFIG_IDF_TARGET_ESP32P4 1

#define MALLOC_CAP_SPIRAM (1u << 0)
#define MALLOC_CAP_8BIT   (1u << 1)

#define SDMMC_HOST_SLOT_0 0
#define SDMMC_HOST_SLOT_1 1

#define SDMMC_FREQ_HIGHSPEED 40000

#define SDMMC_HOST_FLAG_1BIT (1u << 0)
#define SDMMC_HOST_FLAG_4BIT (1u << 1)
#define SDMMC_HOST_FLAG_8BIT (1u << 2)
#define SDMMC_HOST_FLAG_SPI (1u << 3)
#define SDMMC_HOST_FLAG_DDR (1u << 4)
#define SDMMC_HOST_FLAG_DEINIT_ARG (1u << 5)
#define SDMMC_HOST_FLAG_ALLOC_ALIGNED_BUF (1u << 6)

#define SDMMC_SLOT_NO_CD -1
#define SDMMC_SLOT_NO_WP -1

#define SD_OCR_SDHC_CAP (1u << 30)

#ifndef FF_USE_TRIM
#define FF_USE_TRIM 1
#endif

typedef int esp_err_t;

enum {
    ESP_OK = 0,
    ESP_FAIL = -1,
    ESP_ERR_NO_MEM = 0x101,
    ESP_ERR_INVALID_STATE = 0x103,
    ESP_ERR_TIMEOUT = 0x107,
    ESP_ERR_INVALID_CRC = 0x109,
};

typedef void *sd_pwr_ctrl_handle_t;

typedef struct {
    int ldo_chan_id;
} sd_pwr_ctrl_ldo_config_t;

typedef struct {
    uint32_t flags;
    int slot;
    int max_freq_khz;

    esp_err_t (*init)(void);
    esp_err_t (*deinit_p)(int);

    sd_pwr_ctrl_handle_t pwr_ctrl_handle;
    void *dma_aligned_buffer;
    size_t unaligned_multi_block_rw_max_chunk_size;
} sdmmc_host_t;

esp_err_t sdmmc_host_init(void);
esp_err_t sdmmc_host_deinit_slot(int slot);

#define SDMMC_HOST_DEFAULT() { \
    .flags = SDMMC_HOST_FLAG_1BIT | \
             SDMMC_HOST_FLAG_4BIT | \
             SDMMC_HOST_FLAG_8BIT | \
             SDMMC_HOST_FLAG_DDR | \
             SDMMC_HOST_FLAG_DEINIT_ARG, \
    .slot = SDMMC_HOST_SLOT_1, \
    .max_freq_khz = 20000, \
    .init = sdmmc_host_init, \
    .deinit_p = sdmmc_host_deinit_slot, \
    .unaligned_multi_block_rw_max_chunk_size = 16, \
}

typedef struct {
    int clk, cmd;
    int d0, d1, d2, d3, d4, d5, d6, d7;
    int cd, wp;
    unsigned width, flags;
} sdmmc_slot_config_t;

typedef struct {
    sdmmc_host_t host;

    struct {
        unsigned mfg_id;
        char name[8];
    } cid;

    struct {
        uint32_t capacity;
        unsigned sector_size;
    } csd;

    bool is_mmc;
    uint32_t ocr;
    unsigned log_bus_width;
    int max_freq_khz;
    int real_freq_khz;
} sdmmc_card_t;

typedef struct {
    bool format_if_mount_failed;
    int max_files;
    size_t allocation_unit_size;
    bool disk_status_check_enable;
} esp_vfs_fat_mount_config_t;

#include "mount_types.inc"

esp_err_t esp_vfs_fat_sdmmc_mount_ex(
    const char *,
    const sdmmc_host_t *,
    const void *,
    const esp_vfs_fat_mount_config_t *,
    sdmmc_card_t **,
    esp_vfs_fat_sdmmc_mount_result_t *);

esp_err_t esp_vfs_fat_info(
    const char *, uint64_t *, uint64_t *);

void *heap_caps_aligned_alloc(size_t, size_t, uint32_t);
size_t heap_caps_get_allocated_size(void *);
void heap_caps_free(void *);

esp_err_t sd_pwr_ctrl_new_on_chip_ldo(
    const sd_pwr_ctrl_ldo_config_t *,
    sd_pwr_ctrl_handle_t *);

esp_err_t sd_pwr_ctrl_del_on_chip_ldo(sd_pwr_ctrl_handle_t);

const char *esp_err_to_name(esp_err_t);

void mock_log(const char *, const char *, ...)
    __attribute__((format(printf, 2, 3)));

#define ESP_LOGE(...) mock_log(__VA_ARGS__)
#define ESP_LOGW(...) mock_log(__VA_ARGS__)
#define ESP_LOGI(...) mock_log(__VA_ARGS__)
