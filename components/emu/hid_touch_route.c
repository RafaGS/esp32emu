#include "hid_touch_route.h"
#include <stddef.h>
static bool same(emu_mouse_ingress_token_t a,emu_mouse_ingress_token_t b)
{return a.epoch==b.epoch&&a.generation==b.generation;}
static bool fence(emu_touch_route_t *r,emu_touchpad_bridge_t *b,uint64_t now)
{
    *r=(emu_touch_route_t)EMU_TOUCH_ROUTE_INITIALIZER;
    if(b)(void)emu_touchpad_bridge_sample(b,NULL,now,true,false,false,0,0,NULL);
    return false;
}
bool emu_touch_route_poll(emu_touch_route_t *r,emu_touchpad_bridge_t *b,
    const emu_mouse_ingress_token_t *ticket,uint64_t now,bool eligible,
    touch_sample_kind_t kind,uint8_t track_id,bool in_zone,int x,int y,
    const emu_touchpad_view_t *view,uint64_t stale_us,uint64_t setup_hold_us)
{
    if(!r)return false;
    emu_mouse_ingress_token_t current;
    if(!b||!ticket||!eligible||!stale_us||!setup_hold_us||
       !emu_touchpad_bridge_capture(b,&current)||!same(*ticket,current)||
       (r->have_ticket&&!same(*ticket,r->ticket))||
       (r->have_clock&&now<r->last_now)||
       (r->down&&now-r->last_fresh>=stale_us)||
       kind==TOUCH_SAMPLE_FAULT||
       (kind!=TOUCH_SAMPLE_NO_DATA&&kind!=TOUCH_SAMPLE_UP&&kind!=TOUCH_SAMPLE_DOWN))
        return fence(r,b,now);
    r->have_ticket=true;r->ticket=*ticket;
    r->have_clock=true;r->last_now=now;
    if(kind==TOUCH_SAMPLE_NO_DATA){
        if(emu_touchpad_bridge_tick(b,ticket,now)!=EMU_TOUCHPAD_OK)
            return fence(r,b,now);
        return false;
    }
    const bool pressed=kind==TOUCH_SAMPLE_DOWN;
    if(r->need_up){
        if(!pressed){
            if(emu_touchpad_bridge_sample(b,ticket,now,false,true,false,0,0,NULL)==EMU_TOUCHPAD_DROPPED)
                return fence(r,b,now);
            r->need_up=false;
        }
        return false;
    }
    if(pressed&&r->down&&track_id!=r->track_id)return fence(r,b,now);
    bool setup=false;
    if(pressed){
        if(!r->down){
            r->down=true;r->track_id=track_id;r->zone_contact=in_zone;r->since=now;
        }
        r->last_fresh=now;
        if(!in_zone){r->zone_contact=false;r->setup_armed=false;}
        if(r->zone_contact&&now-r->since>=setup_hold_us)r->setup_armed=true;
    }else{
        setup=r->down&&r->zone_contact&&r->setup_armed;
        r->down=false;r->zone_contact=false;r->setup_armed=false;
    }
    emu_touchpad_result_t res=emu_touchpad_bridge_sample(b,ticket,now,pressed,true,!in_zone,x,y,pressed?view:NULL);
    if(res==EMU_TOUCHPAD_DROPPED||!emu_touchpad_bridge_capture(b,&current)||!same(*ticket,current))
        return fence(r,b,now);
    return setup;
}
