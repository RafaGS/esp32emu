#include "hid_touch_acquisition.h"
_Static_assert(ATOMIC_INT_LOCK_FREE==2,"touch mailbox requires lock-free unsigned state");
static bool same(emu_mouse_ingress_token_t a,emu_mouse_ingress_token_t b)
{return a.epoch==b.epoch&&a.generation==b.generation;}
bool emu_touch_acq_request(emu_touch_acq_t *a,emu_mouse_ingress_token_t token,uint64_t now)
{
    if(!a||!(token.epoch&1u)||atomic_load_explicit(&a->state,memory_order_acquire)!=EMU_TOUCH_ACQ_IDLE)return false;
    a->ticket=token;a->requested_us=now;a->retired=false;
    atomic_store_explicit(&a->state,EMU_TOUCH_ACQ_REQUEST,memory_order_release);
    return true;
}
bool emu_touch_acq_worker_claim(emu_touch_acq_t *a)
{
    if(!a)return false;
    unsigned expected=EMU_TOUCH_ACQ_REQUEST;
    return atomic_compare_exchange_strong_explicit(&a->state,&expected,EMU_TOUCH_ACQ_WORK,
        memory_order_acq_rel,memory_order_acquire);
}
bool emu_touch_acq_worker_complete(emu_touch_acq_t *a,touch_sample_t sample)
{
    if(!a||atomic_load_explicit(&a->state,memory_order_acquire)!=EMU_TOUCH_ACQ_WORK)return false;
    a->sample=sample;
    atomic_store_explicit(&a->state,EMU_TOUCH_ACQ_READY,memory_order_release);
    return true;
}
emu_touch_acq_result_t emu_touch_acq_poll(emu_touch_acq_t *a,
    const emu_mouse_ingress_token_t *current,uint64_t now,uint64_t budget,
    emu_touch_acq_reply_t *out)
{
    if(!a||!out)return EMU_TOUCH_ACQ_LOST;
    unsigned state=atomic_load_explicit(&a->state,memory_order_acquire);
    if(state==EMU_TOUCH_ACQ_IDLE)return EMU_TOUCH_ACQ_EMPTY;
    if(!current||!same(*current,a->ticket)||!budget||now<a->requested_us||
       now-a->requested_us>=budget)a->retired=true;
    if(state==EMU_TOUCH_ACQ_READY){
        bool retired=a->retired;
        if(!retired)*out=(emu_touch_acq_reply_t){.sample=a->sample,.ticket=a->ticket,.requested_us=a->requested_us};
        atomic_store_explicit(&a->state,EMU_TOUCH_ACQ_IDLE,memory_order_release);
        return retired?EMU_TOUCH_ACQ_LOST:EMU_TOUCH_ACQ_SAMPLE;
    }
    return a->retired?EMU_TOUCH_ACQ_LOST:EMU_TOUCH_ACQ_WAIT;
}
