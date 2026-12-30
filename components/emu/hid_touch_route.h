#pragma once
#include "hid_touchpad_bridge.h"
#include "touch_gt911_strict.h"
/* The timeout is a bench hypothesis, not a GT911 timing guarantee. */
#define EMU_TOUCH_FRESHNESS_TRIAL_US UINT64_C(250000)
typedef struct {
    bool need_up,down,zone_contact,setup_armed,have_ticket,have_clock;
    uint64_t since,last_fresh,last_now;
    uint8_t track_id;
    emu_mouse_ingress_token_t ticket;
} emu_touch_route_t;
#define EMU_TOUCH_ROUTE_INITIALIZER {.need_up=true}
/* Supervisor only. Ticket is acquired before the read and never refreshed.
 * x/y are already in picture coordinates. UP/NO_DATA ignore x/y/view. */
bool emu_touch_route_poll(emu_touch_route_t *,emu_touchpad_bridge_t *,
    const emu_mouse_ingress_token_t *,uint64_t now,bool eligible,
    touch_sample_kind_t,uint8_t track_id,bool in_zone,int x,int y,
    const emu_touchpad_view_t *,uint64_t stale_us,uint64_t setup_hold_us);
