// SPDX-License-Identifier: Apache-2.0
// QMI UIM Get Slot Status and Get Card Status, WDS Get Bind Subscription.
// Only query node 3. Compare ICCID in the receive buffer. The result contains
// only a match flag and non-identifying slot and application state.
#include "routing.h"
#include <linux/qrtr.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#ifndef AF_QIPCRTR
#define AF_QIPCRTR 42
#endif
enum { UIM=11, WDS=1, SLOT_STATUS=0x47, CARD_STATUS=0x2f, BIND_STATUS=0xb0 };
static uint16_t le16(const uint8_t *p){return p[0]|(p[1]<<8);}
static uint32_t le32(const uint8_t *p){return le16(p)|((uint32_t)le16(p+2)<<16);}
// Mirror the BCD ordering in B26 mm_3gpp_parse_iccid(). Accept only a
// complete numeric identifier and an optional final filler nibble. Never
// print either input, return the digits or put them in the consent token.
static enum card_check compare_identifier(const uint8_t *bytes,size_t n,const char *expected){
    if(!expected || n!=10 || (bytes[0]!=0x98 && bytes[0]!=0x89))return ID_UNKNOWN;
    size_t len=strlen(expected);
    if((len!=19 && len!=20) || strncmp(expected,"89",2) ||
       strspn(expected,"0123456789")!=len)return ID_UNKNOWN;
    bool bcd=bytes[0]==0x98;
    unsigned diff=0;
    for(unsigned j=0;j<20;j++){
        unsigned nibble=bytes[j/2] >> (((j&1)==bcd)?4:0) & 15;
        if(nibble>9 && !(j==19 && nibble==15))return ID_UNKNOWN;
        unsigned wanted=j<len?(unsigned)(expected[j]-'0'):15;
        diff|=wanted^nibble;
    }
    return diff?ID_DIFFERENT:ID_MATCH;
}
static bool slots(struct routing *r,const uint8_t *p,size_t n,const char *expected){
    if(!n || p[0]<1 || p[0]>2)return false;
    unsigned count=*p++;n--;
    for(unsigned i=0;i<count;i++){
        if(n<10)return false;
        unsigned card=le32(p),active=le32(p+4),logical=p[8],size=10u+p[9];
        if(card>2 || active>1 || size>n)return false;
        if(active && (logical<1 || logical>2)){
            if(card!=1)return false;
            logical=0;
        }
        r->identity[i]=card==2?compare_identifier(p+10,p[9],expected):ID_UNKNOWN;
        r->trays[i]=(struct tray){card,active,active?logical:0};
        p+=size;n-=size;
    }
    if(n)return false;
    r->count=count;
    return true;
}
static bool cards(struct routing *r,const uint8_t *p,size_t n){
    if(n<9 || !p[8] || p[8]>2)return false;
    unsigned a=le16(p),b=le16(p+4),count=p[8];
    if((a!=0xffff && (a>>8)>=count) || (b!=0xffff && (b>>8)>=count))return false;
    bool primary=a==0xffff,secondary=b==0xffff,ready=false;
    p+=9;n-=9;
    for(unsigned i=0;i<count;i++){
        if(n<6)return false;
        unsigned state=p[0],apps=p[5];
        p+=6;n-=6;
        for(unsigned j=0;j<apps;j++){
            if(n<14 || 14u+p[6]>n)return false;
            unsigned size=14u+p[6],index=(i<<8)|j;
            if(index==a){
                primary=true;
                ready=state==1 && (p[0]==1 || p[0]==2) && p[1]==7;
            }
            if(index==b)secondary=true;
            p+=size;n-=size;
        }
    }
    if(n || !primary || !secondary)return false;
    r->primary=a==0xffff?0:(a>>8)+1;
    r->secondary=b==0xffff?0:(b>>8)+1;
    r->ready=ready;
    return true;
}
static bool parse(struct routing *r,unsigned op,const uint8_t *p,size_t n,const char *expected){
    if(n<7 || p[0]!=2 || le16(p+1)!=op || le16(p+3)!=op || le16(p+5)!=n-7)return false;
    const uint8_t *field=NULL;
    unsigned length=0;
    bool ok=false;
    for(size_t i=7;i<n;){
        if(n-i<3)return false;
        unsigned tag=p[i],len=le16(p+i+1);i+=3;
        if(len>n-i)return false;
        if(tag==2){
            if(ok || len!=4 || le32(p+i)!=0)return false;
            ok=true;
        }else if(tag==0x10){
            if(field)return false;
            field=p+i;length=len;
        }
        i+=len;
    }
    if(!ok || !field)return false;
    if(op==SLOT_STATUS)return slots(r,field,length,expected);
    if(op==CARD_STATUS)return cards(r,field,length);
    if(op==BIND_STATUS && length==4 && le32(field)<=2){
        r->wds=(int)le32(field);return true;
    }
    return false;
}
static int64_t millis(void){
    struct timespec t;
    if(clock_gettime(CLOCK_MONOTONIC,&t))return -1;
    return (int64_t)t.tv_sec*1000+t.tv_nsec/1000000;
}
static ssize_t receive_from(int fd,int64_t until,const struct sockaddr_qrtr *expected,uint8_t *buf,size_t cap){
    for(unsigned j=0;j<32;j++){
        int64_t now=millis();
        struct pollfd pollfd={.fd=fd,.events=POLLIN};
        if(now<0 || now>=until || poll(&pollfd,1,(int)(until-now))<=0 || !(pollfd.revents&POLLIN))break;
        struct sockaddr_qrtr from={0};
        socklen_t l=sizeof(from);
        ssize_t size=recvfrom(fd,buf,cap,MSG_DONTWAIT,(void *)&from,&l);
        if(size<0)break;
        if(l==sizeof(from) && from.sq_family==AF_QIPCRTR && from.sq_node==expected->sq_node &&
           from.sq_port==expected->sq_port && (size_t)size<cap)return size;
    }
    return -1;
}
static bool lookup(int fd,unsigned service,struct sockaddr_qrtr *target){
    struct sockaddr_qrtr ns={0};
    socklen_t l=sizeof(ns);
    if(getsockname(fd,(void *)&ns,&l) || l!=sizeof(ns) || ns.sq_family!=AF_QIPCRTR)return false;
    ns.sq_port=QRTR_PORT_CTRL;
    struct qrtr_ctrl_pkt search={.cmd=QRTR_TYPE_NEW_LOOKUP,.server={.service=service}};
    if(sendto(fd,&search,sizeof(search),0,(void *)&ns,l)!=(ssize_t)sizeof(search))return false;
    int64_t until=millis()+1800;
    for(unsigned i=0;i<16;i++){
        uint8_t b[128];
        ssize_t n=receive_from(fd,until,&ns,b,sizeof(b));
        if(n<0)break;
        struct qrtr_ctrl_pkt response;
        if(n!=(ssize_t)sizeof(response))continue;
        memcpy(&response,b,sizeof(response));
        if(response.cmd!=QRTR_TYPE_NEW_SERVER)continue;
        if(!response.server.service)break;
        if(response.server.service==service && response.server.node==3 &&
           response.server.instance>0 && response.server.instance<256 &&
           response.server.port && response.server.port<QRTR_PORT_CTRL){
            *target=(struct sockaddr_qrtr){AF_QIPCRTR,3,response.server.port};
            return true;
        }
    }
    return false;
}
static bool query(struct routing *r,unsigned op,const char *expected){
    if(op!=SLOT_STATUS && op!=CARD_STATUS && op!=BIND_STATUS)return false;
    const unsigned service=op==BIND_STATUS?WDS:UIM;
    int fd=socket(AF_QIPCRTR,SOCK_DGRAM|SOCK_CLOEXEC,0);
    if(fd<0)return false;
    bool ok=false;
    struct sockaddr_qrtr to={0};
    uint8_t request[7]={0,op,0,op,0,0,0};
    if(lookup(fd,service,&to) && sendto(fd,request,sizeof(request),0,(void *)&to,sizeof(to))==7){
        int64_t until=millis()+2500;
        for(unsigned j=0;j<16;j++){
            uint8_t buf[8192];
            ssize_t n=receive_from(fd,until,&to,buf,sizeof(buf));
            if(n<0)break;
            if(n<7 || buf[0]!=2 || le16(buf+1)!=op || le16(buf+3)!=op)continue;
            ok=parse(r,op,buf,(size_t)n,expected);
            break;
        }
    }
    close(fd);
    return ok;
}
bool read_routing(struct routing *out,bool verbose,const char *expected){
    struct routing r={.wds=-1};
    bool physical=query(&r,SLOT_STATUS,expected),logical=query(&r,CARD_STATUS,NULL);
    query(&r,BIND_STATUS,NULL);
    if(verbose){
        if(!physical)puts("UIM physical slot status unavailable");
        else for(unsigned i=0;i<r.count;i++){
            const struct tray *t=&r.trays[i];
            printf("UIM tray %u card %s active %s logical %u\n",i+1,t->present==2?"present":t->present?"absent":"unknown",
                   t->active?"yes":"no",t->logical);
        }
        if(!logical)puts("UIM application status unavailable");
        else printf("UIM GW primary logical %u ready %s secondary logical %u\n",r.primary,r.ready?"yes":"no",r.secondary);
        printf("WDS new client binding %s\n",r.wds==1?"primary":r.wds==2?"secondary":r.wds==0?"default":"unreported");
        if(physical && logical && primary_tray(&r))printf("UIM primary application maps to tray %u\n",primary_tray(&r));
    }
    *out=r;
    return physical && logical;
}

// If the modem names a profile, read just that 3GPP record. Do not list,
// modify, output, or retain profiles. Never use the Internet profile.
static enum profile_result profile_match(const uint8_t *p,size_t n,unsigned family){
    if(family>1 || n<7 || p[0]!=2 || le16(p+1)!=0x2b || le16(p+3)!=0x2b || le16(p+5)!=n-7)
        return PROFILE_MALFORMED;
    bool seen[256]={0},dual=false;
    for(size_t i=7;i<n;){
        if(n-i<3)return PROFILE_MALFORMED;
        unsigned tag=p[i],len=le16(p+i+1);i+=3;
        if(seen[tag] || n-i<len)return PROFILE_MALFORMED;
        seen[tag]=true;
        const uint8_t *v=p+i;i+=len;
        switch(tag){
        case 2:
            if(len!=4)return PROFILE_MALFORMED;
            if(le32(v))return PROFILE_MODEM_ERROR;
            break;
        case 0x11:
            if(len!=1)return PROFILE_MALFORMED;
            dual=v[0]==3;
            if(!dual && v[0]!=(family?2:0))return PROFILE_FAMILY;
            break;
        case 0x14:
            if(len!=3 || (v[0]|32)!='i' || (v[1]|32)!='m' || (v[2]|32)!='s')return PROFILE_NAME;
            break;
        case 0x2f:
            if(len!=1)return PROFILE_MALFORMED;
            if(v[0])return PROFILE_DISABLED;
            break;
        case 0xdd:
            // A supplied WDS APN mask must explicitly name only IMS.
            if(len!=8)return PROFILE_MALFORMED;
            if(le32(v)!=2 || le32(v+4)!=0)return PROFILE_TYPE;
            break;
        }
    }
    if(!seen[2] || !seen[0x11] || !seen[0x14])return PROFILE_MALFORMED;
    return dual?PROFILE_DUAL:PROFILE_EXACT;
}
enum profile_result check_ims_profile(unsigned index,unsigned family){
    if(!index || index>UINT8_MAX || family>1)return PROFILE_MALFORMED;
    int fd=socket(AF_QIPCRTR,SOCK_DGRAM|SOCK_CLOEXEC,0);
    if(fd<0)return PROFILE_UNAVAILABLE;
    struct sockaddr_qrtr to={0};
    uint8_t request[]={0,0x2b,0,0x2b,0,5,0,1,2,0,0,(uint8_t)index};
    enum profile_result result=PROFILE_UNAVAILABLE;
    if(lookup(fd,WDS,&to) && sendto(fd,request,sizeof(request),0,(void *)&to,sizeof(to))==(ssize_t)sizeof(request)){
        uint8_t buf[8192];
        int64_t until=millis()+2500;
        for(unsigned j=0;j<16;j++){
            ssize_t n=receive_from(fd,until,&to,buf,sizeof(buf));
            if(n<0)break;
            if(n<7 || buf[0]!=2 || le16(buf+1)!=0x2b || le16(buf+3)!=0x2b)continue;
            result=profile_match(buf,(size_t)n,family);
            break;
        }
        for(size_t i=0;i<sizeof(buf);i++)((volatile uint8_t *)buf)[i]=0;
    }
    close(fd);
    return result;
}
