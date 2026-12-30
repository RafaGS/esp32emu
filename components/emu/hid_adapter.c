#include "hid_adapter.h"
#include "hid_mouse_session.h"
#include <stddef.h>
#include <limits.h>

_Static_assert(
    ATOMIC_INT_LOCK_FREE == 2,
    "HID mailbox requires lock-free unsigned atomics"
);

void emu_hid_adapter_init(
    emu_hid_adapter_t *a,
    void (*emit)(void *, uint8_t, bool),
    void *context
)
{
    atomic_init(
        &a->state,
        EMU_HID_MAILBOX_EMPTY
    );

    atomic_init(&a->epoch, 0u);
    a->request_epoch = 0u;

    a->request = (emu_hid_request_t){0};
    a->response = (emu_hid_response_t){0};

    a->mouse_session = NULL;
    a->mouse_request = false;
    a->command = (emu_mouse_command_t){0};
    a->mouse_response = (emu_hid_mouse_response_t){0};
    emu_hid_init(&a->manager, emit, context);
}

bool emu_hid_adapter_bind_mouse(emu_hid_adapter_t *a,
    emu_mouse_session_t *session, emu_mouse_owner_t *mouse,
    uint64_t boot_id, bool qualified)
{
    if (!a || a->mouse_session ||
        atomic_load_explicit(&a->state, memory_order_relaxed) != EMU_HID_MAILBOX_EMPTY ||
        !(atomic_load_explicit(&a->epoch, memory_order_relaxed) & 1u))
        return false;
    if (!emu_mouse_session_init(session, &a->manager, mouse, boot_id, qualified))
        return false;
    a->mouse_session = session;
    return true;
}

static bool submit_begin(emu_hid_adapter_t *a)
{

    const unsigned epoch = atomic_load_explicit(
        &a->epoch, memory_order_acquire
    );

    /*
     * Closed admission still permits publication
     * for explicit BLOCKED responses, but the
     * captured epoch must never be refreshed.
     */

    unsigned expected = EMU_HID_MAILBOX_EMPTY;

    if (!atomic_compare_exchange_strong_explicit(
            &a->state,
            &expected,
            EMU_HID_MAILBOX_WRITING,
            memory_order_acquire,
            memory_order_relaxed)) {
        return false;
    }

    a->request_epoch = epoch;
    return true;
}

static void publish(emu_hid_adapter_t *a)
{
    atomic_store_explicit(
        &a->state,
        EMU_HID_MAILBOX_PENDING,
        memory_order_release
    );

}

bool emu_hid_adapter_submit(emu_hid_adapter_t *a, const emu_hid_request_t *request)
{
    if (!request || !submit_begin(a)) return false;
    a->mouse_request = false;
    a->request = *request;
    publish(a);
    return true;
}

bool emu_hid_adapter_submit_mouse(emu_hid_adapter_t *a,
    const emu_mouse_command_t *command)
{
    if (!command || !a->mouse_session ||
        (command->op != EMU_MOUSE_OP_ACTIVATE && command->op != EMU_MOUSE_OP_REPORT) ||
        !submit_begin(a)) return false;
    a->mouse_request = true;
    a->command = *command;
    publish(a);
    return true;
}

bool emu_hid_adapter_abandon(
    emu_hid_adapter_t *a
)
{
    unsigned state = atomic_load_explicit(
        &a->state, memory_order_acquire
    );

    for (;;) {
        unsigned target;

        switch (state) {
        case EMU_HID_MAILBOX_PENDING:
            target = EMU_HID_MAILBOX_CANCELLED;
            break;

        case EMU_HID_MAILBOX_EXECUTING:
        case EMU_HID_MAILBOX_DONE:
            target = EMU_HID_MAILBOX_ABANDONED;
            break;

        default:
            return false;
        }

        if (atomic_compare_exchange_weak_explicit(
                &a->state,
                &state,
                target,
                memory_order_acq_rel,
                memory_order_acquire)) {
            return true;
        }
    }
}

bool emu_hid_adapter_collect(
    emu_hid_adapter_t *a,
    emu_hid_response_t *response
)
{
    if (response == NULL) {
        return false;
    }

    unsigned expected = EMU_HID_MAILBOX_DONE;

    if (!atomic_compare_exchange_strong_explicit(
            &a->state,
            &expected,
            EMU_HID_MAILBOX_READING,
            memory_order_acquire,
            memory_order_relaxed)) {
        return false;
    }

    if (a->mouse_request) {
        atomic_store_explicit(&a->state, EMU_HID_MAILBOX_DONE, memory_order_release);
        return false;
    }
    *response = a->response;

    const unsigned current_epoch =
        atomic_load_explicit(
            &a->epoch, memory_order_acquire
        );

    if (response->result == EMU_HID_OK &&
        (response->epoch != current_epoch ||
         (current_epoch & 1u) == 0u)) {
        response->result = EMU_HID_STALE_SESSION;
        response->session = 0;
    }

    atomic_store_explicit(
        &a->state,
        EMU_HID_MAILBOX_EMPTY,
        memory_order_release
    );

    return true;
}

bool emu_hid_adapter_collect_mouse(emu_hid_adapter_t *a,
    emu_hid_mouse_response_t *response)
{
    if (!response) return false;
    unsigned expected = EMU_HID_MAILBOX_DONE;
    if (!atomic_compare_exchange_strong_explicit(&a->state, &expected,
        EMU_HID_MAILBOX_READING, memory_order_acquire, memory_order_relaxed))
        return false;
    if (!a->mouse_request) {
        atomic_store_explicit(&a->state, EMU_HID_MAILBOX_DONE, memory_order_release);
        return false;
    }
    *response = a->mouse_response;
    unsigned epoch = atomic_load_explicit(&a->epoch, memory_order_acquire);
    if (response->result.status == EMU_COMBINED_OK &&
        (epoch != response->epoch || !(epoch & 1u))) {
        /* Historical callback may have run; never replay on stale. */
        response->result.status = EMU_COMBINED_STALE;
        response->result.hid_result = EMU_HID_STALE_SESSION;
        response->result.session = 0;
    }
    atomic_store_explicit(&a->state, EMU_HID_MAILBOX_EMPTY, memory_order_release);
    return true;
}

static emu_combined_result_t rejected(emu_combined_status_t s)
{
    return (emu_combined_result_t){s, EMU_HID_BLOCKED, EMU_MOUSE_LOGICAL_ONLY, 0};
}
static void close_if_fault(emu_hid_adapter_t *a)
{
    if (a->mouse_session && a->mouse_session->closed)
        emu_hid_adapter_set_accepting(a, false);
}

bool emu_hid_adapter_service(
    emu_hid_adapter_t *a,
    uint64_t now_us
)
{
    /*
     * Expiration is serviced even when the mailbox
     * is empty or a previous response is uncollected.
     */

    if (!a->mouse_session) (void)emu_hid_expire(&a->manager, now_us);

    unsigned expected = EMU_HID_MAILBOX_CANCELLED;

    if (atomic_compare_exchange_strong_explicit(
            &a->state,
            &expected,
            EMU_HID_MAILBOX_EXECUTING,
            memory_order_acquire,
            memory_order_relaxed)) {

        /*
         * Even a cancelled KEY UP may leave an
         * earlier KEY DOWN active.
         *
         * Reconcile virtual ownership before
         * allowing another transaction.
         */
        emu_hid_adapter_invalidate(a);

        atomic_store_explicit(
            &a->state,
            EMU_HID_MAILBOX_EMPTY,
            memory_order_release
        );
        return true;
    }

    expected = EMU_HID_MAILBOX_ABANDONED;

    if (atomic_compare_exchange_strong_explicit(
            &a->state,
            &expected,
            EMU_HID_MAILBOX_EXECUTING,
            memory_order_acquire,
            memory_order_relaxed)) {
        emu_hid_adapter_invalidate(a);

        atomic_store_explicit(
            &a->state,
            EMU_HID_MAILBOX_EMPTY,
            memory_order_release
        );
        return true;
    }

    expected = EMU_HID_MAILBOX_PENDING;

    if (!atomic_compare_exchange_strong_explicit(
            &a->state,
            &expected,
            EMU_HID_MAILBOX_EXECUTING,
            memory_order_acquire,
            memory_order_relaxed)) {
        /* No owned request: poll even with an uncollected response. */
        if (a->mouse_session) {
            (void)emu_mouse_session_poll(a->mouse_session, now_us);
            close_if_fault(a);
        }
        return false;
    }

    const emu_hid_request_t r = a->request;

    emu_hid_response_t response = {
        .result = EMU_HID_INVALID,
        .session = 0,
        .epoch = a->request_epoch
    };

    const unsigned current_epoch =
        atomic_load_explicit(
            &a->epoch, memory_order_acquire
        );

    if (a->mouse_request) {
        emu_combined_result_t result;
        if (a->request_epoch != current_epoch)
            result = rejected(EMU_COMBINED_STALE);
        else if (!(current_epoch & 1u))
            result = rejected(EMU_COMBINED_BLOCKED);
        else
            result = emu_mouse_session_command(a->mouse_session, &a->command, now_us);
        a->mouse_response = (emu_hid_mouse_response_t){a->command, result, a->request_epoch};
    } else if (a->request_epoch != current_epoch) {
        response.result = EMU_HID_STALE_SESSION;
    } else if ((current_epoch & 1u) == 0u) {
        response.result = EMU_HID_BLOCKED;
    } else if (a->mouse_session) {
        emu_combined_result_t result = emu_mouse_session_v1(a->mouse_session, &r, now_us);
        response.result = result.status == EMU_COMBINED_OK ||
            result.status == EMU_COMBINED_HID_REJECTED ? result.hid_result : EMU_HID_BLOCKED;
        response.session = result.session;
    } else switch (r.operation) {
    case EMU_HID_OP_BEGIN:
        response.result = emu_hid_begin(
            &a->manager,
            now_us,
            &response.session
        );
        break;

    case EMU_HID_OP_KEY:
        response.result = emu_hid_virtual_key(
            &a->manager,
            r.session,
            r.usage,
            r.pressed,
            now_us
        );
        break;

    case EMU_HID_OP_RENEW:
        response.result = emu_hid_renew(
            &a->manager,
            r.session,
            now_us
        );
        break;

    case EMU_HID_OP_RELEASE:
        response.result = emu_hid_virtual_release(
            &a->manager,
            r.session,
            now_us
        );
        break;

    case EMU_HID_OP_END:
        response.result = emu_hid_end(
            &a->manager,
            r.session,
            now_us
        );
        break;

    default:
        break;
    }

    a->response = response;
    /* Epoch rejection bypasses the facade, so poll even on that path. */
    if (a->mouse_session) {
        (void)emu_mouse_session_poll(a->mouse_session, now_us);
        close_if_fault(a);
    }

    expected = EMU_HID_MAILBOX_EXECUTING;

    if (!atomic_compare_exchange_strong_explicit(
            &a->state,
            &expected,
            EMU_HID_MAILBOX_DONE,
            memory_order_release,
            memory_order_relaxed)) {

        /*
         * Only the designated response consumer
         * can have abandoned this execution.
         *
         * The owner reconciles virtual HID state
         * before making the mailbox reusable.
         */
        emu_hid_adapter_invalidate(a);

        atomic_store_explicit(
            &a->state,
            EMU_HID_MAILBOX_EMPTY,
            memory_order_release
        );
    }

    return true;
}

/*
 * Owner-only lifecycle operations.
 *
 * Never wrap the generation counter.
 * At exhaustion, admission remains closed.
 */
void emu_hid_adapter_set_accepting(
    emu_hid_adapter_t *a,
    bool accepting
)
{
    unsigned epoch = atomic_load_explicit(
        &a->epoch, memory_order_relaxed
    );

    const bool was_open = (epoch & 1u) != 0u;

    if (a->mouse_session) {
        if (accepting) return; /* already open or terminal; never reopen */
        if (was_open) atomic_store_explicit(&a->epoch, epoch + 1u, memory_order_release);
        (void)emu_mouse_session_close(a->mouse_session);
        return;
    }
    if (accepting && epoch >= UINT_MAX - 1u) {
        emu_hid_set_accepting(&a->manager, false);
        return;
    }

    if (accepting == was_open) {
        return;
    }

    if (!accepting) {
        atomic_store_explicit(
            &a->epoch,
            epoch + 1u,
            memory_order_release
        );

        emu_hid_set_accepting(&a->manager, false);
        emu_hid_quiesce(&a->manager);

        return;
    }

    emu_hid_set_accepting(&a->manager, true);

    atomic_store_explicit(
        &a->epoch,
        epoch + 1u,
        memory_order_release
    );
}

bool emu_hid_adapter_pause(emu_hid_adapter_t *a)
{
    if (!a->mouse_session) return false;
    unsigned epoch = atomic_load_explicit(&a->epoch, memory_order_relaxed);
    if (epoch & 1u) {
        ++epoch;
        atomic_store_explicit(&a->epoch, epoch, memory_order_release);
    }
    if (epoch >= UINT_MAX - 1u) {
        (void)emu_mouse_session_close(a->mouse_session);
        return false;
    }
    emu_combined_result_t r = emu_mouse_session_pause(a->mouse_session);
    if (r.status != EMU_COMBINED_OK) {
        (void)emu_mouse_session_close(a->mouse_session);
        return false;
    }
    return true;
}

bool emu_hid_adapter_resume(emu_hid_adapter_t *a)
{
    if (!a->mouse_session) return false;
    unsigned epoch = atomic_load_explicit(&a->epoch, memory_order_relaxed);
    if (epoch & 1u) return a->manager.accepting && !a->mouse_session->closed && !a->mouse_session->paused;
    if (epoch >= UINT_MAX - 1u || !emu_mouse_session_resume(a->mouse_session)) {
        (void)emu_mouse_session_close(a->mouse_session);
        return false;
    }
    atomic_store_explicit(&a->epoch, epoch + 1u, memory_order_release);
    return true;
}

void emu_hid_adapter_invalidate(
    emu_hid_adapter_t *a
)
{
    const unsigned epoch = atomic_load_explicit(
        &a->epoch, memory_order_relaxed
    );

    /*
     * Virtual transaction recovery is not a guest
     * lifecycle transition.
     *
     * Preserve physical ownership while invalidating
     * the virtual session and its response generation.
     */
    if (a->mouse_session) {
        if (!(epoch & 1u)) return;
        atomic_store_explicit(&a->epoch, epoch + 1u, memory_order_release);
        emu_combined_result_t result = emu_mouse_session_invalidate(a->mouse_session);
        if (result.status != EMU_COMBINED_OK || epoch + 1u >= UINT_MAX - 1u) {
            (void)emu_mouse_session_close(a->mouse_session);
            return;
        }
        atomic_store_explicit(&a->epoch, epoch + 2u, memory_order_release);
        return;
    }
    if ((epoch & 1u) == 0u) {
        emu_hid_invalidate(&a->manager);
        return;
    }

    atomic_store_explicit(
        &a->epoch,
        epoch + 1u,
        memory_order_release
    );

    emu_hid_set_accepting(&a->manager, false);
    emu_hid_invalidate(&a->manager);

    /*
     * Never wrap the epoch.
     *
     * Terminal exhaustion cannot reopen admission.
     * In that exceptional case, release every source
     * because the adapter is permanently closed.
     */
    if (epoch + 1u >= UINT_MAX - 1u) {
        emu_hid_quiesce(&a->manager);
        return;
    }

    emu_hid_set_accepting(&a->manager, true);

    atomic_store_explicit(
        &a->epoch,
        epoch + 2u,
        memory_order_release
    );
}
