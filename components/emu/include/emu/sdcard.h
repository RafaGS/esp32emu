#pragma once

#include <stdbool.h>
#include <stdint.h>

#define SDCARD_MOUNT_POINT "/sdcard"

typedef enum {
    SDCARD_STATE_UNTRIED = 0,
    SDCARD_STATE_MOUNTING,
    SDCARD_STATE_MOUNTED,
    SDCARD_STATE_UNAVAILABLE,
    SDCARD_STATE_UNCERTAIN,
} sdcard_mount_state_t;

typedef struct {
    char name[16];
    unsigned manufacturer_id;

    bool is_mmc;
    bool high_capacity;

    uint64_t capacity_bytes;

    int sector_size;
    int bus_width;
    int max_freq_khz;
    int real_freq_khz;
} sdcard_info_t;

/*
 * One native SDMMC mount attempt per boot.
 *
 * Repeated calls after success return true without remounting.
 * A failed attempt is not retried.
 *
 * After a false result, only SDCARD_STATE_UNAVAILABLE permits
 * startup to continue without SD storage.
 *
 * SDCARD_STATE_UNCERTAIN requires fail-closed startup.
 */
bool sdcard_mount(void);

sdcard_mount_state_t sdcard_mount_state(void);

/* Immutable card information, available only after successful mount. */
bool sdcard_info(sdcard_info_t *info);

/* Filesystem capacity and available space, in bytes. */
bool sdcard_space(uint64_t *total, uint64_t *free_bytes);
