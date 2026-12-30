#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Synchronous NimBLE host-task callbacks; no pointers retained. Source
 * IDs 1/2 denote connection slots, incarnation survives slot reuse.
 * Ticket is captured before packet copying, consumed once without restamp. */
typedef struct {
    unsigned source;
    uint64_t incarnation,acquisition;
    unsigned epoch,generation;
} ble_hid_mouse_ticket_t;
typedef struct {
    void *context;
    bool (*connect)(void *,unsigned,uint64_t);
    bool (*acquire)(void *,unsigned,uint64_t,ble_hid_mouse_ticket_t *);
    bool (*report)(void *,const ble_hid_mouse_ticket_t *,const uint8_t *,size_t);
    void (*disconnect)(void *,unsigned,uint64_t);
} ble_hid_mouse_source_callbacks_t;
