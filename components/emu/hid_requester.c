#include "hid_requester.h"

#include <stddef.h>

_Static_assert(
    ATOMIC_INT_LOCK_FREE == 2,
    "Requester requires lock-free unsigned atomics"
);

void emu_hid_requester_publish(
    emu_hid_requester_t *r,
    emu_hid_adapter_t *adapter,
    emu_hid_clock_t clock,
    emu_hid_wait_t wait,
    void *context
)
{
    r->adapter = adapter;
    r->clock = clock;
    r->wait = wait;
    r->context = context;

    atomic_store_explicit(
        &r->ready,
        1u,
        memory_order_release
    );
}

static emu_hid_call_result_t cancel_request(
    emu_hid_requester_t *r,
    emu_hid_call_result_t reason
)
{
    /*
     * Never collect after the deadline and then
     * silently report success.
     *
     * Abandonment delegates reconciliation to
     * the emulation owner.
     */

    if (!emu_hid_adapter_abandon(r->adapter)) {
        return EMU_HID_CALL_RECOVERY_ERROR;
    }

    return reason;
}

static emu_hid_call_result_t call_shared(
    emu_hid_requester_t *r,
    const emu_hid_request_t *request,
    emu_hid_response_t *response,
    const emu_mouse_command_t *mouse,
    emu_hid_mouse_response_t *mouse_response,
    uint64_t timeout_us)
{
    if (atomic_load_explicit(
        &r->ready,
        memory_order_acquire
    ) == 0u) {
        return EMU_HID_CALL_NOT_READY;
    }

    unsigned expected = 0u;

    if (!atomic_compare_exchange_strong_explicit(
        &r->caller_active,
        &expected,
        1u,
        memory_order_acquire,
        memory_order_relaxed
    )) {
        return EMU_HID_CALL_BUSY;
    }

    emu_hid_call_result_t result =
        EMU_HID_CALL_INVALID;

    if (r->adapter == NULL ||
        r->clock == NULL ||
        r->wait == NULL) {
        goto out;
    }

    if (mouse && !r->adapter->mouse_session) {
        result = EMU_HID_CALL_NOT_READY;
        goto out;
    }

    const uint64_t start =
        r->clock(r->context);

    uint64_t previous = start;

    if (!(mouse ? emu_hid_adapter_submit_mouse(r->adapter, mouse)
                : emu_hid_adapter_submit(r->adapter, request))) {
        result = EMU_HID_CALL_BUSY;
        goto out;
    }

    for (;;) {
        const uint64_t now =
            r->clock(r->context);

        if (now < previous) {
            result = cancel_request(
                r,
                EMU_HID_CALL_CLOCK_ERROR
            );

            break;
        }

        previous = now;

        if (now - start >= timeout_us) {
            result = cancel_request(
                r,
                EMU_HID_CALL_TIMEOUT_UNCERTAIN
            );

            break;
        }

        if (mouse ? emu_hid_adapter_collect_mouse(r->adapter, mouse_response)
                  : emu_hid_adapter_collect(r->adapter, response)) {
            result = EMU_HID_CALL_COMPLETED;
            break;
        }

        r->wait(r->context);
    }

out:
    atomic_store_explicit(
        &r->caller_active,
        0u,
        memory_order_release
    );

    return result;
}

emu_hid_call_result_t emu_hid_requester_call(
    emu_hid_requester_t *r, const emu_hid_request_t *request,
    emu_hid_response_t *response, uint64_t timeout_us)
{
    if (!r || !request || !response || !timeout_us) return EMU_HID_CALL_INVALID;
    *response = (emu_hid_response_t){.result=EMU_HID_INVALID};
    return call_shared(r, request, response, NULL, NULL, timeout_us);
}

emu_hid_call_result_t emu_hid_requester_call_mouse(
    emu_hid_requester_t *r, const emu_mouse_command_t *request,
    emu_hid_mouse_response_t *response, uint64_t timeout_us)
{
    if (!r || !request || !response || !timeout_us) return EMU_HID_CALL_INVALID;
    *response = (emu_hid_mouse_response_t){
        .result={.status=EMU_COMBINED_INVALID,.hid_result=EMU_HID_INVALID}};
    if (request->op != EMU_MOUSE_OP_ACTIVATE && request->op != EMU_MOUSE_OP_REPORT)
        return EMU_HID_CALL_INVALID;
    return call_shared(r, NULL, NULL, request, response, timeout_us);
}
