#include "hid_mouse_protocol.h"
#include "hid_mouse_owner.h"
#include "hid_protocol.h"
#include <inttypes.h>
#include <stdio.h>
#include <string.h>

_Static_assert(EMU_MOUSE_PROTOCOL_MAX_LINE==EMU_HID_PROTOCOL_MAX_LINE,"line compatibility");
_Static_assert(EMU_MOUSE_REPLY_CAPACITY>=sizeof("EMUMOUSE OK FFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFF FFFFFFFFFFFFFFFF 07 CALLBACK_RETURNED_UNCONFIRMED\n"),"reply capacity");

typedef struct { const char *p; size_t n; } span_t;
static bool hex(span_t s,size_t expected,uint64_t *out)
{
    if(s.n!=expected || s.n>16u)return false;
    uint64_t x=0;
    for(size_t i=0;i<s.n;i++){
        unsigned char c=(unsigned char)s.p[i];
        unsigned d;
        if(c>='0'&&c<='9')d=(unsigned)(c-'0');
        else if(c>='A'&&c<='F')d=(unsigned)(c-'A')+10u;
        else return false;
        x=(x<<4)|d;
    }
    *out=x;
    return true;
}
static bool token(span_t s,emu_mouse_command_t *out)
{
    return s.n==32u && hex((span_t){s.p,16},16,&out->boot_id) &&
           hex((span_t){s.p+16,16},16,&out->session) &&
           out->boot_id!=0 && out->session!=0;
}
static bool delta(span_t s,int *out)
{
    if(s.n==0u || s.n>4u)return false;
    bool neg=s.p[0]=='-';
    size_t i=neg?1u:0u;
    if(i==s.n)return false;
    if(s.p[i]=='0' && (neg || s.n-i!=1u))return false;
    int v=0;
    for(;i<s.n;i++){
        if(s.p[i]<'0'||s.p[i]>'9')return false;
        v=v*10+(s.p[i]-'0');
        if(v>EMU_MOUSE_DELTA)return false;
    }
    *out=neg?-v:v;return true;
}
static bool button_mask(span_t s,unsigned *out)
{
    if(s.n!=2u || s.p[0]!='0'||s.p[1]<'0'||s.p[1]>'7')return false;
    *out=(unsigned)(s.p[1]-'0');return true;
}
emu_mouse_parse_result_t emu_mouse_protocol_parse(const char *line,size_t length,emu_mouse_command_t *out)
{
    if(out==NULL)return EMU_MOUSE_PARSE_INVALID;
    *out=(emu_mouse_command_t){0};
    if(line==NULL || length==0)return EMU_MOUSE_PARSE_INVALID;
    if(length<3u||line[0]!='H'||line[1]!=' '||
       (line[2]!='X'&&line[2]!='A'&&line[2]!='M'))return EMU_MOUSE_PARSE_NOT_EXTENSION;
    if(length>EMU_MOUSE_PROTOCOL_MAX_LINE)return EMU_MOUSE_PARSE_TOO_LONG;
    span_t f[7];size_t n=0,start=0;
    for(size_t i=0;i<=length;i++){
        if(i<length && ((unsigned char)line[i]<32u||(unsigned char)line[i]>126u))
            return EMU_MOUSE_PARSE_INVALID;
        if(i==length||line[i]==' '){
            if(i==start||n==7u)return EMU_MOUSE_PARSE_INVALID;
            f[n++]=(span_t){line+start,i-start};start=i+1u;
        }
    }
    if(f[0].n!=1u||f[1].n!=1u)return EMU_MOUSE_PARSE_INVALID;
    emu_mouse_command_t cmd={0};
    switch(line[2]){
    case 'X':
        if(n!=2u)return EMU_MOUSE_PARSE_INVALID;
        cmd.op=EMU_MOUSE_OP_PROBE;break;
    case 'A':
        if(n!=3u||!token(f[2],&cmd))return EMU_MOUSE_PARSE_INVALID;
        cmd.op=EMU_MOUSE_OP_ACTIVATE;break;
    case 'M':
        if(n!=7u||!token(f[2],&cmd)||!hex(f[3],16,&cmd.sequence)||cmd.sequence==0||
           !delta(f[4],&cmd.dx)||!delta(f[5],&cmd.dy)||!button_mask(f[6],&cmd.mask))
            return EMU_MOUSE_PARSE_INVALID;
        cmd.op=EMU_MOUSE_OP_REPORT;break;
    default:return EMU_MOUSE_PARSE_INVALID;
    }
    *out=cmd;return EMU_MOUSE_PARSE_OK;
}
static bool valid_token(const emu_mouse_command_t *c)
{return c!=NULL&&c->boot_id!=0&&c->session!=0;}
static bool valid_report(const emu_mouse_command_t *c)
{
    return valid_token(c)&&c->op==EMU_MOUSE_OP_REPORT&&c->sequence!=0&&
        c->dx>=-EMU_MOUSE_DELTA&&c->dx<=EMU_MOUSE_DELTA&&
        c->dy>=-EMU_MOUSE_DELTA&&c->dy<=EMU_MOUSE_DELTA&&(c->mask&~EMU_MOUSE_MASK)==0;
}
static bool finish(emu_mouse_reply_t *out,int n)
{
    if(n<0||(size_t)n>=sizeof(out->text)){
        *out=(emu_mouse_reply_t){0};return false;
    }
    out->length=(size_t)n;return true;
}
bool emu_mouse_reply_probe(bool available,emu_mouse_reply_t *out)
{
    if(out==NULL)return false;
    *out=(emu_mouse_reply_t){0};
    const char *s=available?"EMUMOUSE VERSION 1 RELATIVE 07 127 UNCONFIRMED\n":"EMUMOUSE VERSION 1 OFF\n";
    return finish(out,snprintf(out->text,sizeof(out->text),"%s",s));
}
bool emu_mouse_reply_active(const emu_mouse_command_t *cmd,emu_mouse_reply_t *out)
{
    if(out==NULL)return false;
    *out=(emu_mouse_reply_t){0};
    if(!valid_token(cmd)||cmd->op!=EMU_MOUSE_OP_ACTIVATE||cmd->sequence!=0||cmd->dx!=0||cmd->dy!=0||cmd->mask!=0)return false;
    return finish(out,snprintf(out->text,sizeof(out->text),"EMUMOUSE ACTIVE %016" PRIX64 "%016" PRIX64 "\n",cmd->boot_id,cmd->session));
}
bool emu_mouse_reply_ack(const emu_mouse_command_t *cmd,emu_mouse_ack_t result,emu_mouse_reply_t *out)
{
    if(out==NULL)return false;
    *out=(emu_mouse_reply_t){0};
    if(!valid_report(cmd))return false;
    const char *effect;
    switch(result){
    case EMU_MOUSE_ACK_LOGICAL_ONLY:effect="LOGICAL_ONLY";break;
    case EMU_MOUSE_ACK_CALLBACK_RETURNED_UNCONFIRMED:effect="CALLBACK_RETURNED_UNCONFIRMED";break;
    default:return false;
    }
    return finish(out,snprintf(out->text,sizeof(out->text),"EMUMOUSE OK %016" PRIX64 "%016" PRIX64 " %016" PRIX64 " %02X %s\n",
                  cmd->boot_id,cmd->session,cmd->sequence,cmd->mask,effect));
}
bool emu_mouse_reply_error(const emu_mouse_command_t *cmd,emu_mouse_error_t error,emu_mouse_reply_t *out)
{
    if(out==NULL)return false;
    *out=(emu_mouse_reply_t){0};
    if(!valid_report(cmd))return false;
    const char *code;
    switch(error){
    case EMU_MOUSE_ERROR_INVALID:code="INVALID";break;
    case EMU_MOUSE_ERROR_STALE_SESSION:code="STALE_SESSION";break;
    case EMU_MOUSE_ERROR_SEQUENCE:code="SEQUENCE";break;
    case EMU_MOUSE_ERROR_EXHAUSTED:code="EXHAUSTED";break;
    case EMU_MOUSE_ERROR_DISABLED:code="DISABLED";break;
    case EMU_MOUSE_ERROR_EXPIRED:code="EXPIRED";break;
    case EMU_MOUSE_ERROR_OUTCOME_UNCERTAIN:code="OUTCOME_UNCERTAIN";break;
    case EMU_MOUSE_ERROR_INTERNAL:code="INTERNAL";break;
    default:return false;
    }
    return finish(out,snprintf(out->text,sizeof(out->text),"EMUMOUSE ERROR %016" PRIX64 "%016" PRIX64 " %016" PRIX64 " %s\n",
                  cmd->boot_id,cmd->session,cmd->sequence,code));
}
