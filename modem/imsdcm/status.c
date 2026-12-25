// SPDX-License-Identifier: Apache-2.0
#include "dcm.h"
// B26 spartan. Use one private QRTR client per service on modem node 3.
// Each gets a temporary IMS binding to subscription index 0 (first SIM).
// Neither client changes registration, service configuration or SIM mapping.
// Only the allowlisted fields are printed. Discard free-form error text.
#include <linux/qrtr.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#ifndef AF_QIPCRTR
#define AF_QIPCRTR 42
#endif
#if __BYTE_ORDER__ != __ORDER_LITTLE_ENDIAN__
#error little endian required
#endif
enum { IMSA = 33, IMSS = 18, BIND_A = 0x33, BIND_S = 0x98,
       REGISTRATION = 0x20, SERVICES = 0x21, CONFIG = 0x90 };
static const char *name(unsigned svc) {return svc == IMSA ? "IMSA" : "IMSS";}
static const char *label(unsigned msg) {
    switch(msg) {
        case BIND_A: case BIND_S: return "bind";
        case REGISTRATION: return "registration";
        case SERVICES: return "services";
        case CONFIG: return "configuration";
        default: return "unknown";
    }
}
typedef struct {const uint8_t *p; size_t n;} item;
static unsigned u16(const uint8_t *p) {return p[0] + (p[1]<<8);}
static const char *value(item v,const char *const *table,size_t n) {
    if(!v.p) return "unreported";
    if(v.n!=4 || v.p[1] || v.p[2] || v.p[3] || v.p[0]>=n)return "unknown";
    return table[v.p[0]];
}
static const char *flag(item v) {
    if (!v.p) return "unreported";
    if (v.n != 1 || v.p[0] > 1) return "unknown";
    return v.p[0] ? "yes" : "no";
}
static bool unregistered,configured;
static enum ims_access access_state;
static void status(const item *f,uint8_t msg) {
    static const char *const reg[]={"unregistered","registering","registered","limited"};
    static const char *const srv[]={"unavailable","limited","available"};
    static const char *const tech[]={"WLAN","WWAN","IWLAN"};
    if(msg==REGISTRATION) {
        unregistered=!strcmp(value(f[0x12],reg,4),"unregistered") &&
                     !strcmp(value(f[0x14],tech,3),"WWAN");
        if (!strcmp(value(f[0x14],tech,3),"WWAN")) {
            const char *state=value(f[0x12],reg,4);
            if (unregistered) access_state=IMS_OFFLINE;
            else if (!strcmp(state,"registering")) access_state=IMS_PENDING;
            else if (!strcmp(state,"registered")) access_state=IMS_REGISTERED;
        }
        printf("Modem IMS registration %s transport %s\n",value(f[0x12],reg,4),value(f[0x14],tech,3));
        if(f[0x11].n==2 && u16(f[0x11].p))printf("IMS registration error code %u\n",u16(f[0x11].p));
    } else {
        if (access_state==IMS_REGISTERED &&
            !strcmp(value(f[0x11],srv,3),"available") &&
            !strcmp(value(f[0x14],tech,3),"WWAN"))
            access_state=IMS_VOICE;
        printf("IMS SMS %s transport %s\n",value(f[0x10],srv,3),value(f[0x13],tech,3));
        printf("IMS voice %s transport %s\n",value(f[0x11],srv,3),value(f[0x14],tech,3));
    }
}
// Return 0 for an unrelated/malformed response, -1 on modem error, 1 on success.
static int decode(const uint8_t *p,size_t len,uint8_t tx,uint8_t msg) {
    if(len<7 || p[0]!=2 || u16(p+1)!=tx || u16(p+3)!=msg || u16(p+5)!=len-7) return 0;
    item f[256]={{0}};
    for(size_t pos=7;pos<len;) {
        if(len-pos<3)return 0;
        unsigned k=p[pos]; size_t n=u16(p+pos+1); pos+=3;
        if(n>len-pos || f[k].p)return 0;
        f[k]=(item){p+pos,n}; pos+=n;
    }
    if(f[2].n!=4) return 0;
    if (msg!=REGISTRATION && msg!=SERVICES && msg!=BIND_A && msg!=BIND_S && msg!=CONFIG)
        return 0;
    const char *who=name((msg==BIND_S || msg==CONFIG) ? IMSS : IMSA);
    unsigned result=u16(f[2].p),error=u16(f[2].p+2);
    if(result>1 || (!result && error))return 0;
    if(result) {
        printf("%s %s QMI error %u%s\n",who,label(msg),error,
               error==70 ? " InvalidOperation" : "");
        return -1;
    }
    if(msg==BIND_A || msg==BIND_S) {
        printf("%s client bound to first subscription\n",who);
    } else if(msg==CONFIG) {
        // IMSS Get IMS Services Enabled Setting per libqmi. These flags
        // describe configured features, not registration with a network.
        configured=!strcmp(flag(f[0x19]),"yes") && !strcmp(flag(f[0x11]),"yes");
        printf("IMS configured registration %s voice %s SMS %s\n",
               flag(f[0x19]),flag(f[0x11]),flag(f[0x1b]));
    } else {
        status(f,msg);
    }
    return 1;
}
static int64_t now_ms(void) {
    struct timespec t={0};
    clock_gettime(CLOCK_MONOTONIC,&t);
    return (int64_t)t.tv_sec*1000+t.tv_nsec/1000000;
}
static ssize_t receive(int fd,int64_t until,const struct sockaddr_qrtr *src,void *buf,size_t cap) {
    for(int i=0;i<64;i++) {
        int64_t left=until-now_ms();
        struct pollfd p={.fd=fd,.events=POLLIN};
        if(left<=0 || poll(&p,1,(int)left)<=0 || !(p.revents&POLLIN))break;
        struct sockaddr_qrtr peer={0};
        socklen_t n=sizeof(peer);
        ssize_t r=recvfrom(fd,buf,cap,MSG_DONTWAIT,(struct sockaddr *)&peer,&n);
        if(r<=0)break;
        if((size_t)r<cap && n==sizeof(peer) && peer.sq_family==AF_QIPCRTR &&
           peer.sq_node==src->sq_node && peer.sq_port==src->sq_port)return r;
    }
    return -1;
}
static int discover(int fd,unsigned svc,struct sockaddr_qrtr *target) {
    struct sockaddr_qrtr ctrl={0};
    socklen_t n=sizeof(ctrl);
    if(getsockname(fd,(struct sockaddr *)&ctrl,&n) || n!=sizeof(ctrl) || ctrl.sq_family!=AF_QIPCRTR)return 0;
    ctrl.sq_port=QRTR_PORT_CTRL;
    struct qrtr_ctrl_pkt lookup={.cmd=QRTR_TYPE_NEW_LOOKUP};
    lookup.server.service=svc;
    if(sendto(fd,&lookup,sizeof(lookup),0,(struct sockaddr *)&ctrl,n)!=(ssize_t)sizeof(lookup))return 0;
    int64_t end=now_ms()+2500;
    for(int i=0;i<32;i++) {
        uint8_t buf[128];
        ssize_t r=receive(fd,end,&ctrl,buf,sizeof(buf));
        if(r<0)break;
        struct qrtr_ctrl_pkt packet;
        if((size_t)r<sizeof(packet))continue;
        memcpy(&packet,buf,sizeof(packet));
        if(packet.cmd!=QRTR_TYPE_NEW_SERVER)continue;
        if(packet.server.service==0)break;
        // B26's SDX55 is node 3. IMSA and IMSS both advertise version 1, instance 0.
        if(packet.server.service==svc && packet.server.node==3 && packet.server.instance==1 &&
           packet.server.port>0 && packet.server.port<QRTR_PORT_CTRL) {
            *target=(struct sockaddr_qrtr){.sq_family=AF_QIPCRTR,.sq_node=3,.sq_port=packet.server.port};
            return 1;
        }
    }
    return 0;
}
static int request(int fd,const struct sockaddr_qrtr *target,unsigned svc,uint8_t tx,uint8_t msg) {
    // IMSA has an optional binding TLV, IMSS has a mandatory binding TLV.
    // The spartan RIL maps the primary stack to the zero-based index 0.
    uint8_t q[14]={0,tx,0,msg,0,0,0};
    size_t len=7;
    if ((svc==IMSA && msg==BIND_A) || (svc==IMSS && msg==BIND_S)) {
        q[5]=7;
        q[7]=svc==IMSA ? 0x10 : 0x01;
        q[8]=4; // uint32 LE value 0 in q[10..13]
        len=14;
    } else if (!(svc==IMSA && (msg==REGISTRATION || msg==SERVICES)) &&
               !(svc==IMSS && msg==CONFIG)) {
        return 0;
    }
    if(sendto(fd,q,len,0,(const struct sockaddr *)target,sizeof(*target))!=(ssize_t)len) {
        printf("%s %s send failed\n",name(svc),label(msg));
        return 0;
    }
    int64_t end=now_ms()+3000;
    for(int j=0;j<24;j++) {
        uint8_t buf[8192];
        ssize_t n=receive(fd,end,target,buf,sizeof(buf));
        if(n<0)break;
        int result=decode(buf,(size_t)n,tx,msg);
        if(result)return result==1;
    }
    printf("%s %s no matching reply\n",name(svc),label(msg));
    return 0;
}
static int inspect(unsigned svc) {
    int fd=socket(AF_QIPCRTR,SOCK_DGRAM|SOCK_CLOEXEC,0);
    if(fd<0){puts("Local QRTR socket unavailable");return 0;}
    struct sockaddr_qrtr target={0};
    int ok=0;
    if(!discover(fd,svc,&target)) {
        printf("%s service unavailable\n",name(svc));
    } else if(request(fd,&target,svc,1,svc==IMSA ? BIND_A : BIND_S)) {
        if(svc==IMSA) {
            int reg=request(fd,&target,svc,2,REGISTRATION);
            int services=request(fd,&target,svc,3,SERVICES);
            ok=reg && services;
        } else {
            ok=request(fd,&target,svc,2,CONFIG);
        }
    }
    close(fd);
    return ok;
}
// Only one reader runs in this process. The startup probe completes before
// the service starts. No IMSS configuration bit can grant voice availability.
enum ims_access ims_read_access(void) {
    access_state=IMS_UNKNOWN;
    return inspect(IMSA) ? access_state : IMS_UNKNOWN;
}
int ims_status(void) {
    access_state=IMS_UNKNOWN;
    unregistered=configured=false;
    int a=inspect(IMSA);
    int s=inspect(IMSS);
    return a && s ? 0 : 1;
}
bool ims_can_start(void){
    return !ims_status() && unregistered && configured;
}
