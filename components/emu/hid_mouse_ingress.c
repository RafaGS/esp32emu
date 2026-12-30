#include "hid_mouse_ingress.h"
#include <limits.h>
#include <stddef.h>
#include <string.h>
_Static_assert(ATOMIC_INT_LOCK_FREE==2,"mouse ingress needs lock-free unsigned");
_Static_assert(EMU_MOUSE_INGRESS_CAPACITY &&
    !(EMU_MOUSE_INGRESS_CAPACITY&(EMU_MOUSE_INGRESS_CAPACITY-1u)),"ring power of two");
static bool slot_ok(unsigned slot){return slot>0&&slot<EMU_MOUSE_SOURCES;}
void emu_mouse_ingress_init(emu_mouse_ingress_t *p,const emu_hid_physical_t *gate,emu_mouse_owner_t *owner)
{
    p->gate=gate;p->owner=owner;
    for(unsigned i=0;i<EMU_MOUSE_SOURCES-1u;i++){
        emu_mouse_ingress_source_t *s=&p->sources[i];
        atomic_init(&s->head,0);atomic_init(&s->tail,0);atomic_init(&s->generation,1);
        s->observed_epoch=0;s->observed_generation=1;s->handle=(emu_mouse_handle_t){0};
        s->attached=false;atomic_init(&s->owner_exhausted,0);
        memset(s->reports,0,sizeof(s->reports));
    }
}
emu_mouse_ingress_result_t emu_mouse_ingress_capture(const emu_mouse_ingress_t *p,unsigned slot,emu_mouse_ingress_token_t *out)
{
    if(!p||!p->gate||!out||!slot_ok(slot))return EMU_MOUSE_INGRESS_INVALID;
    *out=(emu_mouse_ingress_token_t){0};
    unsigned e=emu_hid_physical_epoch(p->gate);
    unsigned g=atomic_load_explicit(&p->sources[slot-1].generation,memory_order_acquire);
    if(!(e&1u))return EMU_MOUSE_INGRESS_CLOSED;
    if(g==UINT_MAX||atomic_load_explicit(&p->sources[slot-1].owner_exhausted,memory_order_acquire))return EMU_MOUSE_INGRESS_EXHAUSTED;
    *out=(emu_mouse_ingress_token_t){e,g};
    return EMU_MOUSE_INGRESS_OK;
}
emu_mouse_ingress_result_t emu_mouse_ingress_invalidate(emu_mouse_ingress_t *p,unsigned slot)
{
    if(!p||!slot_ok(slot))return EMU_MOUSE_INGRESS_INVALID;
    emu_mouse_ingress_source_t *s=&p->sources[slot-1];
    unsigned g=atomic_load_explicit(&s->generation,memory_order_relaxed);
    if(g==UINT_MAX)return EMU_MOUSE_INGRESS_EXHAUSTED;
    atomic_store_explicit(&s->generation,++g,memory_order_release);
    return g==UINT_MAX?EMU_MOUSE_INGRESS_EXHAUSTED:EMU_MOUSE_INGRESS_OK;
}
emu_mouse_ingress_result_t emu_mouse_ingress_publish(emu_mouse_ingress_t *p,unsigned slot,
    emu_mouse_ingress_token_t token,int dx,int dy,unsigned mask)
{
    if(!p||!p->gate||!slot_ok(slot)||dx< -128||dx>127||dy< -128||dy>127||
        (mask&~EMU_MOUSE_MASK))return EMU_MOUSE_INGRESS_INVALID;
    emu_mouse_ingress_token_t current;
    emu_mouse_ingress_result_t r=emu_mouse_ingress_capture(p,slot,&current);
    if(r!=EMU_MOUSE_INGRESS_OK)return r;
    if(token.epoch!=current.epoch||token.generation!=current.generation)return EMU_MOUSE_INGRESS_STALE;
    emu_mouse_ingress_source_t *s=&p->sources[slot-1];
    unsigned h=atomic_load_explicit(&s->head,memory_order_relaxed);
    unsigned t=atomic_load_explicit(&s->tail,memory_order_acquire);
    if(h-t>=EMU_MOUSE_INGRESS_CAPACITY){
        r=emu_mouse_ingress_invalidate(p,slot);
        return r==EMU_MOUSE_INGRESS_EXHAUSTED?r:EMU_MOUSE_INGRESS_OVERFLOW;
    }
    s->reports[h&(EMU_MOUSE_INGRESS_CAPACITY-1u)]=(emu_mouse_ingress_report_t){token,(int16_t)dx,(int16_t)dy,(uint8_t)mask};
    atomic_store_explicit(&s->head,h+1u,memory_order_release);
    return EMU_MOUSE_INGRESS_OK;
}
static bool good(emu_mouse_result_t r)
{return r==EMU_MOUSE_LOGICAL_ONLY||r==EMU_MOUSE_CALLBACK_RETURNED_UNCONFIRMED;}
/* If epoch changed, runtime already quiesced owner before service.
 * Same-epoch generation invalidation detaches only this source. */
static emu_mouse_ingress_service_t reconcile(emu_mouse_ingress_t *p,emu_mouse_ingress_source_t *s,unsigned epoch,unsigned gen)
{
    bool changed=false;
    if(s->observed_epoch!=epoch){
        s->observed_epoch=epoch;s->handle=(emu_mouse_handle_t){0};s->attached=false;
        changed=true;
    }
    if(s->observed_generation!=gen){
        bool had=s->attached;emu_mouse_handle_t h=s->handle;
        s->attached=false;s->handle=(emu_mouse_handle_t){0};s->observed_generation=gen;
        if(had&& !good(emu_mouse_owner_detach(p->owner,h)))return EMU_MOUSE_INGRESS_FATAL;
        changed=true;
    }
    return changed?EMU_MOUSE_INGRESS_WORK:EMU_MOUSE_INGRESS_IDLE;
}
emu_mouse_ingress_service_t emu_mouse_ingress_service(emu_mouse_ingress_t *p,unsigned slot)
{
    if(!p||!p->gate||!p->owner||!slot_ok(slot))return EMU_MOUSE_INGRESS_FATAL;
    emu_mouse_ingress_source_t *s=&p->sources[slot-1];
    unsigned e=emu_hid_physical_epoch(p->gate);
    unsigned g=atomic_load_explicit(&s->generation,memory_order_acquire);
    emu_mouse_ingress_service_t work=reconcile(p,s,e,g);
    if(work==EMU_MOUSE_INGRESS_FATAL)return work;
    unsigned t=atomic_load_explicit(&s->tail,memory_order_relaxed);
    unsigned h=atomic_load_explicit(&s->head,memory_order_acquire);
    if(t==h)return work;
    emu_mouse_ingress_report_t report=s->reports[t&(EMU_MOUSE_INGRESS_CAPACITY-1u)];
    atomic_store_explicit(&s->tail,t+1u,memory_order_release);
    e=emu_hid_physical_epoch(p->gate);
    g=atomic_load_explicit(&s->generation,memory_order_acquire);
    if(reconcile(p,s,e,g)==EMU_MOUSE_INGRESS_FATAL)return EMU_MOUSE_INGRESS_FATAL;
    if(!(e&1u)||g==UINT_MAX||report.token.epoch!=e||report.token.generation!=g||atomic_load_explicit(&s->owner_exhausted,memory_order_relaxed))
        return EMU_MOUSE_INGRESS_WORK;
    if(!s->attached){
        emu_mouse_result_t r=emu_mouse_owner_attach(p->owner,slot,&s->handle);
        if(r==EMU_MOUSE_EXHAUSTED){atomic_store_explicit(&s->owner_exhausted,1,memory_order_release);return EMU_MOUSE_INGRESS_WORK;}
        if(r!=EMU_MOUSE_LOGICAL_ONLY)return EMU_MOUSE_INGRESS_FATAL;
        s->attached=true;
    }
    int dx=report.dx,dy=report.dy;
    int x=dx< -127?-127:dx,y=dy< -127?-127:dy;
    if(!good(emu_mouse_owner_report(p->owner,s->handle,x,y,report.mask)))return EMU_MOUSE_INGRESS_FATAL;
    if(dx!=x||dy!=y){
        /* Disconnect may race an executing callback. Do not send a second
         * fragment once invalidation has actually been observed. */
        unsigned latest=atomic_load_explicit(&s->generation,memory_order_acquire);
        if(latest!=g){
            if(reconcile(p,s,e,latest)==EMU_MOUSE_INGRESS_FATAL)return EMU_MOUSE_INGRESS_FATAL;
            return EMU_MOUSE_INGRESS_WORK;
        }
        if(!good(emu_mouse_owner_report(p->owner,s->handle,dx-x,dy-y,report.mask)))return EMU_MOUSE_INGRESS_FATAL;
    }
    return EMU_MOUSE_INGRESS_WORK;
}
