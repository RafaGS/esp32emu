#ifndef EMU_HID_BLE_MOUSE_BRIDGE_H
#define EMU_HID_BLE_MOUSE_BRIDGE_H
#include "hid_mouse_ingress.h"
#include "emu/ble_hid_mouse_source.h"
#define EMU_BLE_MOUSE_SLOTS 2u
typedef struct {
    uint64_t incarnation,acquisition;
    bool connected,pending;
    ble_hid_mouse_ticket_t pending_ticket;
    int rem_x,rem_y;
    emu_mouse_ingress_token_t residual_token;
} emu_ble_mouse_connection_t;
/* Only designated NimBLE producer accesses connections. Runtime and ingress
 * must already be initialized and remain live. Divider immutable 1..8. */
typedef struct {
    emu_mouse_ingress_t *ingress;
    unsigned divider;
    emu_ble_mouse_connection_t connections[EMU_BLE_MOUSE_SLOTS];
} emu_ble_mouse_bridge_t;
bool emu_ble_mouse_bridge_init(emu_ble_mouse_bridge_t *b,emu_mouse_ingress_t *ingress,unsigned divider);
ble_hid_mouse_source_callbacks_t emu_ble_mouse_bridge_callbacks(emu_ble_mouse_bridge_t *b);
#endif
