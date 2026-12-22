// SPDX-License-Identifier: Apache-2.0
#ifndef RMX3371_DCM_H
#define RMX3371_DCM_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <arpa/inet.h>
enum { DCM_SERVICE = 770, ACT = 0x20, DEACT = 0x21, RESP = 2, IND = 4 };
struct packet { uint8_t data[128]; size_t len; };
struct request {
    uint32_t port, seq, instance;
    uint16_t tx, op;
    uint8_t id, family, profile_3gpp;
    bool seq_valid, instance_valid, sub_valid, slot_valid, parsed;
    uint32_t subscription,slot,profile,kind,rat,ip;
    enum { APN_UNSET, APN_IMS, APN_OTHER } apn;
    const char *reject;
};
enum result { SUCCESS = 0, INTERNAL = 3, BAD_HANDLE = 9, INVALID = 48,
              NOT_READY = 52, DENIED = 82, UNSUPPORTED = 94, IGNORE = -1 };
int decode_request(struct request *r, uint32_t port, const uint8_t *p, size_t n);
struct packet answer(const struct request *r, uint8_t id, unsigned code);
struct packet activated(const struct request *r, uint8_t id, const char *addr);
enum ims_access { IMS_UNKNOWN, IMS_OFFLINE, IMS_PENDING, IMS_REGISTERED, IMS_VOICE };
enum ims_access ims_read_access(void);
int ims_status(void);
bool ims_can_start(void);
struct session;
bool session_eligible(const struct session *);
bool session_guard(struct session *);
struct session *session_new(unsigned id);
const char *session_token(const struct session *s);
bool session_start(struct session *s, unsigned family, unsigned profile, bool implicit);
bool session_first(const struct session *s);
void describe_request(const struct request *r,int result);
bool session_live(struct session *s);
const char *session_ip(const struct session *s);
bool session_stop(struct session *s);
void session_cancel(struct session *);
void session_free(struct session *s);
#endif
