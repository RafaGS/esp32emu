/*
 * SPDX-FileCopyrightText: 2015-2025 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "diskio_impl.h"
#include "ffconf.h"
#include "ff.h"
#include "sdmmc_cmd.h"
#include "esp_log.h"
#include "esp_compiler.h"

static sdmmc_card_t* s_cards[FF_VOLUMES] = { NULL };
static bool s_disk_status_check_en[FF_VOLUMES] = { };

static const char* TAG = "diskio_sdmmc";

//Check if SD/MMC card is present
static DSTATUS ff_sdmmc_card_available(BYTE pdrv)
{
    sdmmc_card_t* card = s_cards[pdrv];
    assert(card);
    esp_err_t err = sdmmc_get_status(card);
    if (unlikely(err != ESP_OK)) {
        ESP_LOGE(TAG, "Check status failed (0x%x)", err);
        return STA_NOINIT;
    }
    return 0;
}

/**
*   ff_sdmmc_status() and ff_sdmmc_initialize() return STA_NOINIT when sdmmc_get_status()
*   fails. This error value is checked throughout the FATFS code.
*   Both functions return 0 on success.
*/
static DSTATUS ff_sdmmc_initialize (BYTE pdrv)
{
    return ff_sdmmc_card_available(pdrv);
}

static DSTATUS ff_sdmmc_status(BYTE pdrv)
{
    if (s_disk_status_check_en[pdrv]) {
        return ff_sdmmc_card_available(pdrv);
    }
    return 0;
}

static DRESULT ff_sdmmc_read (BYTE pdrv, BYTE* buff, DWORD sector, UINT count)
{
    sdmmc_card_t* card = s_cards[pdrv];
    assert(card);
    esp_err_t err = sdmmc_read_sectors(card, buff, sector, count);
    if (unlikely(err != ESP_OK)) {
        ESP_LOGE(TAG, "sdmmc_read_blocks failed (0x%x)", err);
        return RES_ERROR;
    }
    return RES_OK;
}

static DRESULT ff_sdmmc_write (BYTE pdrv, const BYTE* buff, DWORD sector, UINT count)
{
    sdmmc_card_t* card = s_cards[pdrv];
    assert(card);
    esp_err_t err = sdmmc_write_sectors(card, buff, sector, count);
    if (unlikely(err != ESP_OK)) {
        ESP_LOGE(TAG, "sdmmc_write_blocks failed (0x%x)", err);
        return RES_ERROR;
    }
    return RES_OK;
}

#if FF_USE_TRIM
static DRESULT ff_sdmmc_trim (BYTE pdrv, DWORD start_sector, DWORD sector_count)
{
    sdmmc_card_t* card = s_cards[pdrv];
    assert(card);
    sdmmc_erase_arg_t arg;

    arg = sdmmc_can_discard(card) == ESP_OK ? SDMMC_DISCARD_ARG : SDMMC_ERASE_ARG;
    esp_err_t err = sdmmc_erase_sectors(card, start_sector, sector_count, arg);
    if (unlikely(err != ESP_OK)) {
        ESP_LOGE(TAG, "sdmmc_erase_sectors failed (%d)", err);
        return RES_ERROR;
    }
    return RES_OK;
}
#endif //FF_USE_TRIM

static DRESULT ff_sdmmc_ioctl (BYTE pdrv, BYTE cmd, void* buff)
{
    sdmmc_card_t* card = s_cards[pdrv];
    assert(card);
    switch(cmd) {
        case CTRL_SYNC:
            return RES_OK;
        case GET_SECTOR_COUNT:
            *((DWORD*) buff) = card->csd.capacity;
            return RES_OK;
        case GET_SECTOR_SIZE:
            *((WORD*) buff) = card->csd.sector_size;
            return RES_OK;
        case GET_BLOCK_SIZE:
            return RES_ERROR;
#if FF_USE_TRIM
        case CTRL_TRIM:
#if CONFIG_IDF_TARGET_ESP32P4
            /*
             * Waveshare baseline: TRIM is advisory and disabled
             * on native SDMMC slot 0. Never issue CMD38 here.
             */
            if (!(card->host.flags & SDMMC_HOST_FLAG_SPI) &&
                card->host.slot == 0) {
                return RES_PARERR;
            }
#endif
            if (sdmmc_can_trim(card) != ESP_OK) {
                return RES_PARERR;
            }
            return ff_sdmmc_trim (pdrv, *((DWORD*)buff), //start_sector
                    (*((DWORD*)buff + 1) - *((DWORD*)buff) + 1)); //sector_count
#endif //FF_USE_TRIM
    }
    return RES_ERROR;
}

void ff_sdmmc_set_disk_status_check(BYTE pdrv, bool enable)
{
    s_disk_status_check_en[pdrv] = enable;
}

static const ff_diskio_impl_t sdmmc_impl = {
    .init = &ff_sdmmc_initialize,
    .status = &ff_sdmmc_status,
    .read = &ff_sdmmc_read,
    .write = &ff_sdmmc_write,
    .ioctl = &ff_sdmmc_ioctl
};

void ff_diskio_register_sdmmc(BYTE pdrv, sdmmc_card_t* card)
{
    s_cards[pdrv] = card;
    s_disk_status_check_en[pdrv] = false;
    ff_diskio_register(pdrv, &sdmmc_impl);
}

esp_err_t ff_diskio_register_sdmmc_checked(
    BYTE pdrv,
    sdmmc_card_t *card,
    const ff_diskio_impl_t **out_identity)
{
    if (out_identity == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    *out_identity = NULL;

    if (pdrv >= FF_VOLUMES || card == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    if (s_cards[pdrv] != NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    /* A card must not be registered on two physical drives. */
    for (BYTE i = 0; i < FF_VOLUMES; ++i) {
        if (s_cards[i] == card) {
            return ESP_ERR_INVALID_STATE;
        }
    }

    const ff_diskio_impl_t *identity = NULL;

    esp_err_t err = ff_diskio_register_checked(
        pdrv, &sdmmc_impl, &identity);

    if (err != ESP_OK) {
        return err;
    }

    /*
     * No fallible operation follows generic registration.
     * Exclusive lifecycle prevents access before publication
     * of the SDMMC card reference.
     */
    s_cards[pdrv] = card;
    s_disk_status_check_en[pdrv] = false;
    *out_identity = identity;

    return ESP_OK;
}

esp_err_t ff_diskio_unregister_sdmmc_checked(
    BYTE pdrv,
    const sdmmc_card_t *expected_card,
    const ff_diskio_impl_t *expected_identity)
{
    if (pdrv >= FF_VOLUMES ||
        expected_card == NULL ||
        expected_identity == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    if (s_cards[pdrv] != expected_card) {
        return ESP_ERR_INVALID_STATE;
    }

    esp_err_t err = ff_diskio_check_identity(
        pdrv, expected_identity);

    if (err != ESP_OK) {
        return err;
    }

    /*
     * Both identities have been checked. No concurrent
     * registry changes or DiskIO consumers are permitted.
     */
    err = ff_diskio_unregister_checked(
        pdrv, expected_identity);

    if (err != ESP_OK) {
        return err;
    }

    s_cards[pdrv] = NULL;
    s_disk_status_check_en[pdrv] = false;

    return ESP_OK;
}

BYTE ff_diskio_get_pdrv_card(const sdmmc_card_t* card)
{
    if (card == NULL) {
        return FF_DRV_NOT_USED;
    }

    for (int i = 0; i < FF_VOLUMES; i++) {
        if (card == s_cards[i]) {
            return i;
        }
    }
    return 0xff;
}
