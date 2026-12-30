#include "hid_bundle.h"
#include <stddef.h>
_Static_assert(ATOMIC_INT_LOCK_FREE==2,"bundle publication must be lock free");
emu_hid_bundle_state_t emu_hid_bundle_state(const emu_hid_bundle_t *b)
{
    return b?(emu_hid_bundle_state_t)atomic_load_explicit(&b->state,memory_order_acquire):EMU_HID_BUNDLE_FAILED;
}
static bool claim(emu_hid_bundle_t *b,unsigned from,unsigned to)
{
    return b&&atomic_compare_exchange_strong_explicit(&b->state,&from,to,memory_order_acq_rel,memory_order_acquire);
}
static void state(emu_hid_bundle_t *b,unsigned s)
{atomic_store_explicit(&b->state,s,memory_order_release);}
bool emu_hid_bundle_prepare(emu_hid_bundle_t *b,const emu_hid_bundle_config_t *c)
{
    if(!claim(b,EMU_HID_BUNDLE_NEW,EMU_HID_BUNDLE_PREPARING))return false;
    if(!c||!c->qualified||!c->boot_id||!c->key_emit||!c->mouse_emit||
       !c->clock||!c->wait||c->touch_slop>4096u)goto fail;
    if(!emu_hid_runtime_init_combined(&b->runtime,c->key_emit,c->key_context,
        &b->mouse,&b->session,c->mouse_emit,c->mouse_context,c->boot_id,c->qualified))goto fail;
    if(!emu_hid_runtime_bind_mouse_ingress(&b->runtime,&b->ingress))goto fail;
    b->touch_present=c->touch_slop!=0;
    if(b->touch_present&&!emu_touchpad_bridge_init(&b->touch,&b->ingress,c->touch_slop))goto fail;
    if(c->prepare_producers&&!c->prepare_producers(c->producer_context,&b->runtime.physical,&b->ingress))goto fail;
    b->clock=c->clock;b->wait=c->wait;b->request_context=c->request_context;
    state(b,EMU_HID_BUNDLE_PREPARED);return true;
fail:
    /* No producer was published and the physical gate is never opened in
     * preparation. Partial storage is deliberately not recovered/reused. */
    state(b,EMU_HID_BUNDLE_FAILED);return false;
}
bool emu_hid_bundle_publish(emu_hid_bundle_t *b)
{
    if(!claim(b,EMU_HID_BUNDLE_PREPARED,EMU_HID_BUNDLE_PUBLISHING))return false;
    emu_hid_requester_publish(&b->requester,&b->runtime.adapter,b->clock,b->wait,b->request_context);
    state(b,EMU_HID_BUNDLE_PUBLISHED);return true;
}
bool emu_hid_bundle_abort_prepared(emu_hid_bundle_t *b)
{
    /* Owner only. No producer/caller was ever exposed; never reopen. */
    return claim(b,EMU_HID_BUNDLE_PREPARED,EMU_HID_BUNDLE_FAILED);
}
emu_hid_requester_t *emu_hid_bundle_requester(emu_hid_bundle_t *b)
{return emu_hid_bundle_state(b)==EMU_HID_BUNDLE_PUBLISHED?&b->requester:NULL;}
emu_touchpad_bridge_t *emu_hid_bundle_touchpad(emu_hid_bundle_t *b)
{return emu_hid_bundle_state(b)==EMU_HID_BUNDLE_PUBLISHED&&b->touch_present?&b->touch:NULL;}
