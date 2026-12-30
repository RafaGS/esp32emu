#include "hid_mouse_session.h"
#include <stddef.h>

static emu_combined_result_t res(emu_combined_status_t status,emu_hid_result_t hid,emu_mouse_result_t effect,uint64_t session)
{
    return (emu_combined_result_t){status,hid,effect,session};
}
static emu_combined_result_t status(emu_combined_status_t st)
{
    return res(st,EMU_HID_BLOCKED,EMU_MOUSE_LOGICAL_ONLY,0);
}
static emu_combined_result_t ok(emu_mouse_result_t effect)
{
    return res(EMU_COMBINED_OK,EMU_HID_OK,effect,0);
}
static bool good(emu_mouse_result_t effect)
{
    return effect==EMU_MOUSE_LOGICAL_ONLY||effect==EMU_MOUSE_CALLBACK_RETURNED_UNCONFIRMED;
}
bool emu_mouse_session_init(emu_mouse_session_t *s,emu_hid_manager_t *keyboard,
                            emu_mouse_owner_t *mouse,uint64_t boot_id,bool qualified)
{
    if(s==NULL)return false;
    *s=(emu_mouse_session_t){.closed=true};
    if(keyboard==NULL||!keyboard->accepting||keyboard->emit==NULL||keyboard->session!=0||
       !emu_mouse_owner_accepting(mouse)||mouse->sources[EMU_MOUSE_VIRTUAL_SOURCE].active||boot_id==0)
        return false;
    *s=(emu_mouse_session_t){.keyboard=keyboard,.mouse=mouse,.boot_id=boot_id,.qualified=qualified};
    return true;
}
static emu_combined_result_t enter(emu_mouse_session_t *s)
{
    if(s==NULL)return status(EMU_COMBINED_INVALID);
    if(s->busy)return status(EMU_COMBINED_BUSY);
    if(s->faulted)return res(EMU_COMBINED_UNCERTAIN,EMU_HID_BLOCKED,EMU_MOUSE_CALLBACK_OUTCOME_UNCERTAIN,0);
    if(s->closed||s->paused)return status(EMU_COMBINED_BLOCKED);
    s->busy=true;return ok(EMU_MOUSE_LOGICAL_ONLY);
}
static emu_combined_result_t leave(emu_mouse_session_t *s,emu_combined_result_t r)
{
    s->busy=false;return r;
}
/* Quarantine is terminal. No success is returned after a mouse callback
 * becomes uncertain. Normal expiry/END are virtual-only; exceptional fault
 * retires all logical ownership, not a proof of physical release delivery. */
static emu_combined_result_t quarantine(emu_mouse_session_t *s)
{
    s->faulted=true;s->closed=true;s->paused=false;s->activated=false;s->bound_session=0;s->sequence=0;
    emu_hid_quiesce(s->keyboard);
    (void)emu_mouse_owner_close(s->mouse);
    return res(EMU_COMBINED_UNCERTAIN,EMU_HID_BLOCKED,EMU_MOUSE_CALLBACK_OUTCOME_UNCERTAIN,0);
}
static emu_mouse_handle_t retire_marker(emu_mouse_session_t *s)
{
    emu_mouse_handle_t h=s->virtual_mouse;
    s->activated=false;s->bound_session=0;s->sequence=0;
    s->virtual_mouse=(emu_mouse_handle_t){0};
    return h;
}
static emu_combined_result_t detach_after(emu_mouse_session_t *s,bool was_active,emu_mouse_handle_t h)
{
    if(!was_active)return ok(EMU_MOUSE_LOGICAL_ONLY);
    emu_mouse_result_t result=emu_mouse_owner_detach(s->mouse,h);
    return good(result)?ok(result):quarantine(s);
}
static emu_combined_result_t tick(emu_mouse_session_t *s,uint64_t now)
{
    if(!emu_mouse_owner_accepting(s->mouse)||!s->keyboard->accepting||
       (s->activated && s->bound_session!=s->keyboard->session))
        return quarantine(s);
    /* Match exactly the v1 expiration rule. Mark mouse inactive before
     * emu_hid_expire invokes keyboard callbacks. No alternate deadline. */
    bool due=s->keyboard->session!=0 &&
        (now<s->keyboard->last_activity_us||now-s->keyboard->last_activity_us>=EMU_HID_LEASE_US);
    if(!due)return ok(EMU_MOUSE_LOGICAL_ONLY);
    bool active=s->activated;
    emu_mouse_handle_t h=retire_marker(s);
    if(!emu_hid_expire(s->keyboard,now))return quarantine(s);
    emu_combined_result_t r=detach_after(s,active,h);
    if(r.status==EMU_COMBINED_OK){r.status=EMU_COMBINED_EXPIRED;r.hid_result=EMU_HID_STALE_SESSION;}
    return r;
}
emu_combined_result_t emu_mouse_session_poll(emu_mouse_session_t *s,uint64_t now_us)
{
    emu_combined_result_t r=enter(s);if(r.status!=EMU_COMBINED_OK)return r;
    return leave(s,tick(s,now_us));
}
emu_combined_result_t emu_mouse_session_v1(emu_mouse_session_t *s,const emu_hid_request_t *request,uint64_t now)
{
    if(request==NULL)return status(EMU_COMBINED_INVALID);
    emu_hid_request_t q=*request;
    emu_combined_result_t r=enter(s);if(r.status!=EMU_COMBINED_OK)return r;
    r=tick(s,now);
    if(r.status!=EMU_COMBINED_OK && r.status!=EMU_COMBINED_EXPIRED)return leave(s,r);
    if(q.operation!=EMU_HID_OP_BEGIN && r.status==EMU_COMBINED_EXPIRED)
        return leave(s,res(EMU_COMBINED_HID_REJECTED,EMU_HID_STALE_SESSION,r.effect,0));
    emu_hid_result_t k=EMU_HID_INVALID;uint64_t sid=0;
    emu_mouse_result_t effect=EMU_MOUSE_LOGICAL_ONLY;
    switch(q.operation){
    case EMU_HID_OP_BEGIN:
        k=emu_hid_begin(s->keyboard,now,&sid);break;
    case EMU_HID_OP_KEY:
        k=emu_hid_virtual_key(s->keyboard,q.session,q.usage,q.pressed,now);break;
    case EMU_HID_OP_RENEW:
        k=emu_hid_renew(s->keyboard,q.session,now);break;
    case EMU_HID_OP_RELEASE:
        k=emu_hid_virtual_release(s->keyboard,q.session,now);
        if(k==EMU_HID_OK && s->activated){
            effect=emu_mouse_owner_release(s->mouse,s->virtual_mouse);
            if(!good(effect))return leave(s,quarantine(s));
        }
        break;
    case EMU_HID_OP_END:
        if(q.session!=0&&q.session==s->keyboard->session){
            bool active=s->activated;
            emu_mouse_handle_t h=retire_marker(s);
            k=emu_hid_end(s->keyboard,q.session,now);
            if(k!=EMU_HID_OK)return leave(s,quarantine(s));
            r=detach_after(s,active,h);
            if(r.status!=EMU_COMBINED_OK)return leave(s,r);
            effect=r.effect;
        }else k=EMU_HID_STALE_SESSION;
        break;
    default:break;
    }
    return leave(s,res(k==EMU_HID_OK?EMU_COMBINED_OK:EMU_COMBINED_HID_REJECTED,k,effect,sid));
}
emu_combined_result_t emu_mouse_session_command(emu_mouse_session_t *s,const emu_mouse_command_t *command,uint64_t now)
{
    if(command==NULL)return status(EMU_COMBINED_INVALID);
    emu_mouse_command_t c=*command;
    emu_combined_result_t r=enter(s);if(r.status!=EMU_COMBINED_OK)return r;
    r=tick(s,now);if(r.status!=EMU_COMBINED_OK)return leave(s,r);
    if(c.op!=EMU_MOUSE_OP_ACTIVATE&&c.op!=EMU_MOUSE_OP_REPORT)return leave(s,status(EMU_COMBINED_INVALID));
    if(c.boot_id!=s->boot_id||c.session==0||c.session!=s->keyboard->session)
        return leave(s,status(EMU_COMBINED_STALE));
    if(!s->qualified)return leave(s,status(EMU_COMBINED_DISABLED));
    if(c.op==EMU_MOUSE_OP_ACTIVATE){
        if(c.sequence||c.dx||c.dy||c.mask)return leave(s,status(EMU_COMBINED_INVALID));
        if(s->activated)return leave(s,status(EMU_COMBINED_BUSY));
        emu_mouse_result_t m=emu_mouse_owner_attach(s->mouse,EMU_MOUSE_VIRTUAL_SOURCE,&s->virtual_mouse);
        if(m==EMU_MOUSE_EXHAUSTED)return leave(s,status(EMU_COMBINED_EXHAUSTED));
        if(m!=EMU_MOUSE_LOGICAL_ONLY)return leave(s,quarantine(s));
        s->activated=true;s->bound_session=c.session;s->sequence=0;
        return leave(s,ok(m));
    }
    if(!s->activated)return leave(s,status(EMU_COMBINED_DISABLED));
    if(c.sequence==0||c.dx< -EMU_MOUSE_DELTA||c.dx>EMU_MOUSE_DELTA||
       c.dy< -EMU_MOUSE_DELTA||c.dy>EMU_MOUSE_DELTA||(c.mask&~EMU_MOUSE_MASK))
        return leave(s,status(EMU_COMBINED_INVALID));
    if(s->sequence==UINT64_MAX)return leave(s,status(EMU_COMBINED_EXHAUSTED));
    if(c.sequence!=s->sequence+1)return leave(s,status(EMU_COMBINED_SEQUENCE));
    s->sequence=c.sequence; /* admitted once, before callback */
    emu_mouse_result_t m=emu_mouse_owner_report(s->mouse,s->virtual_mouse,c.dx,c.dy,c.mask);
    if(!good(m))return leave(s,quarantine(s));
    /* Explicit RENEW alone extends this accepted v1 lease. */
    return leave(s,ok(m));
}
emu_combined_result_t emu_mouse_session_invalidate(emu_mouse_session_t *s)
{
    emu_combined_result_t r=enter(s);if(r.status!=EMU_COMBINED_OK)return r;
    if(!emu_mouse_owner_accepting(s->mouse)||!s->keyboard->accepting||
       (s->activated&&s->bound_session!=s->keyboard->session))return leave(s,quarantine(s));
    bool active=s->activated;emu_mouse_handle_t h=retire_marker(s);
    emu_hid_invalidate(s->keyboard);
    return leave(s,detach_after(s,active,h));
}
emu_combined_result_t emu_mouse_session_pause(emu_mouse_session_t *s)
{
    if(!s)return status(EMU_COMBINED_INVALID);
    if(s->busy)return status(EMU_COMBINED_BUSY);
    if(s->faulted)return res(EMU_COMBINED_UNCERTAIN,EMU_HID_BLOCKED,EMU_MOUSE_CALLBACK_OUTCOME_UNCERTAIN,0);
    if(s->closed)return status(EMU_COMBINED_BLOCKED);
    if(s->paused)return ok(EMU_MOUSE_LOGICAL_ONLY);
    s->busy=true;s->paused=true;
    (void)retire_marker(s);
    emu_hid_quiesce(s->keyboard);
    emu_mouse_result_t m=emu_mouse_owner_pause(s->mouse);
    if(!good(m))return leave(s,quarantine(s));
    return leave(s,ok(m));
}
bool emu_mouse_session_resume(emu_mouse_session_t *s)
{
    if(!s||s->busy||s->closed||s->faulted||!s->paused)return false;
    if(s->keyboard->accepting||s->keyboard->session||!s->keyboard->emit||
       !emu_mouse_owner_resume(s->mouse)) {
        s->busy=true;
        (void)leave(s,quarantine(s));
        return false;
    }
    emu_hid_set_accepting(s->keyboard,true);
    s->paused=false;
    return true;
}
emu_combined_result_t emu_mouse_session_close(emu_mouse_session_t *s)
{
    if(s==NULL)return status(EMU_COMBINED_INVALID);
    if(s->busy)return status(EMU_COMBINED_BUSY);
    if(s->faulted)return res(EMU_COMBINED_UNCERTAIN,EMU_HID_BLOCKED,EMU_MOUSE_CALLBACK_OUTCOME_UNCERTAIN,0);
    if(s->closed)return ok(EMU_MOUSE_LOGICAL_ONLY);
    s->busy=true;s->closed=true;s->paused=false;
    (void)retire_marker(s);
    emu_hid_quiesce(s->keyboard);
    emu_mouse_result_t m=emu_mouse_owner_close(s->mouse);
    if(!good(m))return leave(s,quarantine(s));
    return leave(s,ok(m));
}
