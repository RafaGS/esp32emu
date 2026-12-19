/*
 * SPDX-FileCopyrightText: 2017-2022 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include "diskio_impl.h"
#include "sdmmc_cmd.h"
#include "sd_protocol_defs.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Enable/disable SD card status checking
 *
 * @param pdrv   drive number
 * @param enable mock ff_sdmmc_status function (return 0)
 */
void ff_sdmmc_set_disk_status_check(BYTE pdrv, bool enable);

/**
 * Register SD/MMC diskio driver
 *
 * @param pdrv  drive number
 * @param card  pointer to sdmmc_card_t structure describing a card; card should be initialized before calling f_mount.
 */
void ff_diskio_register_sdmmc(unsigned char pdrv, sdmmc_card_t* card);

/*
 * Checked SDMMC lifecycle. Requires exclusive registry access
 * and no active DiskIO consumers.
 */
esp_err_t ff_diskio_register_sdmmc_checked(
    BYTE pdrv,
    sdmmc_card_t *card,
    const ff_diskio_impl_t **out_identity);

esp_err_t ff_diskio_unregister_sdmmc_checked(
    BYTE pdrv,
    const sdmmc_card_t *expected_card,
    const ff_diskio_impl_t *expected_identity);


/**
 * @brief Get the driver number corresponding to a card
 *
 * @param card The card to get its driver
 * @return Driver number to the card
 */
BYTE ff_diskio_get_pdrv_card(const sdmmc_card_t* card);

#ifdef __cplusplus
}
#endif
