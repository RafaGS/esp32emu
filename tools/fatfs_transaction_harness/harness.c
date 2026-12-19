#define _GNU_SOURCE

#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <limits.h>
#include <sys/queue.h>

#define FF_VOLUMES 2
#define FF_MULTI_PARTITION 1
#define FF_FS_TINY 0
#define FF_USE_DYN_BUFFER 1
#define CONFIG_VFS_SUPPORT_DIR 1

#define ESP_VFS_PATH_MAX 64
#define ESP_VFS_FLAG_CONTEXT_PTR 1
#define ESP_VFS_FLAG_STATIC 2

#define FF_DRV_NOT_USED 0xff

#define SDMMC_HOST_SLOT_0 0
#define SDMMC_HOST_FLAG_SPI (1u << 3)
#define SDMMC_HOST_FLAG_DEINIT_ARG (1u << 5)
#define SDMMC_HOST_FLAG_ALLOC_ALIGNED_BUF (1u << 6)

typedef int esp_err_t;
typedef unsigned char BYTE;
typedef unsigned DSTATUS;
typedef unsigned DRESULT;

enum {
    ESP_OK = 0,
    ESP_FAIL = -1,
    ESP_ERR_NO_MEM = 0x101,
    ESP_ERR_INVALID_ARG = 0x102,
    ESP_ERR_INVALID_STATE = 0x103,
    ESP_ERR_INVALID_SIZE = 0x104,
    ESP_ERR_NOT_FOUND = 0x105,
    ESP_ERR_NOT_SUPPORTED = 0x106,
    ESP_ERR_TIMEOUT = 0x107,
    ESP_ERR_INVALID_CRC = 0x109
};

typedef enum {
    FR_OK = 0,
    FR_DISK_ERR = 1,
    FR_INT_ERR = 2,
    FR_INVALID_DRIVE = 11,
    FR_NO_FILESYSTEM = 13,
    FR_INVALID_PARAMETER = 19
} FRESULT;

typedef struct {
    unsigned fs_type;
} FATFS;

typedef struct {
    struct {
        FATFS *fs;
    } obj;
    void *buf;
} FIL;

typedef struct {
    BYTE pd, pt;
} PARTITION;

static PARTITION VolToPart[FF_VOLUMES] = {
    {0, 0}, {1, 0}
};

typedef int _lock_t;

struct mock_dir {
    SLIST_ENTRY(mock_dir) link;
};

SLIST_HEAD(vfs_fat_open_dirs, mock_dir);

typedef struct {
    int slot;
    uint32_t flags;
    void *pwr_ctrl_handle;
    void *dma_aligned_buffer;
    esp_err_t (*init)(void);
    esp_err_t (*deinit_p)(int);
} sdmmc_host_t;

typedef struct {
    sdmmc_host_t host;
} sdmmc_card_t;

typedef struct {
    unsigned width;
} sdmmc_slot_config_t;

typedef struct {
    bool format_if_mount_failed;
    int max_files;
    bool disk_status_check_enable;
} esp_vfs_fat_mount_config_t;

typedef struct {
    const char *base_path;
    const char *fat_drive;
    size_t max_files;
} esp_vfs_fat_conf_t;

typedef struct {
    DSTATUS (*init)(BYTE);
    DSTATUS (*status)(BYTE);
    DRESULT (*read)(BYTE, BYTE *, uint32_t, unsigned);
    DRESULT (*write)(BYTE, const BYTE *, uint32_t, unsigned);
    DRESULT (*ioctl)(BYTE, BYTE, void *);
} ff_diskio_impl_t;

typedef unsigned vfs_fat_x_ctx_flags_t;

#include "types.inc"

static FATFS *FatFs[FF_VOLUMES];
static ff_diskio_impl_t *s_impls[FF_VOLUMES];
static sdmmc_card_t *s_cards[FF_VOLUMES];
static bool s_disk_status_check_en[FF_VOLUMES];

static vfs_fat_ctx_t *s_fat_ctxs[FF_VOLUMES];
static vfs_fat_sd_ctx_t *s_ctx[FF_VOLUMES];
static vfs_fat_sd_ctx_t *s_failed_ctx;
static uint32_t s_saved_ctx_id = FF_VOLUMES;

static const int s_vfs_fat;
static const char *TAG = "test";

#define ESP_LOGE(tag, ...) ((void)(tag))
#define ESP_LOGW(tag, ...) ((void)(tag))

#define CHECK(x) do { \
    if (!(x)) { \
        fprintf(stderr, "CHECK FAILED line %d: %s\n", \
                __LINE__, #x); \
        abort(); \
    } \
} while (0)

/* Allocation fault injection and ownership accounting. */

static void *allocations[64];
static int alloc_calls, nalloc, nfree, fail_alloc;

static void *track_alloc(void *p)
{
    if (p) {
        for (size_t i = 0; i < 64; ++i) {
            if (!allocations[i]) {
                allocations[i] = p;
                ++nalloc;
                return p;
            }
        }
        abort();
    }
    return NULL;
}

static void *test_malloc(size_t size)
{
    if (++alloc_calls == fail_alloc)
        return NULL;

    return track_alloc(malloc(size));
}

static void *test_calloc(size_t n, size_t size)
{
    if (++alloc_calls == fail_alloc)
        return NULL;

    return track_alloc(calloc(n, size));
}

static char *test_strdup(const char *s)
{
    size_t n = strlen(s) + 1;
    char *p = test_malloc(n);

    if (p)
        memcpy(p, s, n);

    return p;
}

static void test_free(void *p)
{
    if (!p)
        return;

    for (size_t i = 0; i < 64; ++i) {
        if (allocations[i] == p) {
            allocations[i] = NULL;
            ++nfree;
            free(p);
            return;
        }
    }

    fprintf(stderr, "Free of foreign or already freed allocation\n");
    abort();
}

static void release_test_process_memory(void)
{
    /*
     * Harness-only cleanup after all assertions.
     * This is not a call to the production rollback.
     */
    for (size_t i = 0; i < 64; ++i) {
        free(allocations[i]);
        allocations[i] = NULL;
    }
}

static size_t test_strlcpy(char *dst, const char *src, size_t n)
{
    size_t len = strlen(src);

    if (n) {
        size_t count = len < n - 1 ? len : n - 1;
        memcpy(dst, src, count);
        dst[count] = 0;
    }

    return len;
}

/* Mock DiskIO callbacks: no block transfer is performed. */

static DSTATUS mock_status(BYTE d)
{
    (void)d;
    return 0;
}

static DRESULT mock_read(BYTE d, BYTE *b, uint32_t s, unsigned n)
{
    (void)d; (void)b; (void)s; (void)n;
    return 0;
}

static DRESULT mock_write(BYTE d, const BYTE *b, uint32_t s, unsigned n)
{
    (void)d; (void)b; (void)s; (void)n;
    return 0;
}

static DRESULT mock_ioctl(BYTE d, BYTE c, void *b)
{
    (void)d; (void)c; (void)b;
    return 0;
}

static const ff_diskio_impl_t sdmmc_impl = {
    mock_status, mock_status, mock_read, mock_write, mock_ioctl
};

static ff_diskio_impl_t foreign_impl;
static sdmmc_card_t foreign_card;
static FATFS foreign_fs;
static vfs_fat_ctx_t foreign_vfs;

static int host_active, slot_active, live_locks;
static int fail_host, fail_slot, fail_card, fail_deinit;
static int fail_register, fail_unregister;
static int mount_mode, detach_mode, corrupt_disk;
static unsigned selected_drive;

static vfs_fat_ctx_t *route;
static char events[64];
static size_t event_count;

static void event(char c)
{
    CHECK(event_count + 1 < sizeof(events));
    events[event_count++] = c;
    events[event_count] = 0;
}

/* Mocked hardware lifecycle. */

static esp_err_t sdmmc_host_init(void)
{
    event('H');
    CHECK(!host_active);
    host_active = 1;

    return fail_host ? ESP_ERR_TIMEOUT : ESP_OK;
}

static esp_err_t sdmmc_host_init_slot(
    int slot, const sdmmc_slot_config_t *cfg)
{
    event('S');
    CHECK(slot == 0);
    CHECK(cfg->width == 4);
    CHECK(host_active);
    slot_active = 1;

    return fail_slot ? ESP_ERR_TIMEOUT : ESP_OK;
}

static esp_err_t sdmmc_card_init(
    const sdmmc_host_t *host, sdmmc_card_t *card)
{
    event('C');
    CHECK(host_active && slot_active);

    card->host = *host;

    return fail_card ? ESP_ERR_INVALID_CRC : ESP_OK;
}

static esp_err_t sdmmc_host_deinit_slot(int slot)
{
    event('h');

    CHECK(slot == 0);
    CHECK(host_active && slot_active);
    CHECK(route == NULL);
    CHECK(s_impls[selected_drive] == NULL);

    if (fail_deinit)
        return ESP_ERR_TIMEOUT;

    host_active = slot_active = 0;

    return ESP_OK;
}

static esp_err_t fake_deinit(int slot)
{
    (void)slot;
    abort();
}

/* Mock core VFS registry and lock lifetime. */

static void _lock_init(_lock_t *l)
{
    CHECK(*l == 0);
    *l = 1;
    ++live_locks;
}

static void _lock_close(_lock_t *l)
{
    CHECK(*l == 1);
    *l = 0;
    --live_locks;
    CHECK(live_locks >= 0);
}

static esp_err_t esp_vfs_register_fs(
    const char *path, const void *ops, int flags, void *context)
{
    (void)ops;
    (void)flags;

    event('V');

    vfs_fat_ctx_t *ctx = context;

    CHECK(ctx->lock == 1);
    CHECK(strcmp(ctx->base_path, path) == 0);
    CHECK(route == NULL);

    if (fail_register)
        return ESP_ERR_INVALID_STATE;

    route = ctx;
    return ESP_OK;
}

static esp_err_t esp_vfs_unregister(const char *path)
{
    event('v');

    CHECK(route != NULL);
    CHECK(route->lock == 1);
    CHECK(strcmp(route->base_path, path) == 0);

    for (unsigned i = 0; i < FF_VOLUMES; ++i)
        CHECK(FatFs[i] != &route->fs);

    if (fail_unregister)
        return ESP_ERR_TIMEOUT;

    route = NULL;

    /*
     * Deliberately violate an identity after successful withdrawal.
     * The transaction must refuse to free the foreign resource.
     */
    if (corrupt_disk == 1)
        s_impls[selected_drive] = &foreign_impl;
    else if (corrupt_disk == 2)
        s_cards[selected_drive] = &foreign_card;

    return ESP_OK;
}

/* FatFs mount boundary with controllable partial publication. */

static FRESULT f_mount(FATFS *fs, const char *drv, int opt)
{
    unsigned drive = (unsigned)(drv[0] - '0');

    CHECK(drive < FF_VOLUMES);
    CHECK(drive == selected_drive);
    CHECK(drv[1] == ':');

    if (fs != NULL) {
        event('M');

        CHECK(opt == 1);
        CHECK(FatFs[drive] == NULL);
        CHECK(route != NULL && fs == &route->fs);
        CHECK(s_impls[drive] != NULL);
        CHECK(s_cards[drive] != NULL);

        if (mount_mode == 1)
            return FR_INT_ERR;       /* Failed before registration */

        if (mount_mode == 3) {
            FatFs[drive] = &foreign_fs;
            return FR_DISK_ERR;
        }

        if (mount_mode == 4)
            return FR_OK;            /* Inconsistent success */

        FatFs[drive] = fs;

        if (mount_mode == 2)
            return FR_NO_FILESYSTEM; /* Failed after registration */

        return FR_OK;
    }

    event('m');
    CHECK(opt == 0);
    CHECK(route != NULL);
    CHECK(FatFs[drive] == &route->fs);

    if (detach_mode == 1)
        return FR_INT_ERR;

    if (detach_mode != 2)
        FatFs[drive] = NULL;

    return FR_OK;
}

/*
 * Redirect allocations only in the extracted production code.
 */

#define malloc test_malloc
#define calloc test_calloc
#define strdup test_strdup
#define free test_free
#define ff_memalloc test_malloc
#define ff_memfree test_free
#define strlcpy test_strlcpy

#include "functions.inc"

#undef malloc
#undef calloc
#undef strdup
#undef free
#undef ff_memalloc
#undef ff_memfree
#undef strlcpy

#define R(x) ESP_VFS_FAT_SDMMC_RES_##x
#define S(x) ESP_VFS_FAT_SDMMC_MOUNT_##x
#define T(x) ESP_VFS_FAT_SDMMC_STAGE_##x

#define MEM (R(CONTEXT) | R(CARD) | R(PATH))
#define HW (R(HOST) | R(SLOT))
#define ALL (MEM | HW | R(DISKIO) | R(VFS) | R(VOLUME))

enum fault {
    OK, OTHER_DRIVE,
    BAD_PATH, FORMAT, BAD_CALLBACK, ALIGNED_FLAG,
    BAD_MAPPING, ALIAS, FOREIGN_VOLUME, FOREIGN_PATH, FULL_DISK,
    ALLOC1, ALLOC2, ALLOC3, ALLOC4, ALLOC5, ALLOC6,
    HOST_FAIL, SLOT_FAIL, CARD_FAIL, STALE_CARD, VFS_REGISTER,
    MOUNT_PRE, MOUNT_POST, MOUNT_FOREIGN, MOUNT_NO_OWNER,
    DETACH_FAIL, DETACH_STUCK, VFS_REMOVE,
    DISK_IDENTITY, CARD_IDENTITY, DEINIT_FAIL, CARD_DEINIT_FAIL
};

typedef struct {
    const char *name;
    enum fault fault;
    int state, stage, primary, rollback;
    int mount_fr, rollback_fr;
    uint32_t retained, uncertain;
    int live_allocs;
    const char *events;
} test_case;

#define PRE(n, f, e) \
    {n, f, S(NOT_STARTED), T(PREFLIGHT), e, ESP_OK, \
     -1, -1, 0, 0, 0, ""}

#define CLEAN(n, f, st, e, mf, rf, ev) \
    {n, f, S(FAILED_CLEAN), T(st), e, ESP_OK, \
     mf, rf, 0, 0, 0, ev}

#define UNC(n, f, st, e, re, mf, rf, r, u, a, ev) \
    {n, f, S(FAILED_UNCERTAIN), T(st), e, re, \
     mf, rf, r, u, a, ev}

static const test_case cases[] = {
    {"TX01-success", OK, S(SUCCESS), T(PUBLISH),
     ESP_OK, ESP_OK, FR_OK, -1, 0, 0, 6, "HSCVM"},

    {"TX02-other-drive", OTHER_DRIVE, S(SUCCESS), T(PUBLISH),
     ESP_OK, ESP_OK, FR_OK, -1, 0, 0, 6, "HSCVM"},

    PRE("PF01-path", BAD_PATH, ESP_ERR_INVALID_ARG),
    PRE("PF02-format", FORMAT, ESP_ERR_INVALID_ARG),
    PRE("PF03-callback", BAD_CALLBACK, ESP_ERR_NOT_SUPPORTED),
    PRE("PF04-driver-buffer", ALIGNED_FLAG, ESP_ERR_NOT_SUPPORTED),
    PRE("PF05-mapping", BAD_MAPPING, ESP_ERR_NOT_SUPPORTED),
    PRE("PF06-alias", ALIAS, ESP_ERR_NOT_SUPPORTED),
    PRE("PF07-foreign-volume", FOREIGN_VOLUME, ESP_ERR_INVALID_STATE),
    PRE("PF08-foreign-path", FOREIGN_PATH, ESP_ERR_INVALID_STATE),
    PRE("PF09-no-drive", FULL_DISK, ESP_ERR_NO_MEM),

    CLEAN("AL01-context", ALLOC1, ALLOCATE,
          ESP_ERR_NO_MEM, -1, -1, ""),
    CLEAN("AL02-card", ALLOC2, ALLOCATE,
          ESP_ERR_NO_MEM, -1, -1, ""),
    CLEAN("AL03-path", ALLOC3, ALLOCATE,
          ESP_ERR_NO_MEM, -1, -1, ""),
    CLEAN("AL04-diskio", ALLOC4, DISKIO_REGISTER,
          ESP_ERR_NO_MEM, -1, -1, "HSCh"),
    CLEAN("AL05-vfs-context", ALLOC5, VFS_REGISTER,
          ESP_ERR_NO_MEM, -1, -1, "HSCh"),
    CLEAN("AL06-vfs-flags", ALLOC6, VFS_REGISTER,
          ESP_ERR_NO_MEM, -1, -1, "HSCh"),

    UNC("IN01-host-partial", HOST_FAIL, HOST_INIT,
        ESP_ERR_TIMEOUT, ESP_OK, -1, -1,
        MEM | R(HOST), R(HOST), 3, "H"),

    UNC("IN02-slot-partial", SLOT_FAIL, SLOT_INIT,
        ESP_ERR_TIMEOUT, ESP_OK, -1, -1,
        MEM | HW, R(SLOT), 3, "HS"),

    CLEAN("IN03-card", CARD_FAIL, CARD_INIT,
          ESP_ERR_INVALID_CRC, -1, -1, "HSCh"),

    CLEAN("IN04-stale-card", STALE_CARD, DISKIO_REGISTER,
          ESP_ERR_INVALID_STATE, -1, -1, "HSCh"),

    CLEAN("IN05-vfs-register", VFS_REGISTER, VFS_REGISTER,
          ESP_ERR_INVALID_STATE, -1, -1, "HSCVh"),

    CLEAN("MT01-before-registration", MOUNT_PRE, FAT_MOUNT,
          ESP_FAIL, FR_INT_ERR, -1, "HSCVMvh"),

    CLEAN("MT02-after-registration", MOUNT_POST, FAT_MOUNT,
          ESP_FAIL, FR_NO_FILESYSTEM, FR_OK, "HSCVMmvh"),

    UNC("MT03-foreign-volume", MOUNT_FOREIGN, FAT_MOUNT,
        ESP_FAIL, ESP_OK, FR_DISK_ERR, -1,
        ALL, R(VOLUME), 6, "HSCVM"),

    UNC("MT04-success-without-owner", MOUNT_NO_OWNER, FAT_MOUNT,
        ESP_ERR_INVALID_STATE, ESP_OK, FR_OK, -1,
        ALL, R(VOLUME), 6, "HSCVM"),

    UNC("RB01-detach-failure", DETACH_FAIL, FAT_MOUNT,
        ESP_FAIL, ESP_FAIL, FR_NO_FILESYSTEM, FR_INT_ERR,
        ALL, R(VOLUME), 6, "HSCVMm"),

    UNC("RB02-detach-still-attached", DETACH_STUCK, FAT_MOUNT,
        ESP_FAIL, ESP_ERR_INVALID_STATE, FR_NO_FILESYSTEM, FR_OK,
        ALL, R(VOLUME), 6, "HSCVMm"),

    UNC("RB03-vfs-unregister", VFS_REMOVE, FAT_MOUNT,
        ESP_FAIL, ESP_ERR_TIMEOUT, FR_NO_FILESYSTEM, FR_OK,
        ALL & ~R(VOLUME), R(VFS), 6, "HSCVMmv"),

    UNC("RB04-diskio-identity", DISK_IDENTITY, FAT_MOUNT,
        ESP_FAIL, ESP_ERR_INVALID_STATE, FR_NO_FILESYSTEM, FR_OK,
        MEM | HW | R(DISKIO), R(DISKIO), 4, "HSCVMmv"),

    UNC("RB05-card-identity", CARD_IDENTITY, FAT_MOUNT,
        ESP_FAIL, ESP_ERR_INVALID_STATE, FR_NO_FILESYSTEM, FR_OK,
        MEM | HW | R(DISKIO), R(DISKIO), 4, "HSCVMmv"),

    UNC("RB06-host-deinit", DEINIT_FAIL, FAT_MOUNT,
        ESP_FAIL, ESP_ERR_TIMEOUT, FR_NO_FILESYSTEM, FR_OK,
        MEM | HW, HW, 3, "HSCVMmvh"),

    UNC("RB07-preserve-primary", CARD_DEINIT_FAIL, CARD_INIT,
        ESP_ERR_INVALID_CRC, ESP_ERR_TIMEOUT, -1, -1,
        MEM | HW, HW, 3, "HSCh"),
};

static void run_case(const test_case *tc)
{
    sdmmc_host_t host = {
        .slot = 0,
        .flags = SDMMC_HOST_FLAG_DEINIT_ARG,
        .init = sdmmc_host_init,
        .deinit_p = sdmmc_host_deinit_slot,
        .dma_aligned_buffer = &foreign_fs,
        .pwr_ctrl_handle = &foreign_card,
    };

    sdmmc_slot_config_t slot = { .width = 4 };

    esp_vfs_fat_mount_config_t cfg = {
        .max_files = 16,
        .disk_status_check_enable = true,
    };

    const char *path = "/sdcard";

    switch (tc->fault) {
        case OK: break;

        case OTHER_DRIVE:
            s_impls[0] = &foreign_impl;
            s_cards[0] = &foreign_card;
            selected_drive = 1;
            break;

        case BAD_PATH: path = "sdcard"; break;
        case FORMAT: cfg.format_if_mount_failed = true; break;
        case BAD_CALLBACK: host.deinit_p = fake_deinit; break;
        case ALIGNED_FLAG:
            host.flags |= SDMMC_HOST_FLAG_ALLOC_ALIGNED_BUF;
            break;

        case BAD_MAPPING: VolToPart[0].pt = 1; break;
        case ALIAS: VolToPart[1].pd = 0; break;
        case FOREIGN_VOLUME: FatFs[0] = &foreign_fs; break;

        case FOREIGN_PATH:
            strcpy(foreign_vfs.base_path, "/sdcard");
            strcpy(foreign_vfs.fat_drive, "0:");
            s_fat_ctxs[0] = &foreign_vfs;
            break;

        case FULL_DISK:
            s_impls[0] = s_impls[1] = &foreign_impl;
            break;

        case ALLOC1: case ALLOC2: case ALLOC3:
        case ALLOC4: case ALLOC5: case ALLOC6:
            fail_alloc = tc->fault - ALLOC1 + 1;
            break;

        case HOST_FAIL: fail_host = 1; break;
        case SLOT_FAIL: fail_slot = 1; break;
        case CARD_FAIL: fail_card = 1; break;
        case STALE_CARD: s_cards[0] = &foreign_card; break;
        case VFS_REGISTER: fail_register = 1; break;

        case MOUNT_PRE: mount_mode = 1; break;
        case MOUNT_POST: mount_mode = 2; break;
        case MOUNT_FOREIGN: mount_mode = 3; break;
        case MOUNT_NO_OWNER: mount_mode = 4; break;

        case DETACH_FAIL:
            mount_mode = 2; detach_mode = 1; break;
        case DETACH_STUCK:
            mount_mode = 2; detach_mode = 2; break;
        case VFS_REMOVE:
            mount_mode = 2; fail_unregister = 1; break;
        case DISK_IDENTITY:
            mount_mode = 2; corrupt_disk = 1; break;
        case CARD_IDENTITY:
            mount_mode = 2; corrupt_disk = 2; break;
        case DEINIT_FAIL:
            mount_mode = 2; fail_deinit = 1; break;
        case CARD_DEINIT_FAIL:
            fail_card = 1; fail_deinit = 1; break;
    }

    sdmmc_card_t *card = &foreign_card;
    esp_vfs_fat_sdmmc_mount_result_t result;

    esp_err_t err = esp_vfs_fat_sdmmc_mount_ex(
        path, &host, &slot, &cfg, &card, &result);

    CHECK(err == tc->primary);
    CHECK((int)result.state == tc->state);
    CHECK((int)result.stage == tc->stage);
    CHECK(result.mount_error == tc->primary);
    CHECK(result.rollback_error == tc->rollback);
    CHECK(result.mount_fresult == tc->mount_fr);
    CHECK(result.rollback_fresult == tc->rollback_fr);
    CHECK(result.retained_resources == tc->retained);
    CHECK(result.uncertain_resources == tc->uncertain);
    CHECK(nalloc - nfree == tc->live_allocs);
    CHECK(strcmp(events, tc->events) == 0);

    if (result.state == S(SUCCESS)) {
        CHECK(card != NULL);
        CHECK(s_failed_ctx == NULL);
        CHECK(s_ctx[0] != NULL);
        CHECK(s_ctx[0]->card == card);
        CHECK(s_ctx[0]->pdrv == selected_drive);
        CHECK(s_ctx[0]->acquired == ALL);
        CHECK(s_saved_ctx_id == 0);
        CHECK(result.retain_caller_resources);
        CHECK(sd_tx_lifecycle_blocked());
        CHECK(FatFs[selected_drive] == s_ctx[0]->fs);
        CHECK(route != NULL);
        CHECK(live_locks == 1);
        CHECK(host_active && slot_active);

        CHECK(s_cards[selected_drive] == card);
        CHECK(s_impls[selected_drive] == s_ctx[0]->diskio_identity);
        CHECK(s_disk_status_check_en[selected_drive]);

    } else {
        CHECK(card == NULL);
        CHECK(s_ctx[0] == NULL && s_ctx[1] == NULL);
        CHECK(s_saved_ctx_id == FF_VOLUMES);

        if (result.state == S(FAILED_UNCERTAIN)) {
            CHECK(s_failed_ctx != NULL);
            CHECK(result.retain_caller_resources);
            CHECK(sd_tx_lifecycle_blocked());
            CHECK(s_failed_ctx->result.mount_error == err);

            CHECK((s_failed_ctx->acquired |
                   s_failed_ctx->uncertain) == tc->retained);

            CHECK(s_failed_ctx->card != NULL);
            CHECK(s_failed_ctx->base_path != NULL);

            if (s_failed_ctx->acquired & R(VFS)) {
                CHECK(route != NULL);
                CHECK(live_locks == 1);
                CHECK(&route->fs == s_failed_ctx->fs);
            } else {
                CHECK(route == NULL);
                CHECK(live_locks == 0);
            }
        } else {
            CHECK(s_failed_ctx == NULL);
            CHECK(!result.retain_caller_resources);
            CHECK(!sd_tx_lifecycle_blocked());
            CHECK(!host_active && !slot_active);
            CHECK(route == NULL);
            CHECK(live_locks == 0);
        }
    }

    /* Preserve deliberately foreign identities. */

    if (tc->fault == OTHER_DRIVE || tc->fault == FULL_DISK)
        CHECK(s_impls[0] == &foreign_impl);

    if (tc->fault == FOREIGN_PATH)
        CHECK(s_fat_ctxs[0] == &foreign_vfs);

    if (tc->fault == FOREIGN_VOLUME || tc->fault == MOUNT_FOREIGN)
        CHECK(FatFs[0] == &foreign_fs);

    if (tc->fault == DISK_IDENTITY)
        CHECK(s_impls[0] == &foreign_impl);

    if (tc->fault == CARD_IDENTITY || tc->fault == STALE_CARD)
        CHECK(s_cards[0] == &foreign_card);

    /*
     * Both committed and uncertain transactions prohibit a
     * second native mount. No allocation or hardware activity.
     */

    if (result.state == S(SUCCESS) ||
        result.state == S(FAILED_UNCERTAIN)) {

        int previous_calls = alloc_calls;
        size_t previous_events = event_count;

        sdmmc_card_t *retry_card = &foreign_card;
        esp_vfs_fat_sdmmc_mount_result_t retry;

        CHECK(esp_vfs_fat_sdmmc_mount_ex(
            path, &host, &slot, &cfg, &retry_card, &retry)
            == ESP_ERR_INVALID_STATE);

        CHECK(retry_card == NULL);
        CHECK(alloc_calls == previous_calls);
        CHECK(event_count == previous_events);

        if (result.state == S(FAILED_UNCERTAIN)) {
            CHECK(retry.state == S(FAILED_UNCERTAIN));
            CHECK(retry.retain_caller_resources);
            CHECK(retry.retained_resources == tc->retained);
        } else {
            CHECK(retry.state == S(NOT_STARTED));
        }
    }

    printf("PASS %s state=%d primary=%d rollback=%d "
           "retained=0x%02x live=%d events=%s\n",
           tc->name, (int)result.state, err,
           result.rollback_error,
           (unsigned)result.retained_resources,
           nalloc - nfree, events);

    release_test_process_memory();
}


/* Independent tests of actual checked VFS operations. */

static void test_vfs_contract(void)
{
    esp_vfs_fat_conf_t conf = {
        .base_path = "/sdcard",
        .fat_drive = "0:",
        .max_files = 2,
    };

    FATFS *fs = NULL;
    FATFS *other = NULL;

    CHECK(esp_vfs_fat_register_checked(&conf, &fs) == ESP_OK);
    CHECK(fs != NULL);
    CHECK(route != NULL && &route->fs == fs);
    CHECK(live_locks == 1);

    CHECK(esp_vfs_fat_register_checked(&conf, &other)
          == ESP_ERR_INVALID_STATE);
    CHECK(other == NULL);

    CHECK(esp_vfs_fat_register_cfg(&conf, &other)
          == ESP_ERR_INVALID_STATE);
    CHECK(other == fs);

    conf.base_path = "/other";

    CHECK(esp_vfs_fat_register_checked(&conf, &other)
          == ESP_ERR_INVALID_STATE);
    CHECK(other == NULL);

    conf.base_path = "/sdcard";

    CHECK(esp_vfs_fat_unregister_checked("/sdcard", &foreign_fs)
          == ESP_ERR_INVALID_STATE);

    /* Registration in another logical volume blocks withdrawal. */
    FatFs[1] = fs;

    CHECK(esp_vfs_fat_unregister_checked("/sdcard", fs)
          == ESP_ERR_INVALID_STATE);

    FatFs[1] = NULL;

    /* An open file blocks withdrawal. */
    route->files[0].obj.fs = fs;

    CHECK(esp_vfs_fat_unregister_checked("/sdcard", fs)
          == ESP_ERR_INVALID_STATE);

    route->files[0].obj.fs = NULL;

    /* An open directory blocks withdrawal. */
    struct mock_dir dir;
    memset(&dir, 0, sizeof(dir));
    SLIST_INSERT_HEAD(&route->open_dirs, &dir, link);

    CHECK(esp_vfs_fat_unregister_checked("/sdcard", fs)
          == ESP_ERR_INVALID_STATE);

    SLIST_REMOVE_HEAD(&route->open_dirs, link);

    route->files[0].buf = test_malloc(512);
    CHECK(route->files[0].buf != NULL);

    fail_unregister = 1;

    CHECK(esp_vfs_fat_unregister_checked("/sdcard", fs)
          == ESP_ERR_TIMEOUT);

    CHECK(route != NULL);
    CHECK(s_fat_ctxs[0] == route);
    CHECK(live_locks == 1);
    CHECK(nalloc - nfree == 3);

    fail_unregister = 0;

    CHECK(esp_vfs_fat_unregister_checked("/sdcard", fs) == ESP_OK);

    CHECK(route == NULL);
    CHECK(s_fat_ctxs[0] == NULL);
    CHECK(live_locks == 0);
    CHECK(nalloc == nfree);

    /* Exercise checked allocation-size arithmetic. */

    conf.max_files = SIZE_MAX;
    CHECK(esp_vfs_fat_register_checked(&conf, &other)
          == ESP_ERR_INVALID_SIZE);
    CHECK(other == NULL);

    printf("PASS VF01-checked-vfs alloc=%d free=%d\n",
           nalloc, nfree);
}

int main(int argc, char **argv)
{
    CHECK(argc == 2);

    if (strcmp(argv[1], "--list") == 0) {
        for (size_t i = 0; i < sizeof(cases)/sizeof(cases[0]); ++i)
            puts(cases[i].name);

        puts("VF01-checked-vfs");
        return 0;
    }

    if (strcmp(argv[1], "VF01-checked-vfs") == 0) {
        test_vfs_contract();
        return 0;
    }

    for (size_t i = 0; i < sizeof(cases)/sizeof(cases[0]); ++i) {
        if (strcmp(argv[1], cases[i].name) == 0) {
            run_case(&cases[i]);
            return 0;
        }
    }

    return 2;
}
