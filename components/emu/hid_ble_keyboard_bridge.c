#include "hid_ble_keyboard_bridge.h"
#include <limits.h>
_Static_assert(EMU_HID_SOURCES>EMU_BLE_KEYBOARD_SLOTS,"keyboard slots unavailable");
_Static_assert(EMU_HID_MAX_HELD>=14u,"boot keyboard report too large");
static bool valid(emu_ble_keyboard_bridge_t *b,unsigned source)
{return b&&b->physical&&source&&source<=EMU_BLE_KEYBOARD_SLOTS;}
bool emu_ble_keyboard_bridge_init(emu_ble_keyboard_bridge_t *b,emu_hid_physical_t *p)
{
    if(!b||!p)return false;
    *b=(emu_ble_keyboard_bridge_t){.physical=p};return true;
}
static bool connect(void *v,unsigned source,uint64_t id)
{
    emu_ble_keyboard_bridge_t *b=v;if(!valid(b,source)||!id)return false;
    emu_ble_keyboard_connection_t *c=&b->connections[source-1u];
    if(id<=c->incarnation)return false;
    if(c->connected)(void)emu_hid_physical_invalidate(b->physical,source);
    *c=(emu_ble_keyboard_connection_t){.incarnation=id};
    if(emu_hid_physical_generation(b->physical,source)==UINT_MAX)return false;
    c->connected=true;return true;
}
static bool acquire(void *v,unsigned source,uint64_t id,ble_hid_keyboard_ticket_t *out)
{
    emu_ble_keyboard_bridge_t *b=v;if(!out)return false;*out=(ble_hid_keyboard_ticket_t){0};
    if(!valid(b,source))return false;
    emu_ble_keyboard_connection_t *c=&b->connections[source-1u];
    if(!c->connected||c->incarnation!=id)return false;
    c->pending=false;
    if(c->acquisition==UINT64_MAX){
        c->connected=false;(void)emu_hid_physical_invalidate(b->physical,source);return false;
    }
    unsigned epoch=emu_hid_physical_epoch(b->physical);
    unsigned gen=emu_hid_physical_generation(b->physical,source);
    if(!(epoch&1u)||gen==UINT_MAX||epoch!=emu_hid_physical_epoch(b->physical))return false;
    *out=(ble_hid_keyboard_ticket_t){source,id,++c->acquisition,epoch,gen};
    c->ticket=*out;c->pending=true;return true;
}
static bool report(void *v,const ble_hid_keyboard_ticket_t *t,const uint8_t *raw,size_t len)
{
    emu_ble_keyboard_bridge_t *b=v;
    if(!t||!valid(b,t->source))return false;
    unsigned src=t->source;
    emu_ble_keyboard_connection_t *c=&b->connections[src-1u];
    if(!c->connected||!c->pending||c->incarnation!=t->incarnation||
       c->ticket.acquisition!=t->acquisition||c->ticket.epoch!=t->epoch||
       c->ticket.generation!=t->generation)return false;
    c->pending=false;
    if(t->epoch!=emu_hid_physical_epoch(b->physical)||
       t->generation!=emu_hid_physical_generation(b->physical,src))return false;
    uint8_t usages[14];size_t n=0;
    if(!raw||len!=8u||raw[1]!=0)goto malformed;
    for(unsigned i=0;i<8;i++)if(raw[0]&(1u<<i))usages[n++]=(uint8_t)(0xe0u+i);
    for(unsigned i=2;i<8;i++){
        uint8_t u=raw[i];if(!u)continue;
        /* 01..03 are error/rollover indications, not held keys.
         * Do not interpret array entries as modifiers. */
        if(u<4||u>0xa4u)goto malformed;
        bool duplicate=false;for(size_t j=0;j<n;j++)if(usages[j]==u)duplicate=true;
        if(!duplicate)usages[n++]=u;
    }
    return emu_hid_physical_publish(b->physical,src,t->epoch,t->generation,usages,n)==EMU_HID_PHYSICAL_OK;
malformed:
    (void)emu_hid_physical_invalidate(b->physical,src);
    return false;
}
static void disconnect(void *v,unsigned source,uint64_t id)
{
    emu_ble_keyboard_bridge_t *b=v;if(!valid(b,source))return;
    emu_ble_keyboard_connection_t *c=&b->connections[source-1u];
    if(!c->connected||c->incarnation!=id)return;
    c->connected=false;c->pending=false;
    (void)emu_hid_physical_invalidate(b->physical,source);
}
ble_hid_keyboard_source_callbacks_t emu_ble_keyboard_bridge_callbacks(emu_ble_keyboard_bridge_t *b)
{return (ble_hid_keyboard_source_callbacks_t){b,connect,acquire,report,disconnect};}
