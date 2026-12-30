#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
/* Synchronous NimBLE host-task callbacks. Slots 1/2, incarnation survives
 * reuse; acquire before copying the qualified Boot Keyboard Input report.
 * Each ticket is consumed once. NULL report represents acquisition loss. */
typedef struct {
    unsigned source;
    uint64_t incarnation,acquisition;
    unsigned epoch,generation;
} ble_hid_keyboard_ticket_t;
typedef struct {
    void *context;
    bool (*connect)(void *,unsigned,uint64_t);
    bool (*acquire)(void *,unsigned,uint64_t,ble_hid_keyboard_ticket_t *);
    bool (*report)(void *,const ble_hid_keyboard_ticket_t *,const uint8_t *,size_t);
    void (*disconnect)(void *,unsigned,uint64_t);
} ble_hid_keyboard_source_callbacks_t;
