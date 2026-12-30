#ifndef EMU_HID_ADAPTER_H
#define EMU_HID_ADAPTER_H

#include <stdatomic.h>
#include "hid_manager.h"
#include "hid_mouse_owner.h"
#include "hid_mouse_protocol.h"

/*
 * One outstanding request.
 *
 * Exactly one designated caller owns submission,
 * collection and abandonment.
 *
 * The caller must not overlap these operations.
 * A successful submission creates one outstanding
 * transaction owned by that caller.
 *
 * Only the emulation owner executes requests,
 * changes lifecycle state and accesses the manager.
 *
 * The mailbox does not authenticate task identity.
 * The runtime must enforce both ownership roles.
 *
 * Initialization must precede concurrent access.
 */

typedef enum {
    EMU_HID_OP_BEGIN = 1,
    EMU_HID_OP_KEY,
    EMU_HID_OP_RENEW,
    EMU_HID_OP_RELEASE,
    EMU_HID_OP_END
} emu_hid_operation_t;

typedef struct {
    emu_hid_operation_t operation;
    uint64_t session;
    unsigned usage;
    bool pressed;
} emu_hid_request_t;

typedef struct {
    emu_hid_result_t result;
    uint64_t session;
    unsigned epoch;
} emu_hid_response_t;

typedef enum {
    EMU_COMBINED_OK=0, EMU_COMBINED_HID_REJECTED, EMU_COMBINED_INVALID,
    EMU_COMBINED_STALE, EMU_COMBINED_EXPIRED, EMU_COMBINED_DISABLED,
    EMU_COMBINED_SEQUENCE, EMU_COMBINED_EXHAUSTED, EMU_COMBINED_UNCERTAIN,
    EMU_COMBINED_BLOCKED, EMU_COMBINED_BUSY
} emu_combined_status_t;
typedef struct {
    emu_combined_status_t status;
    emu_hid_result_t hid_result;
    emu_mouse_result_t effect;
    uint64_t session;
} emu_combined_result_t;

struct emu_mouse_session;
typedef struct {
    emu_mouse_command_t command; /* historical request identity */
    emu_combined_result_t result;
    unsigned epoch;
} emu_hid_mouse_response_t;

typedef enum {
    EMU_HID_MAILBOX_EMPTY = 0,
    EMU_HID_MAILBOX_WRITING,
    EMU_HID_MAILBOX_PENDING,
    EMU_HID_MAILBOX_EXECUTING,
    EMU_HID_MAILBOX_DONE,
    EMU_HID_MAILBOX_READING,
    EMU_HID_MAILBOX_CANCELLED,
    EMU_HID_MAILBOX_ABANDONED
} emu_hid_mailbox_state_t;

typedef struct {
    _Atomic unsigned state;

    /*
     * Odd epoch: admission open.
     * Even epoch: admission closed.
     * Epoch zero is the initial closed state.
     * UINT_MAX - 1 is terminal closed.
     */
    _Atomic unsigned epoch;
    unsigned request_epoch;
    emu_hid_request_t request;
    emu_hid_response_t response;
    emu_hid_manager_t manager;
    /* Immutable after unpublished owner-only binding. Payloads share
     * the original state/epoch; only the designated caller reads DONE. */
    struct emu_mouse_session *mouse_session;
    bool mouse_request;
    emu_mouse_command_t command;
    emu_hid_mouse_response_t mouse_response;
} emu_hid_adapter_t;

void emu_hid_adapter_init(
    emu_hid_adapter_t *adapter,
    void (*emit)(void *, uint8_t, bool),
    void *context
);

/* Owner only, before producer publication; once bound, close is terminal.
 * Both supplied objects must outlive the adapter. No direct virtual or
 * lifecycle calls on either manager while bound. No concurrent binding. */
bool emu_hid_adapter_bind_mouse(emu_hid_adapter_t *a,
    struct emu_mouse_session *session, emu_mouse_owner_t *mouse,
    uint64_t boot_id, bool qualified);

/* Producer API. No machine callbacks. */
bool emu_hid_adapter_submit_mouse(emu_hid_adapter_t *a,
    const emu_mouse_command_t *command);
bool emu_hid_adapter_collect_mouse(emu_hid_adapter_t *a,
    emu_hid_mouse_response_t *response);
bool emu_hid_adapter_submit(
    emu_hid_adapter_t *adapter,
    const emu_hid_request_t *request
);

/*
 * Only the designated producer/response consumer
 * may abandon its outstanding request.
 *
 * true: abandonment accepted; no response is owed.
 * false: no abandonable request.
 *
 * Abandonment during execution does not prove that
 * the operation had no effect.
 */
bool emu_hid_adapter_abandon(
    emu_hid_adapter_t *adapter
);

/*
 * Response consumer API.
 *
 * Successful execution is historical.
 * Collection rejects successful responses whose
 * lifecycle epoch is no longer current.
 *
 * A lifecycle transition or lease expiration can
 * still occur immediately after collection.
 * Every subsequent request must be validated again.
 */
bool emu_hid_adapter_collect(
    emu_hid_adapter_t *adapter,
    emu_hid_response_t *response
);

/* Emulation-owner API only. */
bool emu_hid_adapter_service(
    emu_hid_adapter_t *adapter,
    uint64_t now_us
);

void emu_hid_adapter_set_accepting(
    emu_hid_adapter_t *adapter,
    bool accepting
);

/* Explicit guest pause/resume; distinct from terminal set_accepting(false).
 * Bound adapter only, emulation-owner API. */
bool emu_hid_adapter_pause(emu_hid_adapter_t *a);
bool emu_hid_adapter_resume(emu_hid_adapter_t *a);

void emu_hid_adapter_invalidate(
    emu_hid_adapter_t *adapter
);

#endif
