#pragma once
#include "hid_runtime.h"
#include "hid_mouse_session.h"
#include "hid_touchpad_bridge.h"
#include "hid_requester.h"

/* Generic startup composition, no SDK dependency. Storage static/fresh,
 * never copied or reset once initialization has been attempted. Exactly
 * one designated owner calls prepare/publish and runtime lifecycle.
 * Only published getters are valid for non-owner tasks. */
typedef enum {
    EMU_HID_BUNDLE_NEW=0,EMU_HID_BUNDLE_PREPARING,EMU_HID_BUNDLE_PREPARED,
    EMU_HID_BUNDLE_PUBLISHING,EMU_HID_BUNDLE_PUBLISHED,EMU_HID_BUNDLE_FAILED
} emu_hid_bundle_state_t;
/* Preparation hook may initialize producer-private static objects using
 * these initialized, still-closed ingress pointers. Must not start a task,
 * publish pointers/callbacks, or perform physical reports. On failure,
 * all hook objects remain unpublished and are discarded for this boot. */
typedef bool (*emu_hid_bundle_producers_t)(void *,emu_hid_physical_t *,emu_mouse_ingress_t *);
typedef struct {
    uint64_t boot_id;
    bool qualified;
    emu_hid_emit_t key_emit;
    void *key_context;
    emu_mouse_emit_t mouse_emit;
    void *mouse_context;
    emu_hid_clock_t clock;
    emu_hid_wait_t wait;
    void *request_context;
    unsigned touch_slop; /* zero means absent, otherwise 1..4096 */
    emu_hid_bundle_producers_t prepare_producers; /* optional */
    void *producer_context;
} emu_hid_bundle_config_t;
typedef struct {
    _Atomic unsigned state;
    emu_hid_runtime_t runtime;
    emu_mouse_owner_t mouse;
    emu_mouse_session_t session;
    emu_mouse_ingress_t ingress;
    emu_touchpad_bridge_t touch;
    emu_hid_requester_t requester;
    emu_hid_clock_t clock;
    emu_hid_wait_t wait;
    void *request_context;
    bool touch_present;
} emu_hid_bundle_t;
#define EMU_HID_BUNDLE_INITIALIZER {0}
/* Qualified input route is an explicit platform decision, not inferred
 * from non-null callbacks. No fallback on a failed combined startup.
 * Caller must establish owner identity and startup outcome before publish. */
bool emu_hid_bundle_prepare(emu_hid_bundle_t *,const emu_hid_bundle_config_t *);
bool emu_hid_bundle_publish(emu_hid_bundle_t *);
bool emu_hid_bundle_abort_prepared(emu_hid_bundle_t *);
emu_hid_bundle_state_t emu_hid_bundle_state(const emu_hid_bundle_t *);
emu_hid_requester_t *emu_hid_bundle_requester(emu_hid_bundle_t *);
emu_touchpad_bridge_t *emu_hid_bundle_touchpad(emu_hid_bundle_t *);
/* Publication is permanent; guest pause/terminal runtime shutdown closes
 * admission, not storage. A published pointer is never revoked. */
