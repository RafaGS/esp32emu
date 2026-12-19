/*
 * Waveshare ESP32-P4-WIFI6-DEV-KIT native microSD backend.
 *
 * Slot 0, four-bit native IO MUX, LDO4.
 * One mount attempt per boot; no hotplug or implicit formatting.
 */

#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "sdkconfig.h"
#include "driver/sdmmc_host.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_vfs_fat.h"
#include "sdmmc_cmd.h"
#include "sd_protocol_defs.h"
#include "sd_pwr_ctrl_by_on_chip_ldo.h"

#include "emu/sdcard.h"

#if !CONFIG_IDF_TARGET_ESP32P4
#error "Waveshare SD backend requires ESP32-P4"
#endif

#define SD_LDO_CHANNEL       4
#define SD_BOUNCE_ALIGN      128
#define SD_BOUNCE_SECTORS    16
#define SD_SECTOR_BYTES      512
#define SD_BOUNCE_BYTES      (SD_BOUNCE_SECTORS * SD_SECTOR_BYTES)

static const char *TAG = "sdcard";

static _Atomic(sdcard_mount_state_t) s_state =
    SDCARD_STATE_UNTRIED;

static sd_pwr_ctrl_handle_t s_power;
static void *s_bounce;

static sdcard_info_t s_card_info;


/*
 * MOUNTED is published only after the immutable card information
 * and caller-owned resources are fully initialized.
 */

sdcard_mount_state_t sdcard_mount_state(void)
{
    return atomic_load_explicit(
        &s_state, memory_order_acquire);
}

static bool publish_state(sdcard_mount_state_t state)
{
    atomic_store_explicit(
        &s_state, state, memory_order_release);

    return state == SDCARD_STATE_MOUNTED;
}


/*
 * The P4 SDMMC driver can use PSRAM directly when both the
 * address and allocation size satisfy cache alignment.
 *
 * Do not enable the driver's separate SDIO bounce allocation.
 */

static bool allocate_bounce(void)
{
    s_bounce = heap_caps_aligned_alloc(
        SD_BOUNCE_ALIGN,
        SD_BOUNCE_BYTES,
        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);

    if (s_bounce == NULL) {
        ESP_LOGE(TAG, "Unable to reserve SD DMA buffer");
        return false;
    }

    size_t allocated = heap_caps_get_allocated_size(s_bounce);

    if (((uintptr_t)s_bounce % SD_BOUNCE_ALIGN) != 0 ||
        allocated < SD_BOUNCE_BYTES ||
        (allocated % SD_BOUNCE_ALIGN) != 0) {

        ESP_LOGE(TAG, "Invalid SD DMA allocation");

        heap_caps_free(s_bounce);
        s_bounce = NULL;

        return false;
    }

    ESP_LOGI(TAG, "SD DMA buffer: %u bytes, allocation %u",
             (unsigned)SD_BOUNCE_BYTES,
             (unsigned)allocated);

    return true;
}


/*
 * Called only before a mount started, or following a confirmed
 * NOT_STARTED / FAILED_CLEAN result.
 *
 * If LDO release fails, preserve the handle and backing buffer.
 */

static bool release_backing_resources(void)
{
    if (s_power != NULL) {
        esp_err_t err = sd_pwr_ctrl_del_on_chip_ldo(s_power);

        if (err != ESP_OK) {
            ESP_LOGE(TAG, "LDO release failed: %s",
                     esp_err_to_name(err));
            return false;
        }

        s_power = NULL;
    }

    if (s_bounce != NULL) {
        heap_caps_free(s_bounce);
        s_bounce = NULL;
    }

    return true;
}


static bool report_clean_failure(void)
{
    if (!release_backing_resources()) {
        return publish_state(SDCARD_STATE_UNCERTAIN);
    }

    return publish_state(SDCARD_STATE_UNAVAILABLE);
}


static void save_card_info(const sdmmc_card_t *card)
{
    memset(&s_card_info, 0, sizeof(s_card_info));

    snprintf(s_card_info.name, sizeof(s_card_info.name),
             "%.*s",
             (int)sizeof(card->cid.name), card->cid.name);

    s_card_info.manufacturer_id = card->cid.mfg_id;

    s_card_info.is_mmc = card->is_mmc;
    s_card_info.high_capacity =
        (card->ocr & SD_OCR_SDHC_CAP) != 0;

    s_card_info.capacity_bytes =
        (uint64_t)card->csd.capacity *
        (uint64_t)card->csd.sector_size;

    s_card_info.sector_size = card->csd.sector_size;
    s_card_info.bus_width = 1u << card->log_bus_width;

    s_card_info.max_freq_khz = card->max_freq_khz;
    s_card_info.real_freq_khz = card->real_freq_khz;
}


bool sdcard_mount(void)
{
    sdcard_mount_state_t expected = SDCARD_STATE_UNTRIED;

    if (!atomic_compare_exchange_strong_explicit(
            &s_state,
            &expected,
            SDCARD_STATE_MOUNTING,
            memory_order_acq_rel,
            memory_order_acquire)) {

        /*
         * Never repeat a mount attempt, including clean failures.
         */
        return expected == SDCARD_STATE_MOUNTED;
    }

    if (!allocate_bounce()) {
        return report_clean_failure();
    }

    const sd_pwr_ctrl_ldo_config_t ldo_config = {
        .ldo_chan_id = SD_LDO_CHANNEL,
    };

    esp_err_t err = sd_pwr_ctrl_new_on_chip_ldo(
        &ldo_config, &s_power);

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "SD LDO%d acquisition failed: %s",
                 SD_LDO_CHANNEL,
                 esp_err_to_name(err));

        /*
         * The pinned LDO implementation normally leaves the
         * output NULL on failure. Preserve unexpected ownership.
         */

        if (s_power != NULL) {
            return publish_state(SDCARD_STATE_UNCERTAIN);
        }

        return report_clean_failure();
    }

    if (s_power == NULL) {
        ESP_LOGE(TAG, "LDO acquisition returned no handle");
        return publish_state(SDCARD_STATE_UNCERTAIN);
    }

    sdmmc_host_t host = SDMMC_HOST_DEFAULT();

    host.slot = SDMMC_HOST_SLOT_0;
    host.max_freq_khz = SDMMC_FREQ_HIGHSPEED;

    /*
     * Four-bit SDR SD, not eight-bit MMC or SDIO.
     * Preserve the standard slot-aware deinit callback.
     */

    host.flags &= ~(SDMMC_HOST_FLAG_8BIT |
                    SDMMC_HOST_FLAG_DDR |
                    SDMMC_HOST_FLAG_ALLOC_ALIGNED_BUF);

    host.flags |= SDMMC_HOST_FLAG_1BIT |
                  SDMMC_HOST_FLAG_4BIT |
                  SDMMC_HOST_FLAG_DEINIT_ARG;

    host.pwr_ctrl_handle = s_power;
    host.dma_aligned_buffer = s_bounce;

    host.unaligned_multi_block_rw_max_chunk_size =
        SD_BOUNCE_SECTORS;

    /*
     * The Waveshare BSP 2.0.1 uses native slot 0 IO MUX.
     * Unspecified GPIO fields select the dedicated pins.
     * Match the BSP's electrical configuration.
     */

    const sdmmc_slot_config_t slot = {
        .cd = SDMMC_SLOT_NO_CD,
        .wp = SDMMC_SLOT_NO_WP,
        .width = 4,
        .flags = 0,
    };

    const esp_vfs_fat_mount_config_t mount = {
        .format_if_mount_failed = false,
        .max_files = 16,
        .allocation_unit_size = 16 * 1024,
        .disk_status_check_enable = false,
    };

    esp_vfs_fat_sdmmc_mount_result_t result = {0};
    sdmmc_card_t *card = NULL;

    err = esp_vfs_fat_sdmmc_mount_ex(
        SDCARD_MOUNT_POINT,
        &host,
        &slot,
        &mount,
        &card,
        &result);

    ESP_LOGI(TAG,
             "Mount state=%d stage=%d primary=0x%x rollback=0x%x",
             (int)result.state,
             (int)result.stage,
             result.mount_error,
             result.rollback_error);

    ESP_LOGI(TAG,
             "FatFs result=%d rollback=%d retained=0x%x uncertain=0x%x",
             result.mount_fresult,
             result.rollback_fresult,
             (unsigned)result.retained_resources,
             (unsigned)result.uncertain_resources);

    if (err == ESP_OK &&
        result.state == ESP_VFS_FAT_SDMMC_MOUNT_SUCCESS &&
        result.mount_error == ESP_OK &&
        result.rollback_error == ESP_OK &&
        result.retained_resources == 0 &&
        result.uncertain_resources == 0 &&
        result.retain_caller_resources &&
        card != NULL) {

        save_card_info(card);

        ESP_LOGI(TAG, "%s: %llu MB, %d-bit, %d kHz",
                 s_card_info.name,
                 (unsigned long long)
                     (s_card_info.capacity_bytes / (1024 * 1024)),
                 s_card_info.bus_width,
                 s_card_info.real_freq_khz);

        return publish_state(SDCARD_STATE_MOUNTED);
    }

    /*
     * Free external resources only after an unambiguous clean
     * failure. No caller-owned resource is released on uncertainty.
     */

    if (err != ESP_OK &&
        result.mount_error == err &&
        result.rollback_error == ESP_OK &&
        card == NULL &&
        !result.retain_caller_resources &&
        result.retained_resources == 0 &&
        result.uncertain_resources == 0 &&
        (result.state == ESP_VFS_FAT_SDMMC_MOUNT_NOT_STARTED ||
         result.state == ESP_VFS_FAT_SDMMC_MOUNT_FAILED_CLEAN)) {

        ESP_LOGW(TAG, "SD unavailable: %s",
                 esp_err_to_name(err));

        return report_clean_failure();
    }

    ESP_LOGE(TAG,
             "SD mount uncertain; LDO and DMA preserved");

    return publish_state(SDCARD_STATE_UNCERTAIN);
}


bool sdcard_info(sdcard_info_t *info)
{
    if (info == NULL ||
        sdcard_mount_state() != SDCARD_STATE_MOUNTED) {
        return false;
    }

    *info = s_card_info;

    return true;
}


bool sdcard_space(uint64_t *total, uint64_t *free_bytes)
{
    if (sdcard_mount_state() != SDCARD_STATE_MOUNTED) {
        return false;
    }

    return esp_vfs_fat_info(
        SDCARD_MOUNT_POINT, total, free_bytes) == ESP_OK;
}
