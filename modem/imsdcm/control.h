// SPDX-License-Identifier: Apache-2.0
// The debug product uses two disabled init actions. The USB launcher instead
// supplies short leases on stdin. No saved SIM information or auto-redial.
#ifndef SPARTAN_CONTROL_H
#define SPARTAN_CONTROL_H
#define STOP "vendor.spartan.ims.stop"
#define STATE "vendor.spartan.ims.state"
#define HOLD "vendor.spartan.vowifi.hold"
static char request_key[80];
static bool android_mode;
static bool auto_mode;
static time_t lease_end;
static bool valid_key(const char *key){
    const char *dot=strchr(key,'.');
    if(!dot || dot==key || dot-key>6 || strspn(key,"0123456789")!=(size_t)(dot-key))return false;
    return strlen(dot+1)==64 && strspn(dot+1,"0123456789abcdef")==64;
}
static void publish_state(const char *state){
#ifdef __ANDROID__
    if(android_mode && __system_property_set(STATE,state))stop_flag=1;
#else
    (void)state;
#endif
}
static bool session_permitted(time_t now){
    if(stop_flag)return false;
    if(!android_mode)return now<lease_end;
#ifdef __ANDROID__
    char value[PROP_VALUE_MAX];
    return __system_property_get(STOP,value)==1 && !strcmp(value,"0");
#else
    return false;
#endif
}
static bool pulse(const char *bytes,ssize_t n,time_t now){
    if(n<=0 || now>=lease_end)return false;
    for(ssize_t i=0;i<n;i++)if(bytes[i]!='+')return false;
    lease_end=now+50;
    return true;
}
// Restrict live traffic to the verified B26 route. Preserve the raw profile
// for duplicate requests. Never use the 3GPP2 field for LTE.
static bool supported_activation(const struct request *r){
    return r->op==ACT && r->apn==APN_IMS && !r->kind && r->rat==2 && r->ip==1 &&
        r->sub_valid && !r->subscription && r->slot_valid && r->slot==1 &&
        r->instance_valid && r->instance==1 && (r->profile>>16)==UINT16_MAX &&
        r->profile_3gpp && r->profile_3gpp<UINT8_MAX;
}
#endif
