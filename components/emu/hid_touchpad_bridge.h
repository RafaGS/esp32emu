#ifndef EMU_HID_TOUCHPAD_BRIDGE_H
#define EMU_HID_TOUCHPAD_BRIDGE_H
#include "hid_mouse_ingress.h"
#define EMU_TOUCHPAD_MOUSE_SOURCE 3u
#define EMU_TOUCHPAD_CLICK_US UINT64_C(60000)
#define EMU_TOUCHPAD_AGAIN_US UINT64_C(300000)
#define EMU_TOUCHPAD_RIGHT_US UINT64_C(500000)
typedef struct {int w,h,src_w,height;} emu_touchpad_view_t;
typedef enum {EMU_TOUCHPAD_IDLE=0,EMU_TOUCHPAD_PENDING,EMU_TOUCHPAD_MOVE,
    EMU_TOUCHPAD_DRAG,EMU_TOUCHPAD_RIGHT,EMU_TOUCHPAD_TAP_WAIT} emu_touchpad_state_t;
typedef enum {EMU_TOUCHPAD_OK=0,EMU_TOUCHPAD_BLOCKED,EMU_TOUCHPAD_DROPPED} emu_touchpad_result_t;
typedef struct {
    emu_mouse_ingress_t *ingress;
    unsigned slop;
    emu_touchpad_state_t state;
    emu_mouse_ingress_token_t token;
    emu_touchpad_view_t view;
    bool token_valid,blocked_until_up,have_tap,have_clock,again;
    uint64_t last_now,t0,t_tap;
    int x0,y0,lx,ly;
    int64_t fx,fy;
    unsigned held;
} emu_touchpad_bridge_t;
/* Only supervisor producer accesses this object; initialized before publication.
 * Source 3 is reserved and must have no other producer. */
bool emu_touchpad_bridge_init(emu_touchpad_bridge_t *b,emu_mouse_ingress_t *p,unsigned slop);
/* Capture before reading touch hardware, do not refresh afterwards. */
bool emu_touchpad_bridge_capture(const emu_touchpad_bridge_t *b,emu_mouse_ingress_token_t *ticket);
/* Poll even with no finger, to release a nonblocking tap after 60ms.
 * NULL ticket or eligible=false is an unavailable sample. allow_start
 * excludes setup-screen corner for new gestures; an admitted gesture
 * continues across that region. A lost gesture requires finger-up.
 * Release samples may pass NULL view. Only owner services actual callbacks. */
emu_touchpad_result_t emu_touchpad_bridge_sample(emu_touchpad_bridge_t *b,
    const emu_mouse_ingress_token_t *ticket,uint64_t now,bool pressed,
    bool eligible,bool allow_start,int x,int y,const emu_touchpad_view_t *view);
/* Timer-only poll: no synthetic contact or release. */
emu_touchpad_result_t emu_touchpad_bridge_tick(emu_touchpad_bridge_t *,const emu_mouse_ingress_token_t *,uint64_t now);
#endif
