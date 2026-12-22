// SPDX-License-Identifier: Apache-2.0
#include "dcm.h"

struct engine {
    enum { IDLE, CONNECTING, READY, CANCELLING, STOPPING, FAULT } state;
    struct request owner,stop;
    uint8_t id;
    bool ack_stop;
};
enum job { OPEN_LINK, CLOSE_LINK };
static bool transmit(unsigned port,struct packet b);
static bool submit(enum job op, unsigned family);
static void finish_stop(struct engine *e, bool success) {
    if(e->ack_stop)transmit(e->stop.port,answer(&e->stop,e->id,success?SUCCESS:INTERNAL));
    e->ack_stop=false;
    e->state=success?IDLE:FAULT;
}
static void release_link(struct engine *e) {
    e->state=STOPPING;
    if(!submit(CLOSE_LINK,0))finish_stop(e,false);
}
static void finish_open(struct engine *e,const char *ip) {
    if(e->state==CANCELLING){
        release_link(e);
        return;
    }
    if(e->state!=CONNECTING)return;
    bool sent=transmit(e->owner.port,activated(&e->owner,e->id,ip));
    if(sent && ip)e->state=READY;
    else release_link(e);
}
static bool same_client(const struct request *a,const struct request *b) {
    return a->port==b->port && a->instance_valid==b->instance_valid &&
        (!a->instance_valid || a->instance==b->instance);
}
static void handle(struct engine *e,unsigned port,const uint8_t *buf,size_t n){
    struct request r;
    int code=decode_request(&r,port,buf,n);
    if(code==IGNORE)return;
    if(code!=SUCCESS){transmit(port,answer(&r,0,(unsigned)code));return;}
    if(r.op==ACT){
        if(e->state!=IDLE) {
            // A replay of a pending/active transaction gets the same handle.
            bool replay=(e->state==CONNECTING || e->state==READY) &&
                same_client(&e->owner,&r) && e->owner.tx==r.tx &&
                e->owner.seq_valid==r.seq_valid && e->owner.seq==r.seq &&
                e->owner.family==r.family && e->owner.profile==r.profile &&
                e->owner.sub_valid==r.sub_valid && e->owner.subscription==r.subscription &&
                e->owner.slot_valid==r.slot_valid && e->owner.slot==r.slot &&
                e->owner.apn==r.apn && e->owner.rat==r.rat;
            transmit(port,answer(&r,e->id,replay?SUCCESS:NOT_READY));
            return;
        }
        if(!++e->id)e->id=1;
        // This acknowledges the request only. Do not report activation until
        // the owned bearer is connected and has the requested address family.
        if(!transmit(port,answer(&r,e->id,SUCCESS)))return;
        e->owner=r;
        e->state=CONNECTING;
        if(!submit(OPEN_LINK,r.family))finish_open(e,NULL);
    }else if((e->state!=READY && e->state!=CONNECTING) || r.id!=e->id ||
             !same_client(&e->owner,&r)) {
        transmit(port,answer(&r,r.id,BAD_HANDLE));
    }else{
        e->ack_stop=true;
        e->stop=r;
        if(e->state==CONNECTING)e->state=CANCELLING;
        else release_link(e);
    }
}
static void peer_gone(struct engine *e, unsigned port) {
    if(e->owner.port!=port)return;
    e->ack_stop=false;
    if(e->state==READY)release_link(e);
    if(e->state==CONNECTING)e->state=CANCELLING;
}
