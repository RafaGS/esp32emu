#include "touch_gt911_strict.h"
enum { STATUS_REG=0x814e, POINT_REG=0x814f };
static touch_sample_t kind(touch_sample_kind_t k)
{
    return (touch_sample_t){.kind=k};
}
static uint16_t le16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1]<<8));
}
touch_sample_t touch_gt911_strict_poll(touch_gt911_strict_t *s)
{
    if(!s||!s->read||!s->write||!s->width||!s->height)
        return kind(TOUCH_SAMPLE_FAULT);
    uint8_t status=0;
    if(!s->read(s->ctx,STATUS_REG,&status,1))
        return kind(TOUCH_SAMPLE_FAULT);
    /* Crucially: no-data is not finger-up. Do not clear an unready register. */
    if(!(status&0x80u)) return kind(TOUCH_SAMPLE_NO_DATA);
    touch_sample_t result=kind(TOUCH_SAMPLE_FAULT);
    unsigned count=status&0x0fu;
    /* Conservative single-contact trial: other flags and multi-touch are not
       interpreted as a release or as a continuing single-contact gesture. */
    if(!(status&0x70u)){
        if(count==0u) result=kind(TOUCH_SAMPLE_UP);
        else if(count==1u){
            uint8_t point[8]={0};
            if(s->read(s->ctx,POINT_REG,point,sizeof point)){
                uint16_t x=le16(point+1),y=le16(point+3);
                if(x<s->width&&y<s->height)
                    result=(touch_sample_t){.kind=TOUCH_SAMPLE_DOWN,.x=x,.y=y,.track_id=point[0]};
            }
        }
    }
    /* Always consume a ready report, including rejected reports. Never publish
       before successful acknowledgment. Ambiguous writes quarantine the next
       consumed report, even if it is UP. No-data does not clear quarantine. */
    const uint8_t clear=0;
    if(!s->write(s->ctx,STATUS_REG,&clear,1)){
        s->ack_uncertain=true;
        return kind(TOUCH_SAMPLE_FAULT);
    }
    if(s->ack_uncertain){
        s->ack_uncertain=false;
        return kind(TOUCH_SAMPLE_FAULT);
    }
    return result;
}
