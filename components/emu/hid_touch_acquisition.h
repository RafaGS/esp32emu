#pragma once
#include <stdatomic.h>
#include "hid_touch_route.h"
/* One supervisor, one worker; static lifetime. No cancellation or replacement
 * of an outstanding request. Request metadata is supervisor-private. */
typedef enum {EMU_TOUCH_ACQ_IDLE,EMU_TOUCH_ACQ_REQUEST,EMU_TOUCH_ACQ_WORK,
              EMU_TOUCH_ACQ_READY} emu_touch_acq_state_t;
typedef enum {EMU_TOUCH_ACQ_EMPTY,EMU_TOUCH_ACQ_WAIT,EMU_TOUCH_ACQ_SAMPLE,
              EMU_TOUCH_ACQ_LOST} emu_touch_acq_result_t;
typedef struct {
    _Atomic unsigned state;
    touch_sample_t sample; /* worker writes, supervisor reads after READY */
    emu_mouse_ingress_token_t ticket;
    uint64_t requested_us;
    bool retired;
} emu_touch_acq_t;
#define EMU_TOUCH_ACQ_INITIALIZER {0}
typedef struct {
    touch_sample_t sample;
    emu_mouse_ingress_token_t ticket;
    uint64_t requested_us;
} emu_touch_acq_reply_t;
bool emu_touch_acq_request(emu_touch_acq_t *,emu_mouse_ingress_token_t,uint64_t);
bool emu_touch_acq_worker_claim(emu_touch_acq_t *);
bool emu_touch_acq_worker_complete(emu_touch_acq_t *,touch_sample_t);
/* Supervisor must call on every tick, including gate closed or pause lock
 * unavailable. LOST never clears REQUEST/WORK; a late completion is drained
 * and discarded before the slot becomes reusable. */
emu_touch_acq_result_t emu_touch_acq_poll(emu_touch_acq_t *,
    const emu_mouse_ingress_token_t *current,uint64_t now,uint64_t budget,
    emu_touch_acq_reply_t *);
