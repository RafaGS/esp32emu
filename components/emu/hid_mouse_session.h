#ifndef EMU_HID_MOUSE_SESSION_H
#define EMU_HID_MOUSE_SESSION_H
#include "hid_adapter.h"
#include "hid_mouse_owner.h"
#include "hid_mouse_protocol.h"

/* Native staging candidate. One external owner serializes all operations,
 * including physical sources. NO direct keyboard lifecycle/virtual calls
 * after binding; this facade is their exclusive gateway. The existing
 * keyboard manager alone owns the lease, session counter and activity.
 * bound_session is a correlation reference, never a second authority.
 * Consumer callbacks must not bypass or re-enter the owner. No transport,
 * adapter mailbox, task, scheduler or production registration here. */
typedef struct emu_mouse_session {
    emu_hid_manager_t *keyboard;
    emu_mouse_owner_t *mouse;
    uint64_t boot_id, bound_session, sequence;
    emu_mouse_handle_t virtual_mouse;
    bool qualified, activated, busy, closed, faulted, paused;
} emu_mouse_session_t;
/* Only fresh unpublished facade storage; both managers remain valid for
 * this lifetime. Keyboard must be accepting with no active virtual lease,
 * mouse must be accepting with no attached virtual source. */
bool emu_mouse_session_init(emu_mouse_session_t *s,emu_hid_manager_t *keyboard,
                            emu_mouse_owner_t *mouse,uint64_t boot_id,bool qualified);
emu_combined_result_t emu_mouse_session_v1(emu_mouse_session_t *s,const emu_hid_request_t *r,uint64_t now_us);
emu_combined_result_t emu_mouse_session_command(emu_mouse_session_t *s,const emu_mouse_command_t *c,uint64_t now_us);
emu_combined_result_t emu_mouse_session_poll(emu_mouse_session_t *s,uint64_t now_us);
/* Virtual-only invalidation (e.g. observed abandonment); preserves
 * physical ownership on normal completion, no implicit recovery. */
emu_combined_result_t emu_mouse_session_invalidate(emu_mouse_session_t *s);
/* Recoverable guest pause: retire physical and virtual ownership.
 * Resume preserves manager session counter and mouse generations. */
emu_combined_result_t emu_mouse_session_pause(emu_mouse_session_t *s);
bool emu_mouse_session_resume(emu_mouse_session_t *s);
/* Terminal global close, retires all logical sources before returning. */
emu_combined_result_t emu_mouse_session_close(emu_mouse_session_t *s);
#endif
