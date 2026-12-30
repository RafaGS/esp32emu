#include "firmware_identity.h"
#include <string.h>

static int nibble(unsigned char c)
{
    if(c>='0' && c<='9')return (int)(c-'0');
    if(c>='A' && c<='F')return (int)(c-'A')+10;
    return -1;
}

emu_id_parse_t emu_id_parse(const char *line,size_t len,uint64_t *nonce)
{
    if(nonce==NULL)return EMU_ID_INVALID;
    *nonce=0;
    if(line==NULL)return EMU_ID_INVALID;
    /* Reserve H I alone and H I followed by ASCII space.
     * Other H lines remain the responsibility of the existing dispatcher. */
    if(len<3 || memcmp(line,"H I",3)!=0 ||
       (len>3 && line[3]!=' '))return EMU_ID_NOT_COMMAND;
    if(len!=EMU_ID_REQUEST_LEN)return EMU_ID_INVALID;
    uint64_t n=0;
    for(size_t i=4;i<EMU_ID_REQUEST_LEN;i++){
        int v=nibble((unsigned char)line[i]);
        if(v<0)return EMU_ID_INVALID;
        n=(n<<4)|(uint64_t)v;
    }
    if(n==0)return EMU_ID_INVALID;
    *nonce=n;
    return EMU_ID_OK;
}

static int lower(unsigned char c){return c>='a' && c<='z';}
static int project_valid(const char *p,size_t n)
{
    if(p==NULL || n==0 || n>EMU_ID_PROJECT_MAX || !lower((unsigned char)p[0]))return 0;
    for(size_t i=1;i<n;i++){
        unsigned char c=(unsigned char)p[i];
        if(!lower(c) && !(c>='0' && c<='9') && c!='_' && c!='-')return 0;
    }
    return 1;
}
static void hex16(char *p,uint64_t n)
{
    static const char digits[]="0123456789ABCDEF";
    for(size_t i=0;i<16;i++){
        p[15-i]=digits[n&UINT64_C(15)];
        n>>=4;
    }
}
size_t emu_id_reply(uint64_t nonce,uint64_t boot,const char *project,
                    size_t n,char *out,size_t cap)
{
    if(out==NULL || cap==0)return 0;
    out[0]=0;
    if(nonce==0 || boot==0 || !project_valid(project,n))return 0;
    const size_t total=43+n;
    if(cap<=total)return 0;
    memcpy(out,"EMUID 1 ",8);hex16(out+8,nonce);
    out[24]=' ';hex16(out+25,boot);out[41]=' ';
    memcpy(out+42,project,n);out[42+n]='\n';out[total]=0;
    return total;
}
