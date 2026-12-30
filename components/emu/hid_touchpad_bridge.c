#include "hid_touchpad_bridge.h"
#include <stddef.h>

static bool same(emu_mouse_ingress_token_t a,emu_mouse_ingress_token_t b)
{return a.epoch==b.epoch&&a.generation==b.generation;}
static bool valid_view(const emu_touchpad_view_t *v)
{return v&&v->w>0&&v->w<=65535&&v->h>0&&v->h<=65535&&v->src_w>0&&v->src_w<=65535&&v->height>0&&v->height<=65535;}
static bool same_view(emu_touchpad_view_t a,emu_touchpad_view_t b)
{return a.w==b.w&&a.h==b.h&&a.src_w==b.src_w&&a.height==b.height;}
static bool valid_point(int x,int y){return x>=0&&x<=65535&&y>=0&&y<=65535;}
static void reset_gesture(emu_touchpad_bridge_t *b)
{
    b->state=EMU_TOUCHPAD_IDLE;b->held=0;b->fx=b->fy=0;b->again=false;b->have_tap=false;
}
bool emu_touchpad_bridge_init(emu_touchpad_bridge_t *b,emu_mouse_ingress_t *p,unsigned slop)
{
    if(!b||!p||!p->gate||!slop||slop>4096u)return false;
    *b=(emu_touchpad_bridge_t){.ingress=p,.slop=slop};return true;
}
bool emu_touchpad_bridge_capture(const emu_touchpad_bridge_t *b,emu_mouse_ingress_token_t *ticket)
{
    return b&&emu_mouse_ingress_capture(b->ingress,EMU_TOUCHPAD_MOUSE_SOURCE,ticket)==EMU_MOUSE_INGRESS_OK;
}
/* Only invalidate a currently live generation we actually own. A pause or
 * prior overflow already retired the old epoch/generation. */
static emu_touchpad_result_t lose(emu_touchpad_bridge_t *b,bool pressed)
{
    emu_mouse_ingress_token_t current;
    if(b->token_valid&&emu_touchpad_bridge_capture(b,&current)&&same(current,b->token))
        (void)emu_mouse_ingress_invalidate(b->ingress,EMU_TOUCHPAD_MOUSE_SOURCE);
    reset_gesture(b);b->token_valid=false;b->blocked_until_up=pressed;
    return EMU_TOUCHPAD_DROPPED;
}
static int chunk(int64_t v)
{return v>127?127:v< -127?-127:(int)v;}
static bool emit(emu_touchpad_bridge_t *b,int64_t dx,int64_t dy,unsigned mask)
{
    /* Bound work and reject oversize motion rather than clamp/replay.
     * Each fragment uses a complete mask; overload invalidates source. */
    const int64_t limit=(int64_t)127*EMU_MOUSE_INGRESS_CAPACITY;
    if(dx>limit||dx< -limit||dy>limit||dy< -limit)return false;
    do{
        int sx=chunk(dx),sy=chunk(dy);
        if(emu_mouse_ingress_publish(b->ingress,EMU_TOUCHPAD_MOUSE_SOURCE,b->token,sx,sy,mask)!=EMU_MOUSE_INGRESS_OK)
            return false;
        dx-=sx;dy-=sy;
    }while(dx||dy);
    b->held=mask;return true;
}
emu_touchpad_result_t emu_touchpad_bridge_sample(emu_touchpad_bridge_t *b,
    const emu_mouse_ingress_token_t *ticket,uint64_t now,bool pressed,
    bool eligible,bool allow_start,int x,int y,const emu_touchpad_view_t *view)
{
    if(!b||!b->ingress)return EMU_TOUCHPAD_DROPPED;
    emu_mouse_ingress_token_t current;
    if(b->have_clock&&now<b->last_now){
        b->last_now=now;return lose(b,pressed);
    }
    b->have_clock=true;b->last_now=now;
    if(!ticket||!eligible||!emu_touchpad_bridge_capture(b,&current)||!same(*ticket,current)){
        if(b->state!=EMU_TOUCHPAD_IDLE)return lose(b,pressed);
        b->token_valid=false;b->have_tap=false;b->blocked_until_up=pressed;
        return EMU_TOUCHPAD_BLOCKED;
    }
    if(!b->token_valid||!same(*ticket,b->token)){
        /* First acquired epoch can start only after an observed finger-up
         * if a finger was already down across a prior discontinuity. */
        bool discontinuity=b->token_valid||b->state!=EMU_TOUCHPAD_IDLE;
        reset_gesture(b);b->token=*ticket;b->token_valid=true;
        if(discontinuity)b->blocked_until_up=pressed;
    }
    if(b->blocked_until_up){
        if(!pressed)b->blocked_until_up=false;
        return EMU_TOUCHPAD_BLOCKED;
    }
    if(b->state==EMU_TOUCHPAD_TAP_WAIT){
        if(now-b->t0<EMU_TOUCHPAD_CLICK_US)return EMU_TOUCHPAD_OK;
        if(!emit(b,0,0,0))return lose(b,pressed);
        b->state=EMU_TOUCHPAD_IDLE;b->t_tap=now;b->have_tap=true;
    }
    if(!pressed){
        if(b->state==EMU_TOUCHPAD_PENDING){
            if(!emit(b,0,0,1))return lose(b,false);
            b->state=EMU_TOUCHPAD_TAP_WAIT;b->t0=now;return EMU_TOUCHPAD_OK;
        }
        if(b->held&&!emit(b,0,0,0))return lose(b,false);
        b->state=EMU_TOUCHPAD_IDLE;return EMU_TOUCHPAD_OK;
    }
    if(b->state==EMU_TOUCHPAD_IDLE){
        if(!allow_start){b->blocked_until_up=true;return EMU_TOUCHPAD_BLOCKED;}
        if(!valid_view(view)||!valid_point(x,y))return lose(b,true);
        b->x0=b->lx=x;b->y0=b->ly=y;b->view=*view;b->fx=b->fy=0;b->t0=now;
        b->again=b->have_tap&&now-b->t_tap<EMU_TOUCHPAD_AGAIN_US;
        b->have_tap=false;b->state=EMU_TOUCHPAD_PENDING;
        return EMU_TOUCHPAD_OK;
    }
    if(!valid_view(view)||!valid_point(x,y)||!same_view(*view,b->view))return lose(b,true);
    if(b->state==EMU_TOUCHPAD_PENDING){
        int dx=x-b->x0,dy=y-b->y0;
        int slop=(int)b->slop;
        if(dx>=-slop&&dx<=slop&&dy>=-slop&&dy<=slop){
            if(now-b->t0>=EMU_TOUCHPAD_RIGHT_US){
                b->state=EMU_TOUCHPAD_RIGHT;
                if(!emit(b,0,0,2))return lose(b,true);
            }
            return EMU_TOUCHPAD_OK;
        }
        b->state=b->again?EMU_TOUCHPAD_DRAG:EMU_TOUCHPAD_MOVE;
    }
    b->fx+=(int64_t)(x-b->lx)*view->src_w;
    b->fy+=(int64_t)(y-b->ly)*view->height;
    b->lx=x;b->ly=y;
    int64_t dx=b->fx/view->w,dy=b->fy/view->h;
    b->fx-=dx*view->w;b->fy-=dy*view->h;
    unsigned mask=b->state==EMU_TOUCHPAD_DRAG?1u:b->state==EMU_TOUCHPAD_RIGHT?2u:0u;
    if((dx||dy||mask!=b->held)&&!emit(b,dx,dy,mask))return lose(b,true);
    return EMU_TOUCHPAD_OK;
}

/* Timer-only poll: never rearm, start a gesture or infer a release sample. */
emu_touchpad_result_t emu_touchpad_bridge_tick(emu_touchpad_bridge_t *b,
    const emu_mouse_ingress_token_t *ticket,uint64_t now)
{
    if(!b||!b->ingress)return EMU_TOUCHPAD_DROPPED;
    emu_mouse_ingress_token_t current;
    if((b->have_clock&&now<b->last_now)||!ticket||
       !emu_touchpad_bridge_capture(b,&current)||!same(*ticket,current)||
       (b->token_valid&&!same(*ticket,b->token)))
        return lose(b,true);
    b->have_clock=true;b->last_now=now;
    if(b->state==EMU_TOUCHPAD_TAP_WAIT&&now-b->t0>=EMU_TOUCHPAD_CLICK_US){
        if(!b->token_valid||!emit(b,0,0,0))return lose(b,true);
        b->state=EMU_TOUCHPAD_IDLE;b->t_tap=now;b->have_tap=true;
    }
    return EMU_TOUCHPAD_OK;
}
