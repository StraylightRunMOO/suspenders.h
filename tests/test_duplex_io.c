/* Full duplex readiness and scoped operation deadlines. Standalone test
 * with pinned memento; no external sockets. Run also with FORCE_POLL. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#define MEMENTO_IMPLEMENTATION
#include "memento.h"
#define SUSPENDERS_IMPLEMENTATION
#include "suspenders.h"
#include <sys/socket.h>
#include <fcntl.h>
#include <unistd.h>
#include <stdio.h>
#include <stdlib.h>

static void check(bool ok, const char *what) {
    if (!ok) { fprintf(stderr, "FAIL: %s\n", what); exit(1); }
}
static suspenders_hose_t hose, peer;
static suspenders_chan_t *reader_done, *writer_done;
static char payload[65536];
static int reader_ok, writer_ok;
static void reader(void *arg) {
    (void)arg;
    char value = 0;
    check(suspenders_hose_read_dl(&hose,&value,1,suspenders_now_ns()+UINT64_C(2000000000))==1 &&
          value=='R', "reader not awakened");
    reader_ok = 1;
    uint8_t v = 1;
    check(suspenders_chan_try_send(reader_done,&v)==SUSPENDERS_OK,"reader signal");
}
static void writer(void *arg) {
    (void)arg;
    check(suspenders_hose_write_dl(&hose,payload,sizeof(payload),
          suspenders_now_ns()+UINT64_C(2000000000))==(ssize_t)sizeof(payload),"writer lost after read");
    writer_ok = 1;
    uint8_t v = 1;
    check(suspenders_chan_try_send(writer_done,&v)==SUSPENDERS_OK,"writer signal");
}
static void peer_main(void *arg) {
    (void)arg;
    /* Neither owner can complete until peer sends input / drains output. */
    check(suspenders_sleep_ns(UINT64_C(10000000))==SUSPENDERS_OK,"park owners");
    check(suspenders_hose_write(&peer,"R",1)==1,"peer write");
    uint8_t v;
    check(suspenders_chan_recv_dl(reader_done,&v,suspenders_now_ns()+UINT64_C(2000000000))
          ==SUSPENDERS_OK,"reader completion");
    char buf[4096]; size_t off=0;
    while (off<sizeof(payload)) {
        ssize_t n=suspenders_hose_read_dl(&peer,buf,sizeof buf,
                  suspenders_now_ns()+UINT64_C(2000000000));
        check(n>0 && (size_t)n<=sizeof(payload)-off,"peer read");
        check(memcmp(buf,payload+off,(size_t)n)==0,"peer payload");
        off+=(size_t)n;
    }
    check(suspenders_chan_recv_dl(writer_done,&v,suspenders_now_ns()+UINT64_C(2000000000))
          ==SUSPENDERS_OK,"writer completion");
}
static uint64_t deadline_a, deadline_b;
static suspenders_chan_t *entered_a,*entered_b,*leave_a;
static ssize_t probe_read(suspenders_hose_t *h,void *dest,size_t len) {
    (void)dest;(void)len;
    uint8_t v=1;
    if(h==&hose) {
        check(s_io_deadline_ns==deadline_a,"A entry deadline");
        check(suspenders_chan_try_send(entered_a,&v)==SUSPENDERS_OK,"A signal");
        check(suspenders_chan_recv(entered_b,&v)==SUSPENDERS_OK,"B entered");
        check(s_io_deadline_ns==deadline_a,"A deadline leaked from B");
        check(suspenders_chan_try_send(leave_a,&v)==SUSPENDERS_OK,"leave A");
    } else {
        check(s_io_deadline_ns==deadline_b,"B entry deadline");
        check(suspenders_chan_try_send(entered_b,&v)==SUSPENDERS_OK,"B signal");
        check(suspenders_chan_recv(leave_a,&v)==SUSPENDERS_OK,"A left");
        check(s_io_deadline_ns==deadline_b,"B deadline cleared by A");
    }
    return 0;
}
static const suspenders_transport_ops_t probe={.scheme="probe://",.read=probe_read};
static void probe_a(void *arg){
    (void)arg; char v;
    check(suspenders_hose_read_dl(&hose,&v,1,deadline_a)==0,"A read");
    check(s_io_deadline_ns==0,"A restore");
}
static void probe_b(void *arg){
    (void)arg; char v;uint8_t b;
    check(suspenders_chan_recv(entered_a,&b)==SUSPENDERS_OK,"A entered");
    check(suspenders_hose_read_dl(&peer,&v,1,deadline_b)==0,"B read");
    check(s_io_deadline_ns==0,"B restore");
}
int main(void) {
    check(suspenders_init(0,256)==SUSPENDERS_OK,"init");
    int fd[2]; check(socketpair(AF_UNIX,SOCK_STREAM,0,fd)==0,"socketpair");
    int sz=4096;
    check(setsockopt(fd[0],SOL_SOCKET,SO_SNDBUF,&sz,sizeof sz)==0,"send buffer");
    for(int i=0;i<2;i++)check(fcntl(fd[i],F_SETFL,O_NONBLOCK)==0,"nonblocking");
    for(size_t i=0;i<sizeof payload;i++)payload[i]=(char)(i*17u);
    suspenders_hose_init(&hose,NULL);suspenders_hose_init(&peer,NULL);
    hose.fd=fd[0];peer.fd=fd[1];
    hose.roles=peer.roles=SUSPENDERS_HOSE_ROLE_READER|SUSPENDERS_HOSE_ROLE_WRITER;
    hose.transport=peer.transport=suspenders_transport_find("tcp://");
    reader_done=suspenders_chan_create(1,1);writer_done=suspenders_chan_create(1,1);
    check(reader_done&&writer_done,"channels");
    check(suspenders_spawn(reader,NULL,SUSPENDERS_QOS_NORMAL)!=NULL,"reader spawn");
    check(suspenders_spawn(writer,NULL,SUSPENDERS_QOS_NORMAL)!=NULL,"writer spawn");
    check(suspenders_spawn(peer_main,NULL,SUSPENDERS_QOS_NORMAL)!=NULL,"peer spawn");
    suspenders_run();
    check(reader_ok&&writer_ok,"duplex completion");
    suspenders_chan_destroy(reader_done);suspenders_chan_destroy(writer_done);
    suspenders_hose_close(&hose);suspenders_hose_close(&peer);

    entered_a=suspenders_chan_create(1,1);entered_b=suspenders_chan_create(1,1);
    leave_a=suspenders_chan_create(1,1);
    check(entered_a&&entered_b&&leave_a,"probe channels");
    hose.transport=peer.transport=&probe;
    deadline_a=suspenders_now_ns()+UINT64_C(1000000000);
    deadline_b=deadline_a+UINT64_C(1000000000);
    check(suspenders_spawn(probe_a,NULL,SUSPENDERS_QOS_NORMAL)!=NULL,"probe A");
    check(suspenders_spawn(probe_b,NULL,SUSPENDERS_QOS_NORMAL)!=NULL,"probe B");
    suspenders_run();
    suspenders_chan_destroy(entered_a);suspenders_chan_destroy(entered_b);
    suspenders_chan_destroy(leave_a);
    suspenders_shutdown();
    puts("same-fd duplex waits and coroutine-local hose deadlines OK");
    return 0;
}
