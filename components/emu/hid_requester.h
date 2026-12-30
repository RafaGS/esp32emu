#ifndef EMU_HID_REQUESTER_H
#define EMU_HID_REQUESTER_H

#include "hid_adapter.h"

#define EMU_HID_REQUEST_TIMEOUT_US UINT64_C(500000)

typedef enum {
    EMU_HID_CALL_COMPLETED = 0,
    EMU_HID_CALL_NOT_READY,
    EMU_HID_CALL_BUSY,
    EMU_HID_CALL_INVALID,
    EMU_HID_CALL_TIMEOUT_UNCERTAIN,
    EMU_HID_CALL_CLOCK_ERROR,
    EMU_HID_CALL_RECOVERY_ERROR
} emu_hid_call_result_t;

typedef uint64_t (*emu_hid_clock_t)(void *context);
typedef void (*emu_hid_wait_t)(void *context);

typedef struct {
    _Atomic unsigned ready;
    _Atomic unsigned caller_active;

    emu_hid_adapter_t *adapter;

    emu_hid_clock_t clock;
    emu_hid_wait_t wait;

    void *context;
} emu_hid_requester_t;

#define EMU_HID_REQUESTER_INITIALIZER {0}

/*
 * Publish exactly once, after adapter initialization.
 *
 * The adapter and requester must remain alive for
 * the complete lifetime of all callers.
 *
 * Publication is owner-only and is never repeated
 * on guest reset or restart.
 */

void emu_hid_requester_publish(
    emu_hid_requester_t *requester,
    emu_hid_adapter_t *adapter,
    emu_hid_clock_t clock,
    emu_hid_wait_t wait,
    void *context
);

/*
 * Task-context only.
 *
 * All adapter caller-side operations must use
 * this interface exclusively.
 *
 * The caller gate serializes submit, collect
 * and abandon across concurrent tasks.
 *
 * The emulation owner must never call this
 * blocking interface.
 *
 * COMPLETED means that a response was collected,
 * not necessarily that response.result is OK.
 *
 * TIMEOUT_UNCERTAIN means that execution may
 * already have occurred. Never retry implicitly.
 */

emu_hid_call_result_t emu_hid_requester_call(
    emu_hid_requester_t *requester,
    const emu_hid_request_t *request,
    emu_hid_response_t *response,
    uint64_t timeout_us
);

/* Same ready publication, caller gate, timeout and abandonment as v1.
 * Only ACTIVATE/REPORT are submitted; PROBE is dispatch-local. */
emu_hid_call_result_t emu_hid_requester_call_mouse(
    emu_hid_requester_t *requester,
    const emu_mouse_command_t *request,
    emu_hid_mouse_response_t *response,
    uint64_t timeout_us
);

#endif
