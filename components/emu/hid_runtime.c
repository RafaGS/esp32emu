#include "hid_runtime.h"
#include "hid_mouse_session.h"

#include <limits.h>
#include <stddef.h>

void emu_hid_runtime_init(
    emu_hid_runtime_t *r,
    emu_hid_emit_t emit,
    void *context
)
{
    emu_hid_adapter_init(
        &r->adapter, emit, context
    );

    emu_hid_physical_init(&r->physical);

    r->running = false;
    r->mouse_ingress = NULL;
}

bool emu_hid_runtime_init_combined(emu_hid_runtime_t *r,
    emu_hid_emit_t key_emit, void *key_context,
    emu_mouse_owner_t *mouse, emu_mouse_session_t *session,
    emu_mouse_emit_t mouse_emit, void *mouse_context,
    uint64_t boot_id, bool qualified)
{
    emu_hid_runtime_init(r, key_emit, key_context);
    if (!key_emit || !mouse || !session || !mouse_emit || !boot_id) return false;
    if (!emu_mouse_owner_init(mouse, mouse_emit, mouse_context)) return false;
    emu_hid_adapter_set_accepting(&r->adapter, true);
    if (!emu_hid_adapter_bind_mouse(&r->adapter, session, mouse, boot_id, qualified)) {
        emu_hid_adapter_set_accepting(&r->adapter, false);
        (void)emu_mouse_owner_close(mouse);
        return false;
    }
    return emu_hid_adapter_pause(&r->adapter);
}

bool emu_hid_runtime_bind_mouse_ingress(emu_hid_runtime_t *r,emu_mouse_ingress_t *ingress)
{
    if(!r||!ingress||r->mouse_ingress||r->running||!r->adapter.mouse_session||
       !r->adapter.mouse_session->paused||r->adapter.mouse_session->closed||
       emu_hid_physical_epoch(&r->physical)!=0u) return false;
    emu_mouse_ingress_init(ingress,&r->physical,r->adapter.mouse_session->mouse);
    r->mouse_ingress=ingress;
    return true;
}

void emu_hid_runtime_shutdown(emu_hid_runtime_t *r)
{
    emu_hid_physical_close(&r->physical);
    emu_hid_adapter_set_accepting(&r->adapter, false);
    r->running = false;
}

void emu_hid_runtime_enter(
    emu_hid_runtime_t *r
)
{
    if (r->running) {
        return;
    }

    /*
     * Preflight terminal exhaustion before opening
     * either transport.
     *
     * Lifecycle changes are owner-only.
     */
    const unsigned virtual_epoch =
        atomic_load_explicit(
            &r->adapter.epoch,
            memory_order_relaxed
        );

    const unsigned physical_epoch =
        emu_hid_physical_epoch(&r->physical);

    if (virtual_epoch >= UINT_MAX - 1u ||
        physical_epoch >= UINT_MAX - 1u) {
        emu_hid_runtime_shutdown(r);
        return;
    }

    /*
     * The manager must accept input before physical
     * producers are admitted.
     */
    if (r->adapter.mouse_session) {
        if (!emu_hid_adapter_resume(&r->adapter)) {
            emu_hid_runtime_shutdown(r);
            return;
        }
    } else emu_hid_adapter_set_accepting(&r->adapter, true);

    if (!r->adapter.manager.accepting ||
        !emu_hid_physical_open(&r->physical)) {
        emu_hid_runtime_shutdown(r);
        return;
    }

    r->running = true;
}

void emu_hid_runtime_leave(
    emu_hid_runtime_t *r
)
{
    /*
     * Close physical admission before closing
     * virtual admission and quiescing all sources.
     *
     * Reports already being published retain their
     * original epoch and cannot survive reopening.
     */
    emu_hid_physical_close(&r->physical);

    if (r->adapter.mouse_session) {
        if (emu_hid_physical_epoch(&r->physical) >= UINT_MAX - 1u ||
            !emu_hid_adapter_pause(&r->adapter))
            emu_hid_runtime_shutdown(r);
    } else emu_hid_adapter_set_accepting(&r->adapter, false);

    r->running = false;
}

void emu_hid_runtime_service(
    emu_hid_runtime_t *r,
    uint64_t now_us
)
{
    /*
     * Service virtual expiry and mailbox recovery
     * even while the runtime is closed.
     */
    (void)emu_hid_adapter_service(
        &r->adapter, now_us
    );

    /*
     * Virtual recovery normally preserves physical
     * ownership. Terminal adapter exhaustion is
     * exceptional and must close the entire runtime.
     */
    if (r->running &&
        !r->adapter.manager.accepting) {
        emu_hid_runtime_shutdown(r);
    }

    /*
     * Fixed service budget:
     * one queued report per physical source.
     *
     * Closed epochs are serviced too, allowing
     * bounded stale-report cleanup.
     */
    for (unsigned source = 1u;
         source < EMU_HID_SOURCES;
         source++) {
        (void)emu_hid_physical_service(
            &r->physical,
            &r->adapter.manager,
            source
        );
    }
    if(r->mouse_ingress){
        for(unsigned slot=1;slot<EMU_MOUSE_SOURCES;slot++){
            if(emu_mouse_ingress_service(r->mouse_ingress,slot)==EMU_MOUSE_INGRESS_FATAL){
                /* No further mouse report after uncertainty. Closing the
                 * physical gate first also prevents fresh admission. */
                emu_hid_runtime_shutdown(r);
                break;
            }
        }
    }

}
