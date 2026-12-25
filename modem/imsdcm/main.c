// SPDX-License-Identifier: Apache-2.0
// AP-side IMS data service for the verified single Jio LTE route.
// Explicit foreground USB lease or Android userdebug opt-in only.
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "state.h"
#include <errno.h>
#include <limits.h>
#include <linux/qrtr.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdatomic.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/eventfd.h>
#include <time.h>
#include <dirent.h>
#include <unistd.h>
#ifdef __ANDROID__
#include <sys/system_properties.h>
#endif
#ifndef AF_QIPCRTR
#define AF_QIPCRTR 42
#endif
#if __BYTE_ORDER__ != __ORDER_LITTLE_ENDIAN__
#error This program expects a little endian Linux host
#endif

static volatile sig_atomic_t stop_flag;
static bool modem_gone;
#include "control.h"
static int server=-1,done=-1;
static uint32_t local_node;
static struct session *session;
static bool attempted;
static unsigned attempts,requests;
static bool got_address;
static time_t clock_seconds(void){
    struct timespec t={0};
    if(clock_gettime(CLOCK_BOOTTIME,&t))stop_flag=1;
    return t.tv_sec;
}
static struct engine engine;
static pthread_t thread;
static struct {enum job op;unsigned family,profile;bool implicit,ok,running;} task;
static void interrupt_handler(int sig){(void)sig;stop_flag=1;}
static void *worker(void *unused){
    (void)unused;
    task.ok=task.op==OPEN_LINK ? session_start(session,task.family,task.profile,task.implicit) : session_stop(session);
    uint64_t one=1;
    ssize_t n;
    do n=write(done,&one,sizeof(one));while(n<0 && errno==EINTR);
    if(n!=(ssize_t)sizeof(one))stop_flag=1;
    return NULL;
}
static bool submit(enum job op,unsigned family){
    if(task.running || (stop_flag && op==OPEN_LINK))return false;
    if(op==OPEN_LINK){
        if(attempted)return false;
        task.profile=engine.owner.profile_3gpp;
        task.implicit=engine.owner.apn==APN_UNSET;
        attempted=true;
    }
    task.op=op;
    task.family=family;
    task.running=pthread_create(&thread,NULL,worker,NULL)==0;
    return task.running;
}
static void finish_job(void){
    uint64_t count;
    if(!task.running || read(done,&count,sizeof(count))!=(ssize_t)sizeof(count))return;
    pthread_join(thread,NULL);
    task.running=false;
    if(task.op==OPEN_LINK){
        if(!task.ok)puts("IMS bearer unavailable");
        finish_open(&engine,task.ok?session_ip(session):NULL);
        if(engine.state==READY){
            got_address=true;
            publish_state("address_sent");
            puts("IMS address delivered to modem");
        }
    }else {
        finish_stop(&engine,task.ok);
        if(auto_mode){
            attempted=false;
            got_address=false;
            publish_state("waiting");
        }else if(attempted){
            stop_flag=1;
        }
    }
}
static bool transmit(unsigned port,struct packet b) {
    struct sockaddr_qrtr peer={.sq_family=AF_QIPCRTR,.sq_node=3,.sq_port=port};
    return b.len && sendto(server,b.data,b.len,MSG_DONTWAIT,(void *)&peer,sizeof(peer))==(ssize_t)b.len;
}
static int open_service(void){
    int fd=socket(AF_QIPCRTR,SOCK_DGRAM|SOCK_CLOEXEC,0);
    struct sockaddr_qrtr ns={0};
    socklen_t l=sizeof(ns);
    if(fd<0)return -1;
    if(getsockname(fd,(void *)&ns,&l) || l!=sizeof(ns) || ns.sq_family!=AF_QIPCRTR)goto fail;
    local_node=ns.sq_node;
    ns.sq_port=QRTR_PORT_CTRL;
    struct qrtr_ctrl_pkt q={.cmd=QRTR_TYPE_NEW_LOOKUP,.server={.service=DCM_SERVICE}};
    if(sendto(fd,&q,sizeof(q),0,(void *)&ns,l)!=(ssize_t)sizeof(q))goto fail;
    // Refuse a preexisting endpoint or an incomplete lookup.
    struct pollfd f={.fd=fd,.events=POLLIN};
    if(poll(&f,1,2000)<=0)goto fail;
    struct sockaddr_qrtr from={0};
    struct qrtr_ctrl_pkt reply={0};
    if(recvfrom(fd,&reply,sizeof(reply),0,(void *)&from,&l)!=(ssize_t)sizeof(reply) ||
       l!=sizeof(from) || from.sq_family!=AF_QIPCRTR || from.sq_node!=local_node ||
       from.sq_port!=QRTR_PORT_CTRL || reply.cmd!=QRTR_TYPE_NEW_SERVER ||
       reply.server.service!=0)goto fail;
    q.cmd=QRTR_TYPE_DEL_LOOKUP;
    if(sendto(fd,&q,sizeof(q),0,(void *)&ns,l)!=(ssize_t)sizeof(q))goto fail;
    q.cmd=QRTR_TYPE_NEW_SERVER;q.server.instance=1;
    if(sendto(fd,&q,sizeof(q),0,(void *)&ns,l)!=(ssize_t)sizeof(q))goto fail;
    return fd;
fail:
    close(fd);return -1;
}
static void receive_one(void){
    struct sockaddr_qrtr from={0};
    socklen_t l=sizeof(from);
    uint8_t b[1025];
    ssize_t n=recvfrom(server,b,sizeof(b),MSG_DONTWAIT,(void *)&from,&l);
    if(n<=0 || n==(ssize_t)sizeof(b) || l!=sizeof(from) || from.sq_family!=AF_QIPCRTR)return;
    if(from.sq_port==QRTR_PORT_CTRL) {
        if(from.sq_node!=local_node || n!=(ssize_t)sizeof(struct qrtr_ctrl_pkt))return;
        struct qrtr_ctrl_pkt event;
        memcpy(&event,b,sizeof(event));
        if(event.cmd==QRTR_TYPE_DEL_CLIENT && event.client.node==3)peer_gone(&engine,event.client.port);
        // The modem restarts. Auto mode ends this session only and waits for the next one.
        if(event.cmd==QRTR_TYPE_BYE && event.client.node==3){
            modem_gone=true;
            if(!auto_mode)stop_flag=1;
        }
    }else if(from.sq_node==3 && from.sq_port>0 && from.sq_port<QRTR_PORT_CTRL) {
        requests++;
        if(requests<=12 && n>=7 && !b[0] && !b[4] && b[3]!=ACT && b[3]!=DEACT)
            printf("DCM unsupported opcode %02x %s\n",(unsigned)b[3],
                b[3]==0x23?"link address":b[3]==0x2e?"application state":
                b[3]==0x34?"service enable status":"other");
        if(n>=7 && b[0]==0 && b[3]==ACT && b[4]==0){
            attempts++;
            struct request req;
            int why=decode_request(&req,from.sq_port,b,(size_t)n);
            if(attempts<=4)describe_request(&req,why);
            if(why==SUCCESS && !supported_activation(&req)){
                puts("DCM policy blocked route");
                transmit(from.sq_port,answer(&req,0,DENIED));return;
            }
        }
        handle(&engine,from.sq_port,b,(size_t)n);
    }
}
// Keep QMI timeouts off the IMSDCM receive loop. Only the owner thread
// publishes results, and only while the verified link is still live.
static struct {
    pthread_t thread;
    atomic_bool completed;
    bool running;
    time_t started, next, expires;
    enum ims_access result;
} monitor;
static void *sample_access(void *unused){
    (void)unused;
    monitor.result=ims_read_access();
    atomic_store(&monitor.completed,true);
    return NULL;
}
static const char *access_label(enum ims_access access){
    switch(access){
        case IMS_VOICE: return "wwan_voice_available";
        case IMS_REGISTERED: return "wwan_registered";
        case IMS_PENDING: return "wwan_registering";
        case IMS_OFFLINE: return "wwan_unregistered";
        default: return "ims_unknown";
    }
}
static void monitor_access(time_t now){
    if(!android_mode)return;
    if(engine.state!=READY || stop_flag){
        if(monitor.expires)publish_state("stopping");
        monitor.expires=0;
        return;
    }
    if(monitor.expires && now>=monitor.expires){
        publish_state("ims_unknown");
        monitor.expires=0;
    }
    if(monitor.running && atomic_load(&monitor.completed)){
        pthread_join(monitor.thread,NULL);
        monitor.running=false;
        if(now-monitor.started>15){
            publish_state("ims_unknown");
        }else{
            publish_state(access_label(monitor.result));
            monitor.expires=now+150;
        }
        // Once calls work, a look now and then is enough
        monitor.next=now+(monitor.result==IMS_VOICE?60:15);
    }
    if(!monitor.running && now>=monitor.next){
        atomic_store(&monitor.completed,false);
        monitor.started=now;
        monitor.running=pthread_create(&monitor.thread,NULL,sample_access,NULL)==0;
        if(!monitor.running){
            publish_state("ims_unknown");
            monitor.next=now+15;
        }
    }
}
static bool has_ipsec_iface(void){
    DIR *d=opendir("/sys/class/net");
    if(!d)return false;
    bool found=false;
    struct dirent *de;
    while((de=readdir(d))!=NULL){
        if(!strncmp(de->d_name,"ipsec",5) && de->d_name[5]>='0' && de->d_name[5]<='9'){
            found=true;
            break;
        }
    }
    closedir(d);
    return found;
}
static bool vowifi_active(time_t now){
    static bool saw_ipsec=false;
    if(has_ipsec_iface()){
        saw_ipsec=true;
        return true;
    }
    if(saw_ipsec){
        saw_ipsec=false;
#ifdef __ANDROID__
        __system_property_set(HOLD,"0");
#endif
        return false;
    }
#ifdef __ANDROID__
    char value[PROP_VALUE_MAX]={0};
    if(__system_property_get(HOLD,value)>0){
        char *end=NULL;
        long long until=strtoll(value,&end,10);
        if(end && *end=='\0' && until>(long long)now)return true;
    }
#endif
    return false;
}
static int serve(void){
    const time_t idle_limit=clock_seconds()+90;
    time_t next=clock_seconds()+15;
    while(session_permitted(clock_seconds()) && engine.state!=FAULT){
        if(!auto_mode && !attempted && clock_seconds()>=idle_limit){
            puts("IMS activation window expired");break;
        }
        struct pollfd f[]={{.fd=server,.events=POLLIN},{.fd=done,.events=POLLIN},
                           {.fd=android_mode?-1:STDIN_FILENO,.events=POLLIN}};
        // Every question wakes the modem, and every round the processor
        int n=poll(f,3,auto_mode?2000:1000);
        if(n<0 && errno==EINTR)continue;
        if(n<0 || ((f[0].revents|f[1].revents)&(POLLERR|POLLHUP|POLLNVAL)))break;
        if(f[2].revents&(POLLERR|POLLHUP|POLLNVAL))break;
        if(f[2].revents&POLLIN){
            char b[64];
            ssize_t length=read(STDIN_FILENO,b,sizeof(b));
            if(!pulse(b,length,clock_seconds()))break;
        }
        if(!session_permitted(clock_seconds()))break;
        if(f[0].revents&POLLIN)receive_one();
        if(stop_flag || modem_gone || (auto_mode && vowifi_active(clock_seconds())))break;
        if(engine.state==CANCELLING)session_cancel(session);
        if(f[1].revents&POLLIN)finish_job();
        if(!task.running && clock_seconds()>=next){
            next=clock_seconds()+(engine.state==READY?60:15);
            if(engine.state==READY && !session_live(session)){
                puts("IMS link or home SIM changed");break;
            }
        }
        monitor_access(clock_seconds());
    }
    printf("DCM packets %u activation requests %u address delivered %s\n",
           requests,attempts,got_address?"yes":"no");
    return got_address && engine.state!=FAULT?0:1;
}
int main(int argc,char **argv){
    if(argc==2 && !strcmp(argv[1],"--offline")){
        puts("RMX3371 IMSDCM loaded. No modem access.");return 0;
    }
    bool check=argc==3 && !strcmp(argv[1],"--check-modem");
    bool hold=argc==4 && !strcmp(argv[1],"--hold");
    auto_mode=argc==2 && !strcmp(argv[1],"--auto");
    android_mode=auto_mode || (argc==2 && !strcmp(argv[1],"--android"));
#ifdef __ANDROID__
    char device[PROP_VALUE_MAX];
    if(__system_property_get("ro.product.device",device)<=0 || strcmp(device,"rmx3371_mainline"))return 2;
    if(argc==2 && !strcmp(argv[1],"--status"))return ims_status();
    // Both init actions run in the vendor domain. The shell never sets
    // vendor properties. The stop flag cancels the current session only.
    if(argc==2 && !strcmp(argv[1],"--end"))
        return getppid()==1 && !__system_property_set(STOP,"1")?0:2;
    if(android_mode){
        if(getppid()!=1 || __system_property_set(STOP,"0"))return 2;
        publish_state("checking");
    }
#else
    return 2;
#endif
    if(!android_mode){
        if(!(check || hold) || !argv[2][0] || strlen(argv[2])>6 ||
           strspn(argv[2],"0123456789")!=strlen(argv[2]))return 2;
        if(hold){
            if(strlen(argv[3])!=64)return 2;
            snprintf(request_key,sizeof(request_key),"%s.%s",argv[2],argv[3]);
            if(!valid_key(request_key))return 2;
        }
    }
    setvbuf(stdout,NULL,_IOLBF,0);
    signal(SIGTERM,interrupt_handler);signal(SIGINT,interrupt_handler);
    signal(SIGHUP,interrupt_handler);signal(SIGPIPE,SIG_IGN);
auto_retry:
    if(auto_mode && session_permitted(clock_seconds()) && vowifi_active(clock_seconds())){
        publish_state("waiting_vowifi");
        sleep(1);
        goto auto_retry;
    }
    attempted=false;got_address=false;attempts=0;requests=0;modem_gone=false;
    memset(&engine,0,sizeof(engine));
    memset(&task,0,sizeof(task));
    session=session_new(android_mode?UINT_MAX:(unsigned)strtoul(argv[2],NULL,10));
    if(!session){
        if(auto_mode && session_permitted(clock_seconds())){
            publish_state("waiting_modem");
            sleep(5);
            goto auto_retry;
        }
        goto reject;
    }
    if(hold && strcmp(session_token(session),strchr(request_key,'.')+1)){
        puts("MM check failed (modem or SIM changed after consent)");goto reject;
    }
    if(stop_flag || !session_eligible(session)){
        if(auto_mode && session_permitted(clock_seconds())){
            session_free(session);session=NULL;
            publish_state("waiting_lte");
            sleep(5);
            goto auto_retry;
        }
        puts("DCM policy blocked Jio LTE or UIM mapping");goto reject;
    }
    if(check && !stop_flag){
        printf("MM token %s\n",session_token(session));
        session_free(session);
        puts("Native modem check passed");
        return 0;
    }
    if(stop_flag || !ims_can_start()){
        if(auto_mode && session_permitted(clock_seconds())){
            session_free(session);session=NULL;
            publish_state("waiting_ims");
            sleep(5);
            goto auto_retry;
        }
        puts("IMS status unavailable or unsuitable");goto reject;
    }
    if(!session_guard(session)){
        if(auto_mode && session_permitted(clock_seconds())){
            session_free(session);session=NULL;
            publish_state("waiting_lte");
            sleep(5);
            goto auto_retry;
        }
        goto reject;
    }
    if(!android_mode){
        puts("IMS waiting for controller");
        struct pollfd fd={.fd=STDIN_FILENO,.events=POLLIN};
        char byte;
        if(poll(&fd,1,15000)!=1 || fd.revents!=POLLIN ||
           read(STDIN_FILENO,&byte,1)!=1 || byte!='+')goto reject;
        lease_end=clock_seconds()+50;
    }
    if(!session_permitted(clock_seconds()))goto reject;
    done=eventfd(0,EFD_CLOEXEC|EFD_NONBLOCK);
    if(done>=0)server=open_service();
    int rc=1;
    if(server>=0){
        publish_state("waiting");
        puts("IMSDCM active");
        rc=serve();
        session_cancel(session);
        publish_state("stopping");
        close(server);
        if(task.running)pthread_join(thread,NULL);
    }else fputs("IMSDCM unavailable or already present\n",stderr);
    if(done>=0)close(done);
    bool cleaned=session_stop(session);
    if(!cleaned)cleaned=session_stop(session);
    if(!cleaned){puts("IMS cleanup unconfirmed");rc=1;}
    else if(attempted)puts("IMS bearer cleanup complete");
    if(monitor.running)pthread_join(monitor.thread,NULL);
    session_free(session);session=NULL;
    if(auto_mode && session_permitted(clock_seconds())){
        publish_state(!cleaned?"uncertain":"restarting");
        sleep(5);
        goto auto_retry;
    }
    publish_state(!cleaned?"uncertain":!attempted?"idle":"closed");
    return rc;
reject:
    session_free(session);
    publish_state("declined");
    puts("Native modem check stopped before service startup");
    return 3;
}
