// SPDX-License-Identifier: Apache-2.0
// Private bearer for a single home subscription. Never call Simple.Connect,
// mutate an APN profile, configure the default network, or adopt another bearer.
#include "dcm.h"
#include "routing.h"
#include <gio/gio.h>
#include <string.h>
#include <stdio.h>
#include <limits.h>
#include <stdatomic.h>

#define BUS "org.freedesktop.ModemManager1"
#define MODEM BUS ".Modem"
#define BEARER BUS ".Bearer"
#define ROOT "/org/freedesktop/ModemManager1"
#define PROPS "org.freedesktop.DBus.Properties"
#define DBUS "org.freedesktop.DBus"
#define VENDOR_BUS "unix:path=/data/vendor/dbus/system_bus_socket"
struct session {
    GDBusConnection *bus;
    char *owner,*modem,*bearer,*sim,*token;
    unsigned slot,physical,logical;
    unsigned family,profile;
    bool jio,dual,lte,guarded;
    atomic_bool cancelled;
    char *active_card;
    char ip[INET6_ADDRSTRLEN];
    bool down,uncertain;
};

#define MANAGER "org.freedesktop.DBus.ObjectManager"
#define SNAPSHOT "(a{oa{sa{sv}}})"
#ifndef MOCK_MM
// Never print the reply, a raw error, an object path or a subscriber identifier.
static void report_error(const char *step,const GError *err){
    const char *kind="unavailable";
    if(g_error_matches(err,G_DBUS_ERROR,G_DBUS_ERROR_ACCESS_DENIED) ||
       g_error_matches(err,G_IO_ERROR,G_IO_ERROR_PERMISSION_DENIED))kind="permission denied";
    else if(g_error_matches(err,G_DBUS_ERROR,G_DBUS_ERROR_UNKNOWN_OBJECT))kind="unknown object";
    else if(g_error_matches(err,G_DBUS_ERROR,G_DBUS_ERROR_UNKNOWN_PROPERTY))kind="unknown property";
    else if(g_error_matches(err,G_DBUS_ERROR,G_DBUS_ERROR_UNKNOWN_INTERFACE))kind="unknown interface";
    else if(g_error_matches(err,G_DBUS_ERROR,G_DBUS_ERROR_UNKNOWN_METHOD))kind="unknown method";
    else if(g_error_matches(err,G_DBUS_ERROR,G_DBUS_ERROR_NAME_HAS_NO_OWNER) ||
            g_error_matches(err,G_DBUS_ERROR,G_DBUS_ERROR_SERVICE_UNKNOWN))kind="owner unavailable";
    else if(g_error_matches(err,G_IO_ERROR,G_IO_ERROR_TIMED_OUT) ||
            g_error_matches(err,G_DBUS_ERROR,G_DBUS_ERROR_NO_REPLY))kind="timeout";
    else if(g_error_matches(err,G_IO_ERROR,G_IO_ERROR_CLOSED))kind="bus closed";
    else if(g_error_matches(err,G_IO_ERROR,G_IO_ERROR_INVALID_ARGUMENT))kind="invalid argument";
    else if(err && g_dbus_error_is_remote_error(err))kind="remote error";
    printf("MM bus %s failed (%s)\n",step,kind);
}
#endif
#ifdef MOCK_MM
static GVariant *mock_call(const char*,const char*,const char*,const char*,GVariant*,const char*);
#endif
static GVariant *call(struct session *s,const char *path,const char *iface,
                      const char *method,GVariant *args,const char *type) {
    const char *dest=!strcmp(iface,DBUS)?DBUS:s->owner;
#ifdef MOCK_MM
    GVariant *reply=mock_call(dest,path,iface,method,args,type);
    if(args)g_variant_unref(g_variant_ref_sink(args));
    return reply?g_variant_ref_sink(reply):NULL;
#else
    int timeout=!strcmp(method,"Connect") ? 125000 : !strcmp(method,"Disconnect") ? 35000 : 10000;
    g_autoptr(GError) err=NULL;
    GVariant *reply=g_dbus_connection_call_sync(s->bus,dest,path,iface,method,args,
        G_VARIANT_TYPE(type),G_DBUS_CALL_FLAGS_NO_AUTO_START,timeout,NULL,&err);
    if(!reply)report_error(method,err);
    return reply;
#endif
}
static GVariant *getprop(struct session *s,const char *path,const char *iface,
                         const char *name,const char *type) {
    g_autoptr(GVariant) r=call(s,path,PROPS,"Get",g_variant_new("(ss)",iface,name),"(v)");
    if(!r)return NULL;
    GVariant *v=NULL;
    g_variant_get(r,"(v)",&v);
    if(!g_variant_is_of_type(v,G_VARIANT_TYPE(type))) {g_variant_unref(v);return NULL;}
    return v;
}
static bool refuse(const char *reason) {
    printf("MM check failed (%s)\n",reason);
    return false;
}
bool session_eligible(const struct session *s) {
    return session_first(s) && s->jio && s->lte;
}
static bool matches_board(struct session *s) {
    // Read modem and 3GPP properties in one ObjectManager response, as in
    // mmcli. The SIM is exported separately as a GDBusInterfaceSkeleton.
    g_autoptr(GVariant) r=call(s,ROOT,MANAGER,"GetManagedObjects",NULL,SNAPSHOT);
    if(!r)return refuse("modem snapshot");
    g_autoptr(GVariant) objects=g_variant_get_child_value(r,0);
    GVariantIter it;
    const char *path;
    g_variant_iter_init(&it,objects);
    GVariant *entry;
    while(g_variant_iter_next(&it,"{&o@a{sa{sv}}}",&path,&entry)){
        g_autoptr(GVariant) item=entry;
        g_autoptr(GVariant) other=g_variant_lookup_value(item,MODEM,G_VARIANT_TYPE_VARDICT);
        if(!other)continue;
        if(!s->modem){
            const char *start=ROOT "/Modem/";
            if(!g_str_has_prefix(path,start))return refuse("modem snapshot");
            const char *index=path+strlen(start);
            if(!*index || strlen(index)>6 || strspn(index,"0123456789")!=strlen(index))
                return refuse("modem snapshot");
            s->modem=g_strdup(path);
        }
        if(strcmp(path,s->modem))return refuse("multiple modems");
    }
    if(!s->modem)return refuse("modem disappeared");
    g_autoptr(GVariant) ifaces=g_variant_lookup_value(objects,s->modem,G_VARIANT_TYPE("a{sa{sv}}"));
    if(!ifaces)return refuse("modem disappeared");
    g_autoptr(GVariant) m=g_variant_lookup_value(ifaces,MODEM,G_VARIANT_TYPE_VARDICT);
    g_autoptr(GVariant) network=g_variant_lookup_value(ifaces,MODEM ".Modem3gpp",G_VARIANT_TYPE_VARDICT);
    const char *port,*sim;
    guint32 reg,slot;
    if(!m || !g_variant_lookup(m,"PrimaryPort","&s",&port))return refuse("missing port");
    if(strcmp(port,"qrtr3"))return refuse("unexpected port");
    if(!network || !g_variant_lookup(network,"RegistrationState","u",&reg))return refuse("missing registration");
    if(reg!=1)return refuse("outside home registration");
    const char *code=NULL;
    s->jio=g_variant_lookup(network,"OperatorCode","&s",&code) &&
        strlen(code)==6 && strspn(code,"0123456789")==6 &&
        (!strcmp(code,"405840") || (strcmp(code,"405854")>=0 && strcmp(code,"405874")<=0));
    guint32 rat=0;
    s->lte=g_variant_lookup(m,"AccessTechnologies","u",&rat) && rat==(1u<<14);
    if(s->guarded && (!s->lte || !s->jio))return refuse("Jio LTE lost");
    // Sim can be a fallback object created separately from the physical slot
    // array. Read hardware even if the cached objects are missing or unequal.
    bool have_sim=g_variant_lookup(m,"Sim","&o",&sim) && g_str_has_prefix(sim,ROOT "/SIM/");
    bool have_slot=g_variant_lookup(m,"PrimarySimSlot","u",&slot);
    g_autoptr(GVariant) slots=g_variant_lookup_value(m,"SimSlots",G_VARIANT_TYPE("ao"));
    gsize n=slots?g_variant_n_children(slots):0;
    if(s->sim && (!have_sim || !have_slot || slot!=s->slot || strcmp(sim,s->sim)))
        return refuse("SIM changed");
    struct routing route={0};
    bool initial=!s->sim,obtained=false;
    if(!s->bearer || s->guarded){
        g_autoptr(GVariant) identifier=have_sim?getprop(s,sim,BUS ".Sim","SimIdentifier","s"):NULL;
        const char *value=identifier?g_variant_get_string(identifier,NULL):NULL;
        if(s->active_card && g_strcmp0(value,s->active_card))return refuse("SIM changed");
        obtained=read_routing(&route,initial,value);
        // Keep a comparison in this process only. Never include card data
        // in the consent token, console messages or a property.
        if(initial && obtained && value)s->active_card=g_strdup(value);
    }
    if(!have_sim)return refuse("missing primary SIM");
    if(!have_slot)return refuse("missing primary slot");
    if(!slots)return refuse("missing slot list");
    if((!slot && n) || slot>n || n>2)return refuse("inconsistent slot count");
    for(gsize i=0;i<n;i++){
        const char *card;
        g_variant_get_child(slots,i,"&o",&card);
        if(strcmp(card,"/") && !g_str_has_prefix(card,ROOT "/SIM/"))return refuse("malformed secondary slot");
        if(initial)printf("MM cached tray %u %s\n",(unsigned)i+1,
            !strcmp(card,"/")?"empty":!strcmp(card,sim)?"primary object":"other object");
    }
    if(!s->bearer || s->guarded){
        if(!obtained)return refuse("UIM slot or application status unavailable");
        if(n && n!=route.count)return refuse("UIM and MM slot counts differ");
        unsigned present=0;
        for(unsigned i=0;i<route.count;i++){
            if(!route.trays[i].present)return refuse("unknown card state");
            present+=route.trays[i].present==2;
        }
        if(present!=1)return refuse("expected exactly one physical card");
        unsigned selected=primary_tray(&route);
        if(!selected || route.secondary)return refuse("primary application ambiguous");
        if(route.wds==2)return refuse("WDS secondary binding");
        // A unique, ready primary GW application and exact card identity
        // must agree. Do not use slot order as an identity or switch slots.
        if(route.identity[selected-1]==ID_DIFFERENT)return refuse("SIM identity differs");
        if(route.identity[selected-1]!=ID_MATCH)return refuse("SIM identity unavailable");
        if(s->sim && (selected!=s->physical || route.primary!=s->logical))return refuse("SIM mapping changed");
        s->physical=selected;
        s->logical=route.primary;
        if(initial){
            puts("MM primary SIM matches the sole UIM card");
            if(slot && slot!=selected)puts("MM cached primary tray differs from UIM");
        }
    }
    g_autoptr(GVariant) active=getprop(s,sim,BUS ".Sim","Active","b");
    if(!active)return refuse("SIM activity unreadable");
    if(!g_variant_get_boolean(active))return refuse("SIM inactive");
    if(!s->sim){
        s->sim=g_strdup(sim);
        s->slot=slot;
        puts("MM primary SIM active");
    }
    return true;
}
static bool valid_path(const char *name) {
    const char *prefix=ROOT "/Bearer/";
    if(!g_str_has_prefix(name,prefix))return false;
    name+=strlen(prefix);
    return *name && strspn(name,"0123456789")==strlen(name);
}
static bool check_ip(const char *addr,bool v6) {
    if(!addr || strlen(addr)>=INET6_ADDRSTRLEN)return false;
    uint8_t b[16]={0};
    if(inet_pton(v6?AF_INET6:AF_INET,addr,b)!=1)return false;
    if(v6)return (b[0]&0xe0)==0x20 || (b[0]&0xfe)==0xfc;
    return b[0] && b[0]!=127 && b[0]<224 && !(b[0]==169 && b[1]==254);
}
struct session *session_new(unsigned id) {
    struct session *s=g_new0(struct session,1);
    atomic_init(&s->cancelled,false);
    if(id!=UINT_MAX)s->modem=g_strdup_printf(ROOT "/Modem/%u",id);
#ifndef MOCK_MM
    g_autoptr(GError) err=NULL;
    s->bus=g_dbus_connection_new_for_address_sync(VENDOR_BUS,
        G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT|G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION,
        NULL,NULL,&err);
    if(!s->bus) {report_error("Open",err);session_free(s);return NULL;}
#endif
    g_autoptr(GVariant) result=call(s,"/org/freedesktop/DBus",DBUS,"GetNameOwner",
                                   g_variant_new("(s)",BUS),"(s)");
    if(result)g_variant_get(result,"(s)",&s->owner);
    // Pin the unique owner across all operations, including cleanup. Object
    // paths can be reused after a ModemManager restart.
    if(!s->owner || !g_dbus_is_unique_name(s->owner)){
        refuse("ModemManager owner");
        session_free(s);return NULL;
    }
    if(!matches_board(s)){
        session_free(s);return NULL;
    }
    // Compare ephemeral D-Bus objects across the consent prompt. No SIM
    // identifier, telephone number or network identifier enters the token.
    g_autofree char *identity=g_strdup_printf("%s|%s|%s|%u|%u|%u",s->owner,s->modem,s->sim,s->slot,s->physical,s->logical);
    s->token=g_compute_checksum_for_string(G_CHECKSUM_SHA256,identity,-1);
    return s;
}
const char *session_token(const struct session *s){return s->token;}
bool session_first(const struct session *s){
    return s && s->physical==1 && s->logical==1;
}
static bool read_link(struct session *s) {
    g_autoptr(GVariant) props=call(s,s->bearer,PROPS,"GetAll",g_variant_new("(s)",BEARER),"(a{sv})");
    if(!props)return false;
    g_autoptr(GVariant) d=g_variant_get_child_value(props,0);
    gboolean up=FALSE,mux=FALSE;
    const char *ifname=NULL,*addr=NULL,*apn=NULL;
    unsigned ip=0;
    g_autoptr(GVariant) config=g_variant_lookup_value(d,s->family?"Ip6Config":"Ip4Config",G_VARIANT_TYPE_VARDICT);
    g_autoptr(GVariant) settings=g_variant_lookup_value(d,"Properties",G_VARIANT_TYPE_VARDICT);
    if(!config || !settings || !g_variant_lookup(d,"Connected","b",&up) || !up ||
       !g_variant_lookup(d,"Multiplexed","b",&mux) || !mux ||
       !g_variant_lookup(d,"Interface","&s",&ifname) ||
       !g_regex_match_simple("^qmapmux[0-9]+[.][0-9]+$",ifname,0,0) ||
       !g_variant_lookup(settings,"apn","&s",&apn) || strcmp(apn,"ims") ||
       !g_variant_lookup(settings,"ip-type","u",&ip) || (ip!=(1u<<s->family) && !(s->dual && ip==4)) ||
       !g_variant_lookup(config,"address","&s",&addr) || !check_ip(addr,s->family))return false;
    gint id=-1;
    if(s->profile && (!g_variant_lookup(settings,"profile-id","i",&id) || id!=(gint)s->profile ||
                      !g_variant_lookup(d,"ProfileId","i",&id) || id!=(gint)s->profile)){
        puts("DCM connected profile mismatch");return false;
    }
    if(s->ip[0] && strcmp(s->ip,addr))return false;
    g_strlcpy(s->ip,addr,sizeof(s->ip));
    return true;
}
bool session_guard(struct session *s) {
    if(!session_eligible(s))return false;
    s->guarded=true;
    return matches_board(s);
}
bool session_live(struct session *s) {
    return s && s->bearer && !s->down && matches_board(s) && read_link(s);
}
const char *session_ip(const struct session *s) {return s && s->ip[0]?s->ip:NULL;}
bool session_stop(struct session *s) {
    if(!s || !s->bearer)return !s || !s->uncertain;
    // Only a newly created object is ever stored in s->bearer.
    if(!s->down) {
        g_autoptr(GVariant) state=getprop(s,s->bearer,BEARER,"Connected","b");
        if(!state || g_variant_get_boolean(state)){
            g_autoptr(GVariant) disc=call(s,s->bearer,BEARER,"Disconnect",NULL,"()");
            if(!disc)return false;
        }
        s->down=true;
        s->ip[0]='\0';
    }
    g_autoptr(GVariant) removed=call(s,s->modem,MODEM,"DeleteBearer",
                                    g_variant_new("(o)",s->bearer),"()");
    if(!removed)return false;
    g_clear_pointer(&s->bearer,g_free);
    return true;
}
void session_cancel(struct session *s){
    if(s)atomic_store(&s->cancelled,true);
}
void session_free(struct session *s) {
    if(!s)return;
    if(!session_stop(s))fprintf(stderr,"Owned IMS bearer cleanup incomplete\n");
    if(s->active_card){
        size_t len=strlen(s->active_card);
        for(size_t i=0;i<len;i++)((volatile char *)s->active_card)[i]=0;
        g_free(s->active_card);
    }
    g_clear_object(&s->bus);
    g_free(s->bearer); g_free(s->sim); g_free(s->token); g_free(s->modem); g_free(s->owner); g_free(s);
}
bool session_start(struct session *s,unsigned family,unsigned profile,bool implicit) {
    if(!s || s->bearer || s->uncertain || family>1 || !matches_board(s))return false;
    if(!session_first(s)){
        puts("DCM policy blocked UIM mapping");return false;
    }
    if(s->guarded && (implicit || family!=1 || !profile || profile>=255)){
        puts("DCM policy blocked profile");return false;
    }
    if(implicit && !s->jio){
        puts("DCM policy blocked implicit APN");return false;
    }
    g_autoptr(GVariant) paths=getprop(s,s->modem,MODEM,"Bearers","ao");
    if(!paths)return false;
    GVariantIter it;
    const char *other=NULL;
    g_variant_iter_init(&it,paths);
    while(g_variant_iter_next(&it,"&o",&other)){
        if(!valid_path(other))return false;
        g_autoptr(GVariant) old=getprop(s,other,BEARER,"Properties","a{sv}");
        const char *apn=NULL;
        guint type=0;
        if(!old)return false;
        gint id=-1;
        if(profile && g_variant_lookup(old,"profile-id","i",&id) && id==(gint)profile){
            puts("DCM policy blocked active profile");return false;
        }
        if((g_variant_lookup(old,"apn","&s",&apn) && !g_ascii_strcasecmp(apn,"ims")) ||
           (g_variant_lookup(old,"apn-type","u",&type) && (type&4))){
            puts("DCM policy blocked existing IMS bearer");return false;
        }
    }
    s->dual=false;
    if(profile){
        // A profile overrides inline settings in the B26 QMI backend. Check
        // the requested WDS record, then the actual connected MM profile.
        enum profile_result verdict=check_ims_profile(profile,family);
        if(verdict!=PROFILE_EXACT && verdict!=PROFILE_DUAL){
            const char *why="malformed";
            switch(verdict){
            case PROFILE_UNAVAILABLE:why="unavailable";break;
            case PROFILE_MODEM_ERROR:why="modem error";break;
            case PROFILE_NAME:why="APN mismatch";break;
            case PROFILE_DISABLED:why="disabled";break;
            case PROFILE_TYPE:why="type mismatch";break;
            case PROFILE_FAMILY:why="family mismatch";break;
            default:break;
            }
            printf("DCM profile check %s\n",why);
            puts("DCM policy blocked unverified profile");return false;
        }
        s->dual=verdict==PROFILE_DUAL;
        puts(s->dual?"DCM dual-stack IMS profile verified":"DCM indexed IMS profile verified");
        if(!matches_board(s))return false;
    }
    if(implicit)puts("DCM using B26 Jio IMS APN");
    if(atomic_load(&s->cancelled))return false;
    s->profile=profile;
    GVariantBuilder b;
    g_variant_builder_init(&b,G_VARIANT_TYPE_VARDICT);
    if(profile)g_variant_builder_add(&b,"{sv}","profile-id",g_variant_new_int32((gint)profile));
    g_variant_builder_add(&b,"{sv}","apn",g_variant_new_string("ims"));
    g_variant_builder_add(&b,"{sv}","apn-type",g_variant_new_uint32(4));
    g_variant_builder_add(&b,"{sv}","ip-type",g_variant_new_uint32(1u<<family));
    g_variant_builder_add(&b,"{sv}","multiplex",g_variant_new_uint32(3));
    g_variant_builder_add(&b,"{sv}","allow-roaming",g_variant_new_boolean(FALSE));
    puts(family?"IMS bearer requested IPv6":"IMS bearer requested IPv4");
    g_autoptr(GVariant) made=call(s,s->modem,MODEM,"CreateBearer",g_variant_new("(a{sv})",&b),"(o)");
    // A transport timeout during creation is ambiguous. Never delete an
    // unidentified object or report that unconfirmed cleanup succeeded.
    if(!made){s->uncertain=true;return false;}
    const char *path;
    g_variant_get(made,"(&o)",&path);
    if(!valid_path(path)){s->uncertain=true;return false;}
    g_variant_iter_init(&it,paths);
    while(g_variant_iter_next(&it,"&o",&other))if(!strcmp(other,path))return false;
    s->family=family;
    s->down=false;
    s->bearer=g_strdup(path);
    // Only delete our freshly created object if the owner stopped before Connect.
    if(atomic_load(&s->cancelled)){
        s->down=true;session_stop(s);return false;
    }
    g_autoptr(GVariant) connected=call(s,path,BEARER,"Connect",NULL,"()");
    if(connected && session_live(s))return true;
    if(!connected)fprintf(stderr,"IMS connect not confirmed\n");
    else fprintf(stderr,"IMS data link rejected\n");
    session_stop(s);
    return false;
}
