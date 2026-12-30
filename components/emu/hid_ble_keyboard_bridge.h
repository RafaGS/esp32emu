#pragma once
#include "hid_physical.h"
#include "emu/ble_hid_keyboard_source.h"
#define EMU_BLE_KEYBOARD_SLOTS 2u
typedef struct {
    uint64_t incarnation,acquisition;
    bool connected,pending;
    ble_hid_keyboard_ticket_t ticket;
} emu_ble_keyboard_connection_t;
typedef struct {
    emu_hid_physical_t *physical;
    emu_ble_keyboard_connection_t connections[EMU_BLE_KEYBOARD_SLOTS];
} emu_ble_keyboard_bridge_t;
/* Fresh unpublished storage. Producer owns state exclusively; owner
 * services physical rings. Slots 1/2 must have no other producer. */
bool emu_ble_keyboard_bridge_init(emu_ble_keyboard_bridge_t *,emu_hid_physical_t *);
ble_hid_keyboard_source_callbacks_t emu_ble_keyboard_bridge_callbacks(emu_ble_keyboard_bridge_t *);
