// SPDX-License-Identifier: Apache-2.0
// IMSDCM messages per libqmi data/qmi-service-imsdcm.json. No packed casts.
#include "dcm.h"
#include <string.h>
#include <strings.h>
#include <stdio.h>

static unsigned u16(const uint8_t *p) { return p[0] | (p[1] << 8); }
static uint32_t u32(const uint8_t *p) { return u16(p) | ((uint32_t)u16(p+2) << 16); }
struct field { const uint8_t *p; unsigned len; };
int decode_request(struct request *r, uint32_t port, const uint8_t *p, size_t n) {
    *r=(struct request){.port=port};
    if(!port || n<7 || n>1024 || p[0]!=0 || u16(p+5)!=n-7)return IGNORE;
    r->tx=u16(p+1);
    r->op=u16(p+3);
    if(r->op!=ACT && r->op!=DEACT)return UNSUPPORTED;
    struct field t[256]={0};
    for(size_t i=7;i<n;){
        if(n-i<3)return INVALID;
        unsigned k=p[i],len=u16(p+i+1); i+=3;
        if(t[k].p || len>n-i)return INVALID;
        t[k]=(struct field){p+i,len};
        i+=len;
        if(k!=1 && (k<16 || k>(r->op==ACT?19:16) || len!=4))return UNSUPPORTED;
    }
    unsigned idx=r->op==ACT?19:16;
    if(t[idx].p){
        r->instance_valid=true;
        r->instance=u32(t[idx].p);
    }
    if(r->op==DEACT){
        if(t[1].len!=1)return INVALID;
        r->id=t[1].p[0];
    }else {
        if(t[16].p){r->seq_valid=true;r->seq=u32(t[16].p);}
        if(t[17].p){r->sub_valid=true;r->subscription=u32(t[17].p);}
        if(t[18].p){r->slot_valid=true;r->slot=u32(t[18].p);}
        if(t[1].len<17 || t[1].len!=(unsigned)t[1].p[0]+17)return INVALID;
        const uint8_t *a=t[1].p,*v=a+1+*a;
        r->apn=!*a?APN_UNSET:(*a==3 && !strncasecmp((const char *)a+1,"ims",3))?APN_IMS:APN_OTHER;
        r->kind=u32(v);r->rat=u32(v+4);r->ip=u32(v+8);r->profile=u32(v+12);
    }
    r->parsed=true;
    // Keep the original instance in replies. The vendor daemon uses zero
    // when multi-subscription support is off. 2 has conflicting definitions.
    if(r->instance_valid && r->instance>1 && r->instance!=UINT32_MAX){
        r->reject="instance";return DENIED;
    }
    if(r->op==DEACT)return SUCCESS;
    // Vendor DSI maps subs 0 to primary and 1 to secondary. Never infer a
    // second subscription from a tray number. The service requires exactly
    // one matched card, on the UIM first physical and logical path.
    if(r->sub_valid && r->subscription && r->subscription!=UINT32_MAX){
        r->reject="subscription";return DENIED;
    }
    if(r->slot_valid && r->slot>1){r->reject="slot";return DENIED;}
    if(r->kind){r->reject="APN type";return DENIED;}
    if(r->apn==APN_OTHER){r->reject="APN name";return DENIED;}
    if(r->rat!=1 && r->rat!=2){r->reject="network";return UNSUPPORTED;}
    if(r->ip>1){r->reject="IP family";return UNSUPPORTED;}
    // In the spartan vendor daemon EPC carries two profile fields. The low
    // 16 bits go to the 3GPP selector, the high 16 to 3GPP2. Keep the raw
    // word for replay matching, but never pass it directly to WDS or MM.
    uint32_t index=r->profile;
    if(index==UINT32_MAX)index=0;  // existing whole-word no-profile sentinel
    else if(r->rat==2){
        index=r->profile & 0xffffu;
        // DSI's UMTS selector ultimately stores a byte. Treat all-ones
        // in the low half as 255 only if the record verifies, never as zero.
        if(index==UINT16_MAX)index=UINT8_MAX;
    }
    if(index>UINT8_MAX){r->reject="profile";return UNSUPPORTED;}
    r->profile_3gpp=(uint8_t)index;
    // A positive selector requires an exact WDS profile check in the worker.
    // The unused 3GPP2 half is never queried, bound or activated.
    r->family=(uint8_t)r->ip;
    return SUCCESS;
}

static const char *small_id(bool valid,uint32_t v){
    if(!valid)return "absent";
    switch(v){
    case 0:return "0";case 1:return "1";case 2:return "2";case 3:return "3";
    case UINT32_MAX:return "unset";default:return "other";
    }
}
static const char *profile_class(unsigned field){
    if(!field)return "zero";
    if(field==UINT16_MAX)return "all-ones";
    if(field==UINT8_MAX)return "limit";
    return field<UINT8_MAX?"indexed":"wide";
}
void describe_request(const struct request *r,int result){
    if(!r->parsed){puts("DCM policy blocked format");return;}
    printf("DCM route subscription %s slot %s instance %s\n",
           small_id(r->sub_valid,r->subscription),small_id(r->slot_valid,r->slot),
           small_id(r->instance_valid,r->instance));
    printf("DCM APN %s type %s network %s IP %s profile %s\n",
           r->apn==APN_IMS?"ims":r->apn==APN_UNSET?"empty":"other",
           r->kind==0?"ims":r->kind==2?"emergency":"other",
           r->rat==1?"LTE":r->rat==2?"EPC":r->rat==3?"WLAN":"other",
           r->ip==0?"v4":r->ip==1?"v6":"other",
           r->profile==0?"zero":r->profile==UINT32_MAX?"unset":
           (r->rat==2 && r->profile>>16)?"packed":r->profile<=255?"indexed":"other");
    if(r->rat==2)printf("DCM EPC 3GPP %s 3GPP2 %s\n",
        profile_class(r->profile&0xffffu),profile_class(r->profile>>16));
    if(result)printf("DCM policy blocked %s\n",r->reject?r->reject:"format");
    else puts("DCM request decoded");
}

static void put16(uint8_t *p,unsigned v) { p[0]=(uint8_t)v; p[1]=(uint8_t)(v>>8); }
static void put32(uint8_t *p,unsigned v) { put16(p,v); put16(p+2,v>>16); }
static void tlv(struct packet *b, unsigned tag, const void *v, size_t len) {
    if(!b->len || b->len>sizeof(b->data)-3 || len>sizeof(b->data)-b->len-3) {b->len=0;return;}
    uint8_t *d=b->data+b->len;
    d[0]=(uint8_t)tag;
    put16(d+1,(unsigned)len);
    memcpy(d+3,v,len);
    b->len+=3+len;
    put16(b->data+5,(unsigned)b->len-7);
}
static void number(struct packet *b,unsigned tag,unsigned val) {
    uint8_t x[4];put32(x,val);tlv(b,tag,x,4);
}
static struct packet initial(const struct request *r,bool ind,unsigned code) {
    struct packet b={.len=7};
    b.data[0]=ind?IND:RESP;
    put16(b.data+1,ind?0:r->tx);
    put16(b.data+3,r->op);
    number(&b,2,code?(code<<16)|1:0);
    return b;
}
struct packet answer(const struct request *r,uint8_t id,unsigned code) {
    struct packet b=initial(r,false,code);
    if(r->op==DEACT){
        tlv(&b,16,&r->id,1);
        if(r->instance_valid)number(&b,17,r->instance);
    }else if(r->op==ACT){
        if(!code)tlv(&b,16,&id,1);
        if(r->seq_valid)number(&b,17,r->seq);
        if(r->instance_valid)number(&b,18,r->instance);
    }
    return b;
}
struct packet activated(const struct request *r,uint8_t id,const char *addr) {
    uint8_t a[5+INET6_ADDRSTRLEN], ip[16];
    size_t n=addr?strnlen(addr,INET6_ADDRSTRLEN):0;
    if(!n || n>=INET6_ADDRSTRLEN ||
       inet_pton(r->family?AF_INET6:AF_INET,addr,ip)!=1) addr=NULL;
    struct packet b=initial(r,true,addr?SUCCESS:INTERNAL);
    tlv(&b,1,&id,1);
    if(r->seq_valid)number(&b,16,r->seq);
    if(addr){
        put32(a,r->family);a[4]=(uint8_t)n;
        memcpy(a+5,addr,n);tlv(&b,17,a,5+n);
    }
    if(r->instance_valid)number(&b,18,r->instance);
    return b;
}
