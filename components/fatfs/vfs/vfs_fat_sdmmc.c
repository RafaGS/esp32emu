/*
 * SPDX-FileCopyrightText: 2015-2024 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdlib.h>
#include <string.h>
#include "esp_check.h"
#include "esp_log.h"
#include "esp_vfs.h"
#include "esp_vfs_fat.h"
#include "vfs_fat_internal.h"
#include "driver/sdspi_host.h"
#include "sdmmc_cmd.h"
#include "diskio_impl.h"
#include "diskio_sdmmc.h"
#include "soc/soc_caps.h"
#include "sd_protocol_defs.h"

#if SOC_SDMMC_HOST_SUPPORTED
#include "driver/sdmmc_host.h"
#endif

static const char* TAG = "vfs_fat_sdmmc";

#define CHECK_EXECUTE_RESULT(err, str) do { \
    if ((err) !=ESP_OK) { \
        ESP_LOGE(TAG, str" (0x%x).", err); \
        goto cleanup; \
    } \
    } while(0)

static vfs_fat_sd_ctx_t *s_ctx[FF_VOLUMES] = {};

/*
 * A failed transaction with unconfirmed cleanup.
 * Never overwrite or expose this context to legacy lifecycle APIs.
 */
static vfs_fat_sd_ctx_t *s_failed_ctx;

static bool sd_tx_lifecycle_blocked(void)
{
    if (s_failed_ctx != NULL) {
        return true;
    }

    for (unsigned i = 0; i < FF_VOLUMES; ++i) {
        if (s_ctx[i] != NULL && s_ctx[i]->transactional) {
            return true;
        }
    }

    return false;
}
/**
 * This `s_saved_ctx_id` is only used by `esp_vfs_fat_sdmmc_unmount`, which is deprecated.
 * This variable together with `esp_vfs_fat_sdmmc_unmount` should be removed in next major version
 */
static uint32_t s_saved_ctx_id = FF_VOLUMES;

static void call_host_deinit(const sdmmc_host_t *host_config);
static esp_err_t partition_card(const esp_vfs_fat_mount_config_t *mount_config,
                                const char *drv, sdmmc_card_t *card, BYTE pdrv);

static bool s_get_context_id_by_card(const sdmmc_card_t *card, uint32_t *out_id)
{
    vfs_fat_sd_ctx_t *p_ctx = NULL;
    for (int i = 0; i < FF_VOLUMES; i++) {
        p_ctx = s_ctx[i];
        if (p_ctx) {
            if (p_ctx->card == card) {
                *out_id = i;
                return true;
            }
        }
    }
    return false;
}

static uint32_t s_get_unused_context_id(void)
{
    for (uint32_t i = 0; i < FF_VOLUMES; i++) {
        if (!s_ctx[i]) {
            return i;
        }
    }
    return FF_VOLUMES;
}

vfs_fat_sd_ctx_t* get_vfs_fat_get_sd_ctx(const sdmmc_card_t *card)
{
    uint32_t id = FF_VOLUMES;
    if (s_get_context_id_by_card(card, &id)) {
        return s_ctx[id];
    }
    return NULL;
}

static esp_err_t mount_prepare_mem(const char *base_path,
        BYTE *out_pdrv,
        char **out_dup_path,
        sdmmc_card_t** out_card)
{
    esp_err_t err = ESP_OK;
    char* dup_path = NULL;
    sdmmc_card_t* card = NULL;

    // connect SDMMC driver to FATFS
    BYTE pdrv = FF_DRV_NOT_USED;
    if (ff_diskio_get_drive(&pdrv) != ESP_OK || pdrv == FF_DRV_NOT_USED) {
        ESP_LOGD(TAG, "the maximum count of volumes is already mounted");
        return ESP_ERR_NO_MEM;
    }

    // not using ff_memalloc here, as allocation in internal RAM is preferred
    card = (sdmmc_card_t*)malloc(sizeof(sdmmc_card_t));
    if (card == NULL) {
        ESP_LOGD(TAG, "could not locate new sdmmc_card_t");
        err = ESP_ERR_NO_MEM;
        goto cleanup;
    }

    dup_path = strdup(base_path);
    if(!dup_path){
        ESP_LOGD(TAG, "could not copy base_path");
        err = ESP_ERR_NO_MEM;
        goto cleanup;
    }

    *out_card = card;
    *out_pdrv = pdrv;
    *out_dup_path = dup_path;
    return ESP_OK;
cleanup:
    free(card);
    free(dup_path);
    return err;
}

static esp_err_t s_f_mount(sdmmc_card_t *card, FATFS *fs, const char *drv, uint8_t pdrv, const esp_vfs_fat_mount_config_t *mount_config, vfs_fat_x_ctx_flags_t *out_flags)
{
    esp_err_t err = ESP_OK;
    FRESULT res = f_mount(fs, drv, 1);
    if (res != FR_OK) {
        err = ESP_FAIL;
        ESP_LOGW(TAG, "failed to mount card (%d)", res);

        bool need_mount_again = (res == FR_NO_FILESYSTEM || res == FR_INT_ERR) && mount_config->format_if_mount_failed;
        if (!need_mount_again) {
            return ESP_FAIL;
        }

        err = partition_card(mount_config, drv, card, pdrv);
        if (err != ESP_OK) {
            return err;
        }

        if (out_flags) {
            *out_flags |= FORMATTED_DURING_LAST_MOUNT; // set flag
        }

        ESP_LOGW(TAG, "mounting again");
        res = f_mount(fs, drv, 1);
        if (res != FR_OK) {
            err = ESP_FAIL;
            ESP_LOGD(TAG, "f_mount failed after formatting (%d)", res);
            return err;
        }
    } else {
        if (out_flags) {
            *out_flags  &= ~FORMATTED_DURING_LAST_MOUNT; // reset flag
        }
    }

    return ESP_OK;
}

static esp_err_t mount_to_vfs_fat(const esp_vfs_fat_mount_config_t *mount_config, sdmmc_card_t *card, uint8_t pdrv,
                                  const char *base_path, FATFS **out_fs, vfs_fat_x_ctx_flags_t *out_flags)
{
    FATFS *fs = NULL;
    esp_err_t err;
    ff_diskio_register_sdmmc(pdrv, card);
    ff_sdmmc_set_disk_status_check(pdrv, mount_config->disk_status_check_enable);
    ESP_LOGD(TAG, "using pdrv=%i", pdrv);
    char drv[3] = {(char)('0' + pdrv), ':', 0};

    // connect FATFS to VFS
    esp_vfs_fat_conf_t conf = {
        .base_path = base_path,
        .fat_drive = drv,
        .max_files = mount_config->max_files,
    };
    err = esp_vfs_fat_register_cfg(&conf, &fs);
    *out_fs = fs;
    if (err == ESP_ERR_INVALID_STATE) {
        // it's okay, already registered with VFS
    } else if (err != ESP_OK) {
        ESP_LOGD(TAG, "esp_vfs_fat_register_cfg failed 0x(%x)", err);
        goto fail;
    }

    // Try to mount partition
    err = s_f_mount(card, fs, drv, pdrv, mount_config, out_flags);
    if (err != ESP_OK) {
        goto fail;
    }
    return ESP_OK;

fail:
    if (fs) {
        f_mount(NULL, drv, 0);
    }
    esp_vfs_fat_unregister_path(base_path);
    ff_diskio_unregister(pdrv);
    return err;
}

static esp_err_t partition_card(const esp_vfs_fat_mount_config_t *mount_config,
                                const char *drv, sdmmc_card_t *card, BYTE pdrv)
{
    FRESULT res = FR_OK;
    esp_err_t err;
    const size_t workbuf_size = 4096;
    void* workbuf = NULL;
    ESP_LOGW(TAG, "partitioning card");

    workbuf = ff_memalloc(workbuf_size);
    if (workbuf == NULL) {
        return ESP_ERR_NO_MEM;
    }

    LBA_t plist[] = {100, 0, 0, 0};
    res = f_fdisk(pdrv, plist, workbuf);
    if (res != FR_OK) {
        err = ESP_FAIL;
        ESP_LOGD(TAG, "f_fdisk failed (%d)", res);
        goto fail;
    }
    size_t alloc_unit_size = esp_vfs_fat_get_allocation_unit_size(
                card->csd.sector_size,
                mount_config->allocation_unit_size);
    ESP_LOGW(TAG, "formatting card, allocation unit size=%d", alloc_unit_size);
    const MKFS_PARM opt = {(BYTE)FM_ANY, (mount_config->use_one_fat ? 1 : 2), 0, 0, alloc_unit_size};
    res = f_mkfs(drv, &opt, workbuf, workbuf_size);
    if (res != FR_OK) {
        err = ESP_FAIL;
        ESP_LOGD(TAG, "f_mkfs failed (%d)", res);
        goto fail;
    }

    free(workbuf);
    return ESP_OK;
fail:
    free(workbuf);
    return err;
}

#if SOC_SDMMC_HOST_SUPPORTED

#define SD_RES(x) ESP_VFS_FAT_SDMMC_RES_##x
#define SD_STAGE(x) ESP_VFS_FAT_SDMMC_STAGE_##x
#define SD_STATE(x) ESP_VFS_FAT_SDMMC_MOUNT_##x

static esp_vfs_fat_sdmmc_mount_result_t sd_tx_new_result(void)
{
    return (esp_vfs_fat_sdmmc_mount_result_t) {
        .state = SD_STATE(NOT_STARTED),
        .stage = SD_STAGE(PREFLIGHT),
        .mount_error = ESP_OK,
        .rollback_error = ESP_OK,
        .mount_fresult = -1,
        .rollback_fresult = -1,
    };
}

static esp_err_t sd_tx_preflight(
    const char *base_path,
    const sdmmc_host_t *host,
    const void *slot_config,
    const esp_vfs_fat_mount_config_t *mount,
    BYTE *out_drive,
    uint32_t *out_ctx_id)
{
    if (base_path == NULL ||
        host == NULL ||
        slot_config == NULL ||
        mount == NULL ||
        mount->max_files <= 0 ||
        mount->format_if_mount_failed) {
        return ESP_ERR_INVALID_ARG;
    }

    /*
     * Baseline A: native slot 0.
     * Reject custom/no-op host lifecycle callbacks.
     * External DMA storage must remain caller-owned.
     */
    if (host->slot != SDMMC_HOST_SLOT_0 ||
        host->init != sdmmc_host_init ||
        !(host->flags & SDMMC_HOST_FLAG_DEINIT_ARG) ||
        host->deinit_p != sdmmc_host_deinit_slot ||
        (host->flags & SDMMC_HOST_FLAG_SPI) ||
        (host->flags & SDMMC_HOST_FLAG_ALLOC_ALIGNED_BUF)) {
        return ESP_ERR_NOT_SUPPORTED;
    }

    /*
     * Baseline A permits only one SD lifecycle at a time.
     * Other storage subsystems require their own exclusion contract.
     */
    for (unsigned i = 0; i < FF_VOLUMES; ++i) {
        if (s_ctx[i] != NULL) {
            return ESP_ERR_INVALID_STATE;
        }
    }

    uint32_t ctx_id = s_get_unused_context_id();

    if (ctx_id >= FF_VOLUMES) {
        return ESP_ERR_NO_MEM;
    }

    BYTE drive = FF_DRV_NOT_USED;
    esp_err_t err = ff_diskio_get_drive(&drive);

    if (err != ESP_OK) {
        return err == ESP_ERR_NOT_FOUND ? ESP_ERR_NO_MEM : err;
    }

    if (drive >= FF_VOLUMES || drive > 9) {
        return ESP_ERR_INVALID_STATE;
    }

#if FF_MULTI_PARTITION
    /*
     * The selected logical drive must map to the same physical
     * drive, with automatic partition discovery and no aliases.
     */
    if (VolToPart[drive].pd != drive ||
        VolToPart[drive].pt != 0) {
        return ESP_ERR_NOT_SUPPORTED;
    }

    for (unsigned i = 0; i < FF_VOLUMES; ++i) {
        if (i != drive && VolToPart[i].pd == drive) {
            return ESP_ERR_NOT_SUPPORTED;
        }
    }
#endif

    FATFS *registered = NULL;

    if (ff_get_registered_fs(drive, &registered) != FR_OK ||
        registered != NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    char drv[3] = { (char)('0' + drive), ':', 0 };

    const esp_vfs_fat_conf_t conf = {
        .base_path = base_path,
        .fat_drive = drv,
        .max_files = (size_t)mount->max_files,
    };

    err = esp_vfs_fat_check_register_cfg(&conf);

    if (err != ESP_OK) {
        return err;
    }

    *out_drive = drive;
    *out_ctx_id = ctx_id;

    return ESP_OK;
}


/*
 * Record the first cleanup failure and retain the dependency chain.
 */
static bool sd_tx_rollback_fault(
    vfs_fat_sd_ctx_t *ctx,
    uint32_t resources,
    esp_err_t err)
{
    ctx->uncertain |= resources;

    if (ctx->result.rollback_error == ESP_OK) {
        ctx->result.rollback_error = err;
    }

    return false;
}


/*
 * Strict reverse-order cleanup.
 * No dependent resource is released after an uncertain withdrawal.
 */
static bool sd_tx_rollback(vfs_fat_sd_ctx_t *ctx)
{
    if (ctx->uncertain != 0) {
        return false;
    }

    char drv[3] = { (char)('0' + ctx->ldrv), ':', 0 };
    esp_err_t err;

    if (ctx->acquired & SD_RES(VOLUME)) {
        FATFS *registered = NULL;

        if (ff_get_registered_fs(ctx->ldrv, &registered) != FR_OK ||
            registered != ctx->fs) {
            return sd_tx_rollback_fault(
                ctx, SD_RES(VOLUME), ESP_ERR_INVALID_STATE);
        }

        FRESULT fr = f_mount(NULL, drv, 0);
        ctx->result.rollback_fresult = fr;

        if (fr != FR_OK) {
            return sd_tx_rollback_fault(
                ctx, SD_RES(VOLUME), ESP_FAIL);
        }

        if (ff_get_registered_fs(ctx->ldrv, &registered) != FR_OK ||
            registered != NULL) {
            return sd_tx_rollback_fault(
                ctx, SD_RES(VOLUME), ESP_ERR_INVALID_STATE);
        }

        ctx->acquired &= ~SD_RES(VOLUME);
    }

    if (ctx->acquired & SD_RES(VFS)) {
        err = esp_vfs_fat_unregister_checked(
            ctx->base_path, ctx->fs);

        if (err != ESP_OK) {
            return sd_tx_rollback_fault(ctx, SD_RES(VFS), err);
        }

        ctx->fs = NULL;
        ctx->acquired &= ~SD_RES(VFS);
    }

    if (ctx->acquired & SD_RES(DISKIO)) {
        err = ff_diskio_unregister_sdmmc_checked(
            ctx->pdrv, ctx->card, ctx->diskio_identity);

        if (err != ESP_OK) {
            return sd_tx_rollback_fault(ctx, SD_RES(DISKIO), err);
        }

        ctx->diskio_identity = NULL;
        ctx->acquired &= ~SD_RES(DISKIO);
    }

    /*
     * This baseline exclusively owns the native host.
     * Only a confirmed successful host+slot initialization
     * permits the paired slot deinitialization.
     */
    if (ctx->acquired & (SD_RES(HOST) | SD_RES(SLOT))) {
        const uint32_t hw = SD_RES(HOST) | SD_RES(SLOT);

        if ((ctx->acquired & hw) != hw) {
            return sd_tx_rollback_fault(
                ctx, hw, ESP_ERR_INVALID_STATE);
        }

        err = ctx->host_config.deinit_p(ctx->host_config.slot);

        if (err != ESP_OK) {
            return sd_tx_rollback_fault(ctx, hw, err);
        }

        ctx->acquired &= ~hw;
    }

    if (ctx->acquired & SD_RES(PATH)) {
        free(ctx->base_path);
        ctx->base_path = NULL;
        ctx->acquired &= ~SD_RES(PATH);
    }

    if (ctx->acquired & SD_RES(CARD)) {
        free(ctx->card);
        ctx->card = NULL;
        ctx->acquired &= ~SD_RES(CARD);
    }

    if (ctx->acquired != SD_RES(CONTEXT)) {
        return sd_tx_rollback_fault(
            ctx, ctx->acquired, ESP_ERR_INVALID_STATE);
    }

    ctx->acquired = 0;
    return true;
}


static esp_err_t sd_tx_finish_failure(
    vfs_fat_sd_ctx_t *ctx,
    esp_err_t err,
    esp_vfs_fat_sdmmc_mount_result_t *out_result)
{
    ctx->result.mount_error = err;

    if (sd_tx_rollback(ctx)) {
        ctx->result.state = SD_STATE(FAILED_CLEAN);
        ctx->result.retained_resources = 0;
        ctx->result.uncertain_resources = 0;
        ctx->result.retain_caller_resources = false;

        *out_result = ctx->result;
        free(ctx);
    } else {
        ctx->result.state = SD_STATE(FAILED_UNCERTAIN);
        ctx->result.retained_resources =
            ctx->acquired | ctx->uncertain;
        ctx->result.uncertain_resources = ctx->uncertain;
        ctx->result.retain_caller_resources = true;

        s_failed_ctx = ctx;
        *out_result = ctx->result;

        ESP_LOGE(TAG,
                 "SDMMC cleanup uncertain; resources preserved");
    }

    return err;
}


esp_err_t esp_vfs_fat_sdmmc_mount_ex(
    const char *base_path,
    const sdmmc_host_t *host_config,
    const void *slot_config,
    const esp_vfs_fat_mount_config_t *mount_config,
    sdmmc_card_t **out_card,
    esp_vfs_fat_sdmmc_mount_result_t *out_result)
{
    if (out_card != NULL) {
        *out_card = NULL;
    }

    if (out_result == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    *out_result = sd_tx_new_result();

    /*
     * No retry over retained resources.
     * Conservatively forbid release of backing storage.
     */
    if (s_failed_ctx != NULL) {
        out_result->state = SD_STATE(FAILED_UNCERTAIN);
        out_result->mount_error = ESP_ERR_INVALID_STATE;
        out_result->retained_resources =
            s_failed_ctx->result.retained_resources;
        out_result->uncertain_resources =
            s_failed_ctx->result.uncertain_resources;
        out_result->retain_caller_resources = true;

        return ESP_ERR_INVALID_STATE;
    }

    BYTE drive;
    uint32_t ctx_id;

    esp_err_t err = sd_tx_preflight(
        base_path, host_config, slot_config, mount_config,
        &drive, &ctx_id);

    if (err != ESP_OK) {
        out_result->mount_error = err;
        return err;
    }

    out_result->stage = SD_STAGE(ALLOCATE);

    vfs_fat_sd_ctx_t *ctx = calloc(1, sizeof(*ctx));

    if (ctx == NULL) {
        out_result->state = SD_STATE(FAILED_CLEAN);
        out_result->mount_error = ESP_ERR_NO_MEM;
        return ESP_ERR_NO_MEM;
    }

    ctx->transactional = true;
    ctx->pdrv = drive;
    ctx->ldrv = drive;
    ctx->ctx_id = ctx_id;
    ctx->host_config = *host_config;
    ctx->mount_config = *mount_config;
    ctx->result = *out_result;

    ctx->acquired = SD_RES(CONTEXT);
    ctx->attempted = SD_RES(CONTEXT);

    ctx->attempted |= SD_RES(CARD);
    ctx->card = calloc(1, sizeof(*ctx->card));

    if (ctx->card == NULL) {
        err = ESP_ERR_NO_MEM;
        goto fail;
    }

    ctx->acquired |= SD_RES(CARD);

    ctx->attempted |= SD_RES(PATH);
    ctx->base_path = strdup(base_path);

    if (ctx->base_path == NULL) {
        err = ESP_ERR_NO_MEM;
        goto fail;
    }

    ctx->acquired |= SD_RES(PATH);

    /*
     * Hardware acquisition starts only after all cheap checks
     * and transaction-owned allocations have succeeded.
     */
    ctx->result.stage = SD_STAGE(HOST_INIT);
    ctx->attempted |= SD_RES(HOST);

    err = ctx->host_config.init();

    if (err != ESP_OK) {
        ctx->uncertain |= SD_RES(HOST);
        goto fail;
    }

    ctx->acquired |= SD_RES(HOST);

    ctx->result.stage = SD_STAGE(SLOT_INIT);
    ctx->attempted |= SD_RES(SLOT);

    err = sdmmc_host_init_slot(
        ctx->host_config.slot,
        (const sdmmc_slot_config_t *)slot_config);

    if (err != ESP_OK) {
        ctx->uncertain |= SD_RES(SLOT);
        goto fail;
    }

    ctx->acquired |= SD_RES(SLOT);

    ctx->result.stage = SD_STAGE(CARD_INIT);

    err = sdmmc_card_init(&ctx->host_config, ctx->card);

    if (err != ESP_OK) {
        goto fail;
    }

    ctx->result.stage = SD_STAGE(DISKIO_REGISTER);
    ctx->attempted |= SD_RES(DISKIO);

    err = ff_diskio_register_sdmmc_checked(
        ctx->pdrv, ctx->card, &ctx->diskio_identity);

    if (err != ESP_OK) {
        goto fail;
    }

    ctx->acquired |= SD_RES(DISKIO);

    if (ctx->diskio_identity == NULL) {
        ctx->uncertain |= SD_RES(DISKIO);
        err = ESP_ERR_INVALID_STATE;
        goto fail;
    }

    ff_sdmmc_set_disk_status_check(
        ctx->pdrv, ctx->mount_config.disk_status_check_enable);

    char drv[3] = { (char)('0' + ctx->ldrv), ':', 0 };

    const esp_vfs_fat_conf_t conf = {
        .base_path = ctx->base_path,
        .fat_drive = drv,
        .max_files = (size_t)ctx->mount_config.max_files,
    };

    ctx->result.stage = SD_STAGE(VFS_REGISTER);
    ctx->attempted |= SD_RES(VFS);

    err = esp_vfs_fat_register_checked(&conf, &ctx->fs);

    if (err != ESP_OK) {
        goto fail;
    }

    ctx->acquired |= SD_RES(VFS);

    if (ctx->fs == NULL) {
        ctx->uncertain |= SD_RES(VFS);
        err = ESP_ERR_INVALID_STATE;
        goto fail;
    }

    ctx->result.stage = SD_STAGE(FAT_MOUNT);

    FATFS *registered = NULL;

    /*
     * Never invoke f_mount over a foreign logical registration.
     */
    if (ff_get_registered_fs(ctx->ldrv, &registered) != FR_OK ||
        registered != NULL) {
        ctx->uncertain |= SD_RES(VOLUME);
        err = ESP_ERR_INVALID_STATE;
        goto fail;
    }

    ctx->attempted |= SD_RES(VOLUME);

    /*
     * Direct mount only: no partitioning or formatting fallback.
     */
    FRESULT fr = f_mount(ctx->fs, drv, 1);
    ctx->result.mount_fresult = fr;

    /*
     * f_mount may have registered the object even when the
     * actual media mount failed.
     */
    FRESULT query = ff_get_registered_fs(ctx->ldrv, &registered);

    if (query != FR_OK ||
        (registered != NULL && registered != ctx->fs)) {
        ctx->uncertain |= SD_RES(VOLUME);
        err = fr == FR_OK ? ESP_ERR_INVALID_STATE : ESP_FAIL;
        goto fail;
    }

    if (registered == ctx->fs) {
        ctx->acquired |= SD_RES(VOLUME);
    }

    if (fr != FR_OK) {
        err = ESP_FAIL;
        goto fail;
    }

    if (registered != ctx->fs) {
        ctx->uncertain |= SD_RES(VOLUME);
        err = ESP_ERR_INVALID_STATE;
        goto fail;
    }

    /*
     * Commit: no fallible allocation follows publication.
     */
    ctx->result.stage = SD_STAGE(PUBLISH);

    if (ctx->ctx_id >= FF_VOLUMES ||
        s_ctx[ctx->ctx_id] != NULL) {
        err = ESP_ERR_INVALID_STATE;
        goto fail;
    }

    ctx->result.state = SD_STATE(SUCCESS);
    ctx->result.mount_error = ESP_OK;
    ctx->result.retain_caller_resources = true;

    s_ctx[ctx->ctx_id] = ctx;
    s_saved_ctx_id = ctx->ctx_id;

    if (out_card != NULL) {
        *out_card = ctx->card;
    }

    *out_result = ctx->result;
    return ESP_OK;

fail:
    return sd_tx_finish_failure(ctx, err, out_result);
}


/*
 * Legacy native wrapper.
 *
 * It cannot return the external backing-storage lifetime decision.
 * Refuse such callers before starting a transaction. The Waveshare
 * runtime must migrate to mount_ex before using LDO/DMA resources.
 */
esp_err_t esp_vfs_fat_sdmmc_mount(
    const char *base_path,
    const sdmmc_host_t *host_config,
    const void *slot_config,
    const esp_vfs_fat_mount_config_t *mount_config,
    sdmmc_card_t **out_card)
{
    if (out_card != NULL) {
        *out_card = NULL;
    }

    if (host_config != NULL &&
        (host_config->pwr_ctrl_handle != NULL ||
         host_config->dma_aligned_buffer != NULL)) {
        ESP_LOGE(TAG, "External SD resources require mount_ex");
        return ESP_ERR_NOT_SUPPORTED;
    }

    esp_vfs_fat_sdmmc_mount_result_t result;

    esp_err_t err = esp_vfs_fat_sdmmc_mount_ex(
        base_path, host_config, slot_config, mount_config,
        out_card, &result);

    if (err != ESP_OK) {
        ESP_LOGW(TAG,
                 "Native SD mount failed: state=%d stage=%d error=0x%x",
                 (int)result.state, (int)result.stage, err);
    }

    return err;
}

#undef SD_RES
#undef SD_STAGE
#undef SD_STATE

#endif

static esp_err_t init_sdspi_host(int slot, const void *slot_config, int *out_slot)
{
    esp_err_t err = sdspi_host_init_device((const sdspi_device_config_t*)slot_config, out_slot);
    if (err != ESP_OK) {
        ESP_LOGE(TAG,
"Failed to attach sdspi device onto an SPI bus (rc=0x%x), please initialize the \
bus first and check the device parameters."
            , err);
    }
    return err;
}

esp_err_t esp_vfs_fat_sdspi_mount(const char* base_path,
                                  const sdmmc_host_t* host_config_input,
                                  const sdspi_device_config_t* slot_config,
                                  const esp_vfs_fat_mount_config_t* mount_config,
                                  sdmmc_card_t** out_card)
{
    if (sd_tx_lifecycle_blocked()) {
        if (out_card != NULL) {
            *out_card = NULL;
        }
        return ESP_ERR_INVALID_STATE;
    }

    const sdmmc_host_t* host_config = host_config_input;
    esp_err_t err;
    vfs_fat_sd_ctx_t *ctx = NULL;
    uint32_t ctx_id = FF_VOLUMES;
    FATFS *fs = NULL;
    int card_handle = -1;   //uninitialized
    bool host_inited = false;
    BYTE pdrv = FF_DRV_NOT_USED;
    sdmmc_card_t* card = NULL;
    char* dup_path = NULL;

    err = mount_prepare_mem(base_path, &pdrv, &dup_path, &card);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "mount_prepare failed");
        return err;
    }

    //the init() function is usually empty, doesn't require any deinit to revert it
    err = (*host_config->init)();
    CHECK_EXECUTE_RESULT(err, "host init failed");

    err = init_sdspi_host(host_config->slot, slot_config, &card_handle);
    CHECK_EXECUTE_RESULT(err, "slot init failed");
    //Set `host_inited` to true to indicate that host_config->deinit() needs
    //to be called to revert `init_sdspi_host`
    host_inited = true;

    /*
     * The `slot` argument inside host_config should be replaced by the SD SPI handled returned
     * above. But the input pointer is const, so create a new variable.
     */
    sdmmc_host_t new_config;
    if (card_handle != host_config->slot) {
        new_config = *host_config_input;
        host_config = &new_config;
        new_config.slot = card_handle;
    }

    // probe and initialize card
    err = sdmmc_card_init(host_config, card);
    CHECK_EXECUTE_RESULT(err, "sdmmc_card_init failed");

    vfs_fat_x_ctx_flags_t flags = 0;

    err = mount_to_vfs_fat(mount_config, card, pdrv, dup_path, &fs, &flags);
    CHECK_EXECUTE_RESULT(err, "mount_to_vfs failed");

    if (out_card != NULL) {
        *out_card = card;
    }
    //For deprecation backward compatibility
    if (s_saved_ctx_id == FF_VOLUMES) {
        s_saved_ctx_id = 0;
    }

    ctx = calloc(1, sizeof(vfs_fat_sd_ctx_t));
    if (!ctx) {
        CHECK_EXECUTE_RESULT(ESP_ERR_NO_MEM, "no mem");
    }
    ctx->pdrv = pdrv;
    memcpy(&ctx->mount_config, mount_config, sizeof(esp_vfs_fat_mount_config_t));
    ctx->card = card;
    ctx->base_path = dup_path;
    ctx->fs = fs;
    ctx->flags = flags;
    ctx_id = s_get_unused_context_id();
    assert(ctx_id != FF_VOLUMES);
    s_ctx[ctx_id] = ctx;

    return ESP_OK;

cleanup:
    if (host_inited) {
        call_host_deinit(host_config);
    }
    free(card);
    free(dup_path);
    return err;
}

static void call_host_deinit(const sdmmc_host_t *host_config)
{
    if (host_config->flags & SDMMC_HOST_FLAG_DEINIT_ARG) {
        host_config->deinit_p(host_config->slot);
    } else {
        host_config->deinit();
    }
}

static esp_err_t unmount_card_core(const char *base_path, sdmmc_card_t *card)
{
    BYTE pdrv = ff_diskio_get_pdrv_card(card);
    if (pdrv == 0xff) {
        return ESP_ERR_INVALID_ARG;
    }

    // unmount
    char drv[3] = {(char)('0' + pdrv), ':', 0};
    f_mount(0, drv, 0);
    // release SD driver
    ff_diskio_unregister(pdrv);

    call_host_deinit(&card->host);
    free(card);

    esp_err_t err = esp_vfs_fat_unregister_path(base_path);
    return err;
}

esp_err_t esp_vfs_fat_sdmmc_unmount(void)
{
    if (sd_tx_lifecycle_blocked()) {
        return ESP_ERR_NOT_SUPPORTED;
    }

    if (s_saved_ctx_id >= FF_VOLUMES ||
        s_ctx[s_saved_ctx_id] == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    esp_err_t err = unmount_card_core(s_ctx[s_saved_ctx_id]->base_path, s_ctx[s_saved_ctx_id]->card);
    free(s_ctx[s_saved_ctx_id]);
    s_ctx[s_saved_ctx_id] = NULL;
    s_saved_ctx_id = FF_VOLUMES;
    return err;
}

esp_err_t esp_vfs_fat_sdcard_unmount(const char *base_path, sdmmc_card_t *card)
{
    if (sd_tx_lifecycle_blocked()) {
        return ESP_ERR_NOT_SUPPORTED;
    }

    uint32_t id = FF_VOLUMES;
    bool found = s_get_context_id_by_card(card, &id);
    if (!found) {
        return ESP_ERR_INVALID_ARG;
    }
    free(s_ctx[id]->base_path);
    s_ctx[id]->base_path = NULL;
    free(s_ctx[id]);
    s_ctx[id] = NULL;

    esp_err_t err = unmount_card_core(base_path, card);

    return err;
}

esp_err_t esp_vfs_fat_sdcard_format_cfg(const char *base_path, sdmmc_card_t *card, esp_vfs_fat_mount_config_t *cfg)
{
    if (sd_tx_lifecycle_blocked()) {
        return ESP_ERR_NOT_SUPPORTED;
    }

    esp_err_t ret = ESP_OK;
    if (!card) {
        ESP_LOGE(TAG, "card not initialized");
        return ESP_ERR_INVALID_STATE;
    }

    BYTE pdrv = ff_diskio_get_pdrv_card(card);
    if (pdrv == 0xff) {
        ESP_LOGE(TAG, "card driver not registered");
        return ESP_ERR_INVALID_STATE;
    }

    //unmount
    char drv[3] = {(char)('0' + pdrv), ':', 0};
    FRESULT res = f_mount(0, drv, 0);
    if (res != FR_OK) {
        ESP_LOGE(TAG, "f_mount unmount failed (%d)", res);
        return ESP_FAIL;
    }

    const size_t workbuf_size = 4096;
    void *workbuf = ff_memalloc(workbuf_size);
    if (workbuf == NULL) {
        return ESP_ERR_NO_MEM;
    }

    //format
    uint32_t id = FF_VOLUMES;

    {
        const bool found = s_get_context_id_by_card(card, &id);
        (void)found;
        assert(found);
    }

    if (cfg) {
        s_ctx[id]->mount_config = *cfg;
    }

    size_t alloc_unit_size = esp_vfs_fat_get_allocation_unit_size(
                card->csd.sector_size,
                s_ctx[id]->mount_config.allocation_unit_size);
    ESP_LOGI(TAG, "Formatting card, allocation unit size=%d", alloc_unit_size);
    const MKFS_PARM opt = {(BYTE)FM_ANY, (s_ctx[id]->mount_config.use_one_fat ? 1 : 2), 0, 0, alloc_unit_size};
    res = f_mkfs(drv, &opt, workbuf, workbuf_size);
    free(workbuf);
    if (res != FR_OK) {
        ret = ESP_FAIL;
        ESP_LOGD(TAG, "f_mkfs failed (%d)", res);
    }

    //mount back
    esp_err_t err = s_f_mount(card, s_ctx[id]->fs, drv, pdrv, &s_ctx[id]->mount_config, NULL);
    if (err != ESP_OK) {
        unmount_card_core(base_path, card);
        ESP_LOGE(TAG, "failed to format, resources recycled, please mount again");
    }

    return ret;
}

esp_err_t esp_vfs_fat_sdcard_format(const char *base_path, sdmmc_card_t *card) {
    return esp_vfs_fat_sdcard_format_cfg(base_path, card, NULL);
}
