#ifndef EMU_HID_RUNTIME_H
#define EMU_HID_RUNTIME_H

#include "hid_adapter.h"
#include "hid_physical.h"
#include "hid_mouse_ingress.h"

/*
 * Runtime owner:
 *     emulation_task
 *
 * Initialization:
 *     before the owner begins servicing requests.
 *
 * The adapter is never reinitialized on guest reset.
 * Session counters survive guest lifecycle transitions.
 * Physical epochs and generations also survive transitions.
 * Each physical source has one designated producer.
 * Producers may access only the physical producer API.
 * Runtime initialization must precede publication.
 * The owner exclusively services both transports.
 */

typedef struct {
    emu_hid_adapter_t adapter;
    emu_hid_physical_t physical;
    bool running;
    emu_mouse_ingress_t *mouse_ingress;
} emu_hid_runtime_t;

void emu_hid_runtime_init(
    emu_hid_runtime_t *runtime,
    emu_hid_emit_t emit,
    void *context
);

/* Unpublished fresh storage only. Caller must discard a failed initialization.
 * Mouse owner and facade remain valid throughout runtime lifetime. */
bool emu_hid_runtime_init_combined(emu_hid_runtime_t *r,
    emu_hid_emit_t key_emit, void *key_context,
    emu_mouse_owner_t *mouse, struct emu_mouse_session *session,
    emu_mouse_emit_t mouse_emit, void *mouse_context,
    uint64_t boot_id, bool qualified);

/* Optional fresh ingress storage. Combined runtime initialized and paused;
 * owner-only, before publication and before any guest has entered.
 * Once bound all physical mouse slots belong to this ingress. */
bool emu_hid_runtime_bind_mouse_ingress(emu_hid_runtime_t *r,emu_mouse_ingress_t *ingress);

/* Owner-only operations. */
/* Terminal for combined runtime; leave alone is a recoverable guest pause. */
void emu_hid_runtime_shutdown(emu_hid_runtime_t *r);

void emu_hid_runtime_enter(
    emu_hid_runtime_t *runtime
);

void emu_hid_runtime_leave(
    emu_hid_runtime_t *runtime
);

void emu_hid_runtime_service(
    emu_hid_runtime_t *runtime,
    uint64_t now_us
);

#endif
