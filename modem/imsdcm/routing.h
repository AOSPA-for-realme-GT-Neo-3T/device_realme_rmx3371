// SPDX-License-Identifier: Apache-2.0
#ifndef SPARTAN_ROUTING_H
#define SPARTAN_ROUTING_H
#include <stdbool.h>
#include <stdint.h>
struct tray {
    uint8_t present;  // UIM physical card state 0 unknown, 1 absent, 2 present
    uint8_t active,logical;
};
struct routing {
    unsigned count,primary,secondary;
    struct tray trays[2];
    bool ready;
    // Per-query comparisons only. Never cache the identifier in the result.
    enum card_check { ID_UNKNOWN, ID_MATCH, ID_DIFFERENT } identity[2];
    int wds;
};
// Only status requests. No slot changes, network registration, APN or binding writes.
bool read_routing(struct routing *out,bool verbose,const char *expected);
enum profile_result {
    PROFILE_MALFORMED, PROFILE_UNAVAILABLE, PROFILE_MODEM_ERROR, PROFILE_NAME,
    PROFILE_DISABLED, PROFILE_TYPE, PROFILE_FAMILY, PROFILE_EXACT, PROFILE_DUAL
};
enum profile_result check_ims_profile(unsigned index,unsigned family);
static inline unsigned primary_tray(const struct routing *r){
    unsigned found=0;
    if(!r->primary || !r->ready || r->count>2)return 0;
    for(unsigned i=0;i<r->count;i++){
        const struct tray *t=&r->trays[i];
        if(t->active && t->logical==r->primary){
            if(found || t->present!=2)return 0;
            found=i+1;
        }
    }
    return found;
}

#endif
