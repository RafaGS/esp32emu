#include <stdio.h>
#include <stdbool.h>
#include "esp_vfs_fat.h"
#include "ff.h"
#include "ffconf.h"

#if FF_FS_EXFAT != 1
#error "Local exFAT support required"
#endif

#if FF_FS_REENTRANT != 1
#error "Reentrant FatFs required"
#endif

#if FF_USE_LFN != 3
#error "Heap-based LFN support required"
#endif

#define STR1(x) #x
#define STR(x) STR1(x)

#pragma message("SD03_CFG FF_FS_EXFAT=" STR(FF_FS_EXFAT))
#pragma message("SD03_CFG FF_FS_REENTRANT=" STR(FF_FS_REENTRANT))
#pragma message("SD03_CFG FF_USE_LFN=" STR(FF_USE_LFN))
#pragma message("SD03_CFG FF_MULTI_PARTITION=" STR(FF_MULTI_PARTITION))
#pragma message("SD03_CFG FF_USE_TRIM=" STR(FF_USE_TRIM))
#pragma message("SD03_CFG FF_VOLUMES=" STR(FF_VOLUMES))
#pragma message("SD03_CFG FF_FS_LOCK=" STR(FF_FS_LOCK))
#pragma message("SD03_CFG FF_USE_DYN_BUFFER=" STR(FF_USE_DYN_BUFFER))

#define PROBE(name) \
    static __typeof__(&name) volatile probe_##name = &name

PROBE(esp_vfs_fat_sdmmc_mount_ex);
PROBE(esp_vfs_fat_sdmmc_mount);
PROBE(esp_vfs_fat_sdspi_mount);
PROBE(esp_vfs_fat_sdcard_unmount);
PROBE(esp_vfs_fat_sdcard_format_cfg);

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
PROBE(esp_vfs_fat_sdmmc_unmount);
#pragma GCC diagnostic pop

void app_main(void)
{
    bool linked = true;

    linked &= probe_esp_vfs_fat_sdmmc_mount_ex != NULL;
    linked &= probe_esp_vfs_fat_sdmmc_mount != NULL;
    linked &= probe_esp_vfs_fat_sdspi_mount != NULL;
    linked &= probe_esp_vfs_fat_sdcard_unmount != NULL;
    linked &= probe_esp_vfs_fat_sdcard_format_cfg != NULL;
    linked &= probe_esp_vfs_fat_sdmmc_unmount != NULL;

    printf("PATCH-SD-03: %s\n", linked ? "linked" : "missing");
}
