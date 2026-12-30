#include "hid_ble_mouse_bridge.h"
static bool valid(emu_ble_mouse_bridge_t *b,unsigned source)
{return b && b->ingress && source>0 && source<=EMU_BLE_MOUSE_SLOTS;}
static void clear(emu_ble_mouse_connection_t *c)
{c->rem_x=0;c->rem_y=0;c->residual_token=(emu_mouse_ingress_token_t){0};}
bool emu_ble_mouse_bridge_init(emu_ble_mouse_bridge_t *b,emu_mouse_ingress_t *ingress,unsigned divider)
{
    if(!b||!ingress||!ingress->gate||divider<1||divider>8)return false;
    *b=(emu_ble_mouse_bridge_t){.ingress=ingress,.divider=divider};return true;
}
static bool connect(void *v,unsigned source,uint64_t incarnation)
{
    emu_ble_mouse_bridge_t *b=v;if(!valid(b,source)||!incarnation)return false;
    emu_ble_mouse_connection_t *c=&b->connections[source-1];
    if(incarnation<=c->incarnation)return false;
    if(c->connected){
        emu_mouse_ingress_result_t r=emu_mouse_ingress_invalidate(b->ingress,source);
        if(r!=EMU_MOUSE_INGRESS_OK){
            c->connected=false;c->pending=false;c->incarnation=incarnation;clear(c);return false;
        }
    }
    c->incarnation=incarnation;c->connected=true;c->pending=false;c->acquisition=0;clear(c);return true;
}
static bool acquire(void *v,unsigned source,uint64_t incarnation,ble_hid_mouse_ticket_t *ticket)
{
    emu_ble_mouse_bridge_t *b=v;if(!ticket)return false;
    *ticket=(ble_hid_mouse_ticket_t){0};
    if(!valid(b,source))return false;
    emu_ble_mouse_connection_t *c=&b->connections[source-1];
    if(!c->connected||c->incarnation!=incarnation)return false;
    c->pending=false;
    if(c->acquisition==UINT64_MAX){
        c->connected=false;c->pending=false;clear(c);(void)emu_mouse_ingress_invalidate(b->ingress,source);return false;
    }
    emu_mouse_ingress_token_t t;
    if(emu_mouse_ingress_capture(b->ingress,source,&t)!=EMU_MOUSE_INGRESS_OK){clear(c);return false;}
    *ticket=(ble_hid_mouse_ticket_t){source,incarnation,++c->acquisition,t.epoch,t.generation};
    c->pending_ticket=*ticket;c->pending=true;return true;
}
static int signed_byte(uint8_t v){return v<128u?(int)v:(int)v-256;}
static bool report(void *v,const ble_hid_mouse_ticket_t *ticket,const uint8_t *raw,size_t len)
{
    emu_ble_mouse_bridge_t *b=v;if(!ticket||!valid(b,ticket->source))return false;
    unsigned source=ticket->source;
    emu_ble_mouse_connection_t *c=&b->connections[source-1];
    if(!c->connected||c->incarnation!=ticket->incarnation)return false;
    if(!c->pending||ticket->acquisition!=c->pending_ticket.acquisition||
        ticket->epoch!=c->pending_ticket.epoch||ticket->generation!=c->pending_ticket.generation)return false;
    c->pending=false; /* consume before publish, never replay */
    emu_mouse_ingress_token_t token={ticket->epoch,ticket->generation},current;
    if(emu_mouse_ingress_capture(b->ingress,source,&current)!=EMU_MOUSE_INGRESS_OK||
        current.epoch!=token.epoch||current.generation!=token.generation)return false;
    /* Managed path accepts only the qualified three-byte Boot Mouse
     * Input report. Invalid/missing packet retires this source generation. */
    if(!raw||len!=3u||(raw[0]&~EMU_MOUSE_MASK)){
        (void)emu_mouse_ingress_invalidate(b->ingress,source);clear(c);return false;
    }
    bool same=c->residual_token.epoch==token.epoch&&c->residual_token.generation==token.generation;
    int dx=signed_byte(raw[1])+(same?c->rem_x:0);
    int dy=signed_byte(raw[2])+(same?c->rem_y:0);
    int div=(int)b->divider;
    if(emu_mouse_ingress_publish(b->ingress,source,token,dx/div,dy/div,raw[0])!=EMU_MOUSE_INGRESS_OK){
        clear(c);return false;
    }
    c->rem_x=dx%div;c->rem_y=dy%div;c->residual_token=token;return true;
}
static void disconnect(void *v,unsigned source,uint64_t incarnation)
{
    emu_ble_mouse_bridge_t *b=v;if(!valid(b,source))return;
    emu_ble_mouse_connection_t *c=&b->connections[source-1];
    if(!c->connected||c->incarnation!=incarnation)return;
    c->connected=false;c->pending=false;clear(c);(void)emu_mouse_ingress_invalidate(b->ingress,source);
}
ble_hid_mouse_source_callbacks_t emu_ble_mouse_bridge_callbacks(emu_ble_mouse_bridge_t *b)
{
    return (ble_hid_mouse_source_callbacks_t){b,connect,acquire,report,disconnect};
}
