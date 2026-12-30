#ifndef EMU_HID_DISPATCH_H
#define EMU_HID_DISPATCH_H

#include "hid_protocol.h"
#include "hid_requester.h"

#define EMU_HID_REPLY_CAPACITY 96u

typedef emu_hid_call_result_t (*emu_hid_dispatch_call_t)(
    void *context,
    const emu_hid_request_t *request,
    emu_hid_response_t *response,
    uint64_t timeout_us
);

typedef struct {
    bool managed;
    uint64_t boot_id;
    emu_hid_dispatch_call_t call;
    void *context;
} emu_hid_dispatch_t;

typedef struct {
    char text[EMU_HID_REPLY_CAPACITY];
    size_t length;
} emu_hid_reply_t;

/*
 * Single serialized console caller.
 * Configuration immutable during dispatch.
 * Input, configuration and reply must not overlap.
 * Reply includes LF and a terminating NUL.
 * Length excludes NUL.
 *
 * False means no response was produced.
 * True means a response was encoded, not necessarily
 * that the requested operation succeeded.
 */
bool emu_hid_dispatch(
    const emu_hid_dispatch_t *dispatch,
    const char *line,
    size_t length,
    emu_hid_reply_t *reply
);

/* Separate opt-in config, leaving legacy layout/API untouched. Both
 * operations structurally share this single published requester.
 * Qualification is route capability, not live guest readiness.
 * Only one serialized console caller invokes the dispatcher. */
typedef struct {
    bool managed;
    uint64_t boot_id;
    bool mouse_qualified;
    emu_hid_requester_t *requester;
} emu_hid_combined_dispatch_t;

bool emu_hid_dispatch_combined(const emu_hid_combined_dispatch_t *dispatch,
    const char *line, size_t length, emu_hid_reply_t *reply);

/* Pure encoder for a validated A/M command and historical call result.
 * Never executes or retries a request. Also used for fault-injection tests. */
bool emu_hid_mouse_dispatch_reply(const emu_mouse_command_t *command,
    emu_hid_call_result_t call, const emu_hid_mouse_response_t *response,
    emu_hid_reply_t *reply);

#endif
