#define _GNU_SOURCE

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include <stdint.h>
#include <pthread.h>

#include "mock_idf.h"
#include "emu/sdcard.h"

#define CHECK(x) do { \
    if (!(x)) { \
        fprintf(stderr, "CHECK FAILED line %d: %s\n", \
                __LINE__, #x); \
        abort(); \
    } \
} while (0)

#define MS(x) ESP_VFS_FAT_SDMMC_MOUNT_##x

enum fault {
    NORMAL,
    LARGE_DMA,
    SPACE_FAIL,
    CONCURRENT,

    DMA_FAIL,
    DMA_MISALIGN,
    DMA_SMALL,
    DMA_SIZE_UNALIGNED,

    LDO_FAIL,
    LDO_FAIL_HANDLE,
    LDO_SUCCESS_NULL,

    MOUNT_NOT_STARTED,
    MOUNT_CLEAN,
    LDO_RELEASE_FAIL,

    MOUNT_UNCERTAIN,
    MOUNT_UNCERTAIN_BAD_FLAG,

    BAD_SUCCESS_NULL,
    BAD_SUCCESS_MASK,
    BAD_SUCCESS_UNCERTAIN_MASK,
    BAD_SUCCESS_NORETAIN,
    BAD_SUCCESS_ROLLBACK,
    BAD_SUCCESS_PRIMARY,

    BAD_CLEAN_RETAIN,
    BAD_CLEAN_MASK,
    BAD_CLEAN_UNCERTAIN_MASK,
    BAD_CLEAN_PRIMARY,
    BAD_CLEAN_ROLLBACK,
    BAD_CLEAN_CARD,

    BAD_ERROR_SUCCESS_STATE,
    BAD_OK_CLEAN_STATE,
    UNKNOWN_STATE,
};

static enum fault fault;

static void *raw_dma;
static void *returned_dma;
static size_t dma_size;

static int ldo_token;
static bool ldo_live;

static int alloc_calls;
static int free_calls;
static int acquire_calls;
static int release_calls;
static int mount_calls;
static int space_calls;

static char events[64];
static size_t event_count;

static pthread_barrier_t barrier;

static sdmmc_card_t mock_card;

static void event(char c)
{
    CHECK(event_count + 1 < sizeof(events));
    events[event_count++] = c;
    events[event_count] = '\0';
}

static void barrier_wait(void)
{
    int rc = pthread_barrier_wait(&barrier);
    CHECK(rc == 0 || rc == PTHREAD_BARRIER_SERIAL_THREAD);
}

void mock_log(const char *tag, const char *fmt, ...)
{
    (void)tag;
    (void)fmt;
}

const char *esp_err_to_name(esp_err_t err)
{
    (void)err;
    return "injected";
}

/* Backend must never invoke host lifecycle directly. */

esp_err_t sdmmc_host_init(void)
{
    abort();
}

esp_err_t sdmmc_host_deinit_slot(int slot)
{
    (void)slot;
    abort();
}


/* DMA allocation and release. */

void *heap_caps_aligned_alloc(
    size_t alignment, size_t bytes, uint32_t caps)
{
    event('A');
    ++alloc_calls;

    CHECK(sdcard_mount_state() == SDCARD_STATE_MOUNTING);

    CHECK(alignment == 128);
    CHECK(bytes == 8192);
    CHECK(caps == (MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    CHECK(raw_dma == NULL);

    if (fault == DMA_FAIL)
        return NULL;

    raw_dma = aligned_alloc(alignment, bytes + 256);
    CHECK(raw_dma != NULL);

    returned_dma = raw_dma;
    dma_size = bytes;

    if (fault == DMA_MISALIGN)
        returned_dma = (char *)raw_dma + 1;

    if (fault == DMA_SMALL)
        dma_size = bytes - alignment;

    if (fault == DMA_SIZE_UNALIGNED)
        dma_size = bytes + 1;

    if (fault == LARGE_DMA)
        dma_size = bytes + alignment;

    return returned_dma;
}

size_t heap_caps_get_allocated_size(void *ptr)
{
    CHECK(ptr == returned_dma);
    CHECK(raw_dma != NULL);

    return dma_size;
}

void heap_caps_free(void *ptr)
{
    event('F');
    ++free_calls;

    CHECK(ptr == returned_dma);
    CHECK(raw_dma != NULL);

    /* LDO must already be released or never acquired. */

    CHECK(!ldo_live);

    free(raw_dma);

    raw_dma = NULL;
    returned_dma = NULL;
}


/* LDO ownership. */

esp_err_t sd_pwr_ctrl_new_on_chip_ldo(
    const sd_pwr_ctrl_ldo_config_t *cfg,
    sd_pwr_ctrl_handle_t *out)
{
    event('P');
    ++acquire_calls;

    CHECK(sdcard_mount_state() == SDCARD_STATE_MOUNTING);

    CHECK(cfg->ldo_chan_id == 4);
    CHECK(*out == NULL);
    CHECK(raw_dma != NULL);

    if (fault == LDO_FAIL)
        return ESP_ERR_NO_MEM;

    ldo_live = true;

    if (fault == LDO_SUCCESS_NULL)
        return ESP_OK;

    *out = &ldo_token;

    if (fault == LDO_FAIL_HANDLE)
        return ESP_ERR_TIMEOUT;

    return ESP_OK;
}

esp_err_t sd_pwr_ctrl_del_on_chip_ldo(
    sd_pwr_ctrl_handle_t handle)
{
    event('D');
    ++release_calls;

    CHECK(handle == &ldo_token);
    CHECK(ldo_live);
    CHECK(raw_dma != NULL);

    if (fault == LDO_RELEASE_FAIL)
        return ESP_ERR_TIMEOUT;

    ldo_live = false;

    return ESP_OK;
}


/* Transaction API fault injection. */

esp_err_t esp_vfs_fat_sdmmc_mount_ex(
    const char *path,
    const sdmmc_host_t *host,
    const void *slot_ptr,
    const esp_vfs_fat_mount_config_t *cfg,
    sdmmc_card_t **out_card,
    esp_vfs_fat_sdmmc_mount_result_t *result)
{
    event('M');
    ++mount_calls;

    CHECK(sdcard_mount_state() == SDCARD_STATE_MOUNTING);

    CHECK(strcmp(path, "/sdcard") == 0);
    CHECK(host->slot == 0);
    CHECK(host->max_freq_khz == 40000);

    CHECK(host->flags ==
          (SDMMC_HOST_FLAG_1BIT |
           SDMMC_HOST_FLAG_4BIT |
           SDMMC_HOST_FLAG_DEINIT_ARG));

    CHECK(host->init == sdmmc_host_init);
    CHECK(host->deinit_p == sdmmc_host_deinit_slot);

    CHECK(host->pwr_ctrl_handle == &ldo_token);
    CHECK(host->dma_aligned_buffer == returned_dma);
    CHECK(host->unaligned_multi_block_rw_max_chunk_size == 16);

    CHECK(ldo_live);
    CHECK(raw_dma != NULL);

    const sdmmc_slot_config_t *slot = slot_ptr;

    CHECK(slot->width == 4);
    CHECK(slot->flags == 0);
    CHECK(slot->cd == SDMMC_SLOT_NO_CD);
    CHECK(slot->wp == SDMMC_SLOT_NO_WP);

    CHECK(slot->clk == 0);
    CHECK(slot->cmd == 0);
    CHECK(slot->d0 == 0);
    CHECK(slot->d1 == 0);
    CHECK(slot->d2 == 0);
    CHECK(slot->d3 == 0);

    CHECK(!cfg->format_if_mount_failed);
    CHECK(cfg->max_files == 16);
    CHECK(cfg->allocation_unit_size == 16 * 1024);
    CHECK(!cfg->disk_status_check_enable);
    CHECK(*out_card == NULL);

    if (fault == CONCURRENT) {
        barrier_wait();
        barrier_wait();
    }

    memset(result, 0, sizeof(*result));

    result->state = MS(SUCCESS);
    result->mount_error = ESP_OK;
    result->rollback_error = ESP_OK;
    result->mount_fresult = 0;
    result->rollback_fresult = -1;
    result->retain_caller_resources = true;

    memcpy(mock_card.cid.name, "SDTEST88", 8);
    mock_card.cid.mfg_id = 0xab;
    mock_card.csd.capacity = 62000000;
    mock_card.csd.sector_size = 512;
    mock_card.ocr = SD_OCR_SDHC_CAP;
    mock_card.log_bus_width = 2;
    mock_card.max_freq_khz = 40000;
    mock_card.real_freq_khz = 40000;
    mock_card.host = *host;

    *out_card = &mock_card;

    switch (fault) {
        case NORMAL:
        case LARGE_DMA:
        case SPACE_FAIL:
        case CONCURRENT:
            return ESP_OK;

        case BAD_SUCCESS_NULL:
            *out_card = NULL;
            return ESP_OK;

        case BAD_SUCCESS_MASK:
            result->retained_resources = 1;
            return ESP_OK;

        case BAD_SUCCESS_UNCERTAIN_MASK:
            result->uncertain_resources = 1;
            return ESP_OK;

        case BAD_SUCCESS_NORETAIN:
            result->retain_caller_resources = false;
            return ESP_OK;

        case BAD_SUCCESS_ROLLBACK:
            result->rollback_error = ESP_ERR_TIMEOUT;
            return ESP_OK;

        case BAD_SUCCESS_PRIMARY:
            result->mount_error = ESP_FAIL;
            return ESP_OK;

        case BAD_ERROR_SUCCESS_STATE:
            result->mount_error = ESP_FAIL;
            return ESP_FAIL;

        default:
            break;
    }

    /* Default injected failure is a clean failure. */

    *out_card = NULL;
    result->state = MS(FAILED_CLEAN);
    result->mount_error = ESP_ERR_INVALID_CRC;
    result->mount_fresult = -1;
    result->retain_caller_resources = false;

    switch (fault) {
        case MOUNT_NOT_STARTED:
            result->state = MS(NOT_STARTED);
            result->mount_error = ESP_ERR_INVALID_STATE;
            return ESP_ERR_INVALID_STATE;

        case MOUNT_CLEAN:
        case LDO_RELEASE_FAIL:
            break;

        case MOUNT_UNCERTAIN:
            result->state = MS(FAILED_UNCERTAIN);
            result->rollback_error = ESP_ERR_TIMEOUT;
            result->retained_resources = 0x1f;
            result->uncertain_resources = 0x18;
            result->retain_caller_resources = true;
            break;

        case MOUNT_UNCERTAIN_BAD_FLAG:
            result->state = MS(FAILED_UNCERTAIN);
            break;

        case BAD_CLEAN_RETAIN:
            result->retain_caller_resources = true;
            break;

        case BAD_CLEAN_MASK:
            result->retained_resources = 1;
            break;

        case BAD_CLEAN_UNCERTAIN_MASK:
            result->uncertain_resources = 1;
            break;

        case BAD_CLEAN_PRIMARY:
            result->mount_error = ESP_FAIL;
            break;

        case BAD_CLEAN_ROLLBACK:
            result->rollback_error = ESP_ERR_TIMEOUT;
            break;

        case BAD_CLEAN_CARD:
            *out_card = &mock_card;
            break;

        case BAD_OK_CLEAN_STATE:
            result->mount_error = ESP_OK;
            return ESP_OK;

        case UNKNOWN_STATE:
            result->state =
                (esp_vfs_fat_sdmmc_mount_state_t)99;
            break;

        default:
            abort();
    }

    return ESP_ERR_INVALID_CRC;
}

esp_err_t esp_vfs_fat_info(
    const char *path, uint64_t *total, uint64_t *free_bytes)
{
    ++space_calls;

    CHECK(strcmp(path, "/sdcard") == 0);
    CHECK(sdcard_mount_state() == SDCARD_STATE_MOUNTED);

    if (fault == SPACE_FAIL)
        return ESP_FAIL;

    if (total)
        *total = 1000000;

    if (free_bytes)
        *free_bytes = 500000;

    return ESP_OK;
}


/* Compile the real backend in its entirety. */

#include "sdcard.c"


/* Extracted real DiskIO ioctl implementation. */

typedef unsigned char BYTE;
typedef uint32_t DWORD;
typedef uint16_t WORD;

typedef enum {
    RES_OK,
    RES_ERROR,
    RES_PARERR
} DRESULT;

#define CTRL_SYNC 0
#define GET_SECTOR_COUNT 1
#define GET_SECTOR_SIZE 2
#define GET_BLOCK_SIZE 3
#define CTRL_TRIM 4

static sdmmc_card_t *s_cards[2];

static int can_trim_calls;
static int trim_calls;
static bool trim_supported;

static esp_err_t sdmmc_can_trim(sdmmc_card_t *card)
{
    CHECK(card == &mock_card);
    ++can_trim_calls;

    return trim_supported ? ESP_OK : ESP_FAIL;
}

static DRESULT ff_sdmmc_trim(
    BYTE drive, DWORD first, DWORD count)
{
    CHECK(drive == 0);
    CHECK(first == 4);
    CHECK(count == 7);

    ++trim_calls;

    return RES_OK;
}

#include <assert.h>
#include "trim.inc"


/* Test matrix. */

typedef struct {
    const char *name;
    enum fault fault;
    sdcard_mount_state_t expected_state;
    const char *events;
} test_case;

#define OK(n, f) \
    {n, f, SDCARD_STATE_MOUNTED, "APM"}

#define CLEAN(n, f, ev) \
    {n, f, SDCARD_STATE_UNAVAILABLE, ev}

#define UNC(n, f, ev) \
    {n, f, SDCARD_STATE_UNCERTAIN, ev}

static const test_case cases[] = {
    OK("SD01-success", NORMAL),
    OK("SD02-larger-aligned-buffer", LARGE_DMA),
    OK("SD03-space-query-failure", SPACE_FAIL),
    OK("SD04-concurrent-attempt", CONCURRENT),

    CLEAN("DM01-allocation-failure", DMA_FAIL, "A"),
    CLEAN("DM02-misaligned-address", DMA_MISALIGN, "AF"),
    CLEAN("DM03-undersized-buffer", DMA_SMALL, "AF"),
    CLEAN("DM04-misaligned-size", DMA_SIZE_UNALIGNED, "AF"),

    CLEAN("LD01-acquire-failure", LDO_FAIL, "APF"),
    UNC("LD02-failure-with-handle", LDO_FAIL_HANDLE, "AP"),
    UNC("LD03-success-without-handle", LDO_SUCCESS_NULL, "AP"),

    CLEAN("CL01-not-started", MOUNT_NOT_STARTED, "APMDF"),
    CLEAN("CL02-failed-clean", MOUNT_CLEAN, "APMDF"),
    UNC("CL03-release-failure", LDO_RELEASE_FAIL, "APMD"),

    UNC("UN01-uncertain", MOUNT_UNCERTAIN, "APM"),
    UNC("UN02-uncertain-bad-flag", MOUNT_UNCERTAIN_BAD_FLAG, "APM"),

    UNC("CT01-success-null-card", BAD_SUCCESS_NULL, "APM"),
    UNC("CT02-success-retained-mask", BAD_SUCCESS_MASK, "APM"),
    UNC("CT03-success-uncertain-mask", BAD_SUCCESS_UNCERTAIN_MASK, "APM"),
    UNC("CT04-success-no-retain", BAD_SUCCESS_NORETAIN, "APM"),
    UNC("CT05-success-rollback-error", BAD_SUCCESS_ROLLBACK, "APM"),
    UNC("CT06-success-primary-error", BAD_SUCCESS_PRIMARY, "APM"),

    UNC("CT07-clean-retain-flag", BAD_CLEAN_RETAIN, "APM"),
    UNC("CT08-clean-retained-mask", BAD_CLEAN_MASK, "APM"),
    UNC("CT09-clean-uncertain-mask", BAD_CLEAN_UNCERTAIN_MASK, "APM"),
    UNC("CT10-clean-primary-mismatch", BAD_CLEAN_PRIMARY, "APM"),
    UNC("CT11-clean-rollback-error", BAD_CLEAN_ROLLBACK, "APM"),
    UNC("CT12-clean-card-published", BAD_CLEAN_CARD, "APM"),

    UNC("CT13-error-success-state", BAD_ERROR_SUCCESS_STATE, "APM"),
    UNC("CT14-ok-clean-state", BAD_OK_CLEAN_STATE, "APM"),
    UNC("CT15-unknown-state", UNKNOWN_STATE, "APM"),
};

static void *mount_thread(void *arg)
{
    bool *result = arg;
    *result = sdcard_mount();
    return NULL;
}

static void run_case(const test_case *tc)
{
    fault = tc->fault;

    CHECK(sdcard_mount_state() == SDCARD_STATE_UNTRIED);

    sdcard_info_t info;
    memset(&info, 0xa5, sizeof(info));

    CHECK(!sdcard_info(&info));
    CHECK(!sdcard_space(NULL, NULL));
    CHECK(space_calls == 0);

    bool ok;

    if (fault == CONCURRENT) {
        pthread_t thread;

        CHECK(pthread_barrier_init(&barrier, NULL, 2) == 0);

        CHECK(pthread_create(
            &thread, NULL, mount_thread, &ok) == 0);

        barrier_wait();

        CHECK(sdcard_mount_state() == SDCARD_STATE_MOUNTING);

        CHECK(!sdcard_mount());
        CHECK(!sdcard_info(&info));
        CHECK(!sdcard_space(NULL, NULL));

        CHECK(alloc_calls == 1);
        CHECK(acquire_calls == 1);
        CHECK(mount_calls == 1);

        barrier_wait();

        CHECK(pthread_join(thread, NULL) == 0);
        CHECK(pthread_barrier_destroy(&barrier) == 0);

    } else {
        ok = sdcard_mount();
    }

    CHECK(sdcard_mount_state() == tc->expected_state);
    CHECK(strcmp(events, tc->events) == 0);

    CHECK(ok == (tc->expected_state == SDCARD_STATE_MOUNTED));

    int previous_events = (int)event_count;

    /* Repeated calls must never repeat resource acquisition. */

    for (int i = 0; i < 10; ++i)
        CHECK(sdcard_mount() == ok);

    CHECK((int)event_count == previous_events);

    CHECK(alloc_calls == 1);
    CHECK(acquire_calls <= 1);
    CHECK(mount_calls <= 1);
    CHECK(release_calls <= 1);
    CHECK(free_calls <= 1);

    CHECK(!sdcard_info(NULL));

    if (ok) {
        CHECK(ldo_live);
        CHECK(raw_dma != NULL);
        CHECK(s_power == &ldo_token);
        CHECK(s_bounce == returned_dma);

        CHECK(release_calls == 0);
        CHECK(free_calls == 0);

        CHECK(sdcard_info(&info));

        CHECK(strcmp(info.name, "SDTEST88") == 0);
        CHECK(info.manufacturer_id == 0xab);
        CHECK(!info.is_mmc);
        CHECK(info.high_capacity);
        CHECK(info.capacity_bytes == UINT64_C(62000000) * 512);

        CHECK(info.sector_size == 512);
        CHECK(info.bus_width == 4);
        CHECK(info.max_freq_khz == 40000);
        CHECK(info.real_freq_khz == 40000);

        uint64_t total = 0;
        uint64_t free_bytes = 0;

        bool space = sdcard_space(&total, &free_bytes);

        CHECK(space == (fault != SPACE_FAIL));
        CHECK(space_calls == 1);

        if (space) {
            CHECK(total == 1000000);
            CHECK(free_bytes == 500000);
        } else {
            CHECK(total == 0 && free_bytes == 0);
        }

        CHECK(sdcard_mount_state() == SDCARD_STATE_MOUNTED);

    } else {
        CHECK(!sdcard_info(&info));
        CHECK(!sdcard_space(NULL, NULL));
        CHECK(space_calls == 0);

        if (tc->expected_state == SDCARD_STATE_UNAVAILABLE) {
            CHECK(raw_dma == NULL);
            CHECK(!ldo_live);
            CHECK(s_bounce == NULL);
            CHECK(s_power == NULL);
        } else {
            CHECK(raw_dma != NULL);
            CHECK(ldo_live);
            CHECK(s_bounce == returned_dma);
            CHECK(free_calls == 0);

            if (fault == LDO_SUCCESS_NULL)
                CHECK(s_power == NULL);
            else
                CHECK(s_power == &ldo_token);

            CHECK(release_calls ==
                  (fault == LDO_RELEASE_FAIL ? 1 : 0));
        }
    }

    printf("PASS %s state=%d events=%s "
           "dma=%d ldo=%d mount_calls=%d\n",
           tc->name,
           (int)sdcard_mount_state(),
           events,
           raw_dma != NULL,
           ldo_live,
           mount_calls);

    /*
     * Harness-only memory disposal after all assertions.
     * Never invoke production release paths here.
     */
    free(raw_dma);
}

static const char *trim_names[] = {
    "TR01-native-slot0-blocked",
    "TR02-native-slot1-preserved",
    "TR03-spi-preserved",
    "TR04-unsupported-card",
};

static void run_trim(unsigned index)
{
    s_cards[0] = &mock_card;

    mock_card.host.slot =
        (index == 1 || index == 3) ? 1 : 0;

    mock_card.host.flags =
        index == 2 ? SDMMC_HOST_FLAG_SPI : 0;

    trim_supported = index != 3;

    DWORD range[2] = {4, 10};

    DRESULT result = ff_sdmmc_ioctl(0, CTRL_TRIM, range);

#if FF_USE_TRIM

    if (index == 0) {
        CHECK(result == RES_PARERR);
        CHECK(can_trim_calls == 0);
        CHECK(trim_calls == 0);
    } else if (index == 3) {
        CHECK(result == RES_PARERR);
        CHECK(can_trim_calls == 1);
        CHECK(trim_calls == 0);
    } else {
        CHECK(result == RES_OK);
        CHECK(can_trim_calls == 1);
        CHECK(trim_calls == 1);
    }

#else

    CHECK(result == RES_ERROR);
    CHECK(can_trim_calls == 0);
    CHECK(trim_calls == 0);

#endif

    printf("PASS %s trim_calls=%d\n",
           trim_names[index], trim_calls);
}

int main(int argc, char **argv)
{
    CHECK(argc == 2);

    if (strcmp(argv[1], "--list") == 0) {
        for (size_t i = 0; i < sizeof(cases)/sizeof(cases[0]); ++i)
            puts(cases[i].name);

        for (unsigned i = 0; i < 4; ++i)
            puts(trim_names[i]);

        return 0;
    }

    for (size_t i = 0; i < sizeof(cases)/sizeof(cases[0]); ++i) {
        if (strcmp(argv[1], cases[i].name) == 0) {
            run_case(&cases[i]);
            return 0;
        }
    }

    for (unsigned i = 0; i < 4; ++i) {
        if (strcmp(argv[1], trim_names[i]) == 0) {
            run_trim(i);
            return 0;
        }
    }

    return 2;
}
