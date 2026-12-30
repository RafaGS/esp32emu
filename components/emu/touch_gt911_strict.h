#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
/* No dependency on ESP-IDF or on a guest machine. Single reader owner. */
typedef enum {
    TOUCH_SAMPLE_NO_DATA, TOUCH_SAMPLE_UP, TOUCH_SAMPLE_DOWN, TOUCH_SAMPLE_FAULT
} touch_sample_kind_t;
typedef struct {
    touch_sample_kind_t kind;
    uint16_t x, y;
    uint8_t track_id;
} touch_sample_t;
typedef bool (*touch_bus_read_t)(void *, uint16_t, uint8_t *, size_t);
typedef bool (*touch_bus_write_t)(void *, uint16_t, const uint8_t *, size_t);
typedef struct {
    void *ctx;
    touch_bus_read_t read;
    touch_bus_write_t write;
    uint16_t width,height;
    bool ack_uncertain;
} touch_gt911_strict_t;
touch_sample_t touch_gt911_strict_poll(touch_gt911_strict_t *);
