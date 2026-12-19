/*
    Tests for pxprpc runtime bridge.

    The main uv loop runs in its own thread (created by pxprpc_rtbridge_init_and_run),
    all pipe/rpc callbacks are executed in that thread, while this file calls the
    blocking pxprpc_rtbridge_* API from the main thread.
*/

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <uv.h>

#include <pxprpc.h>
#include <pxprpc_pipe.h>
#include <pxprpc_rtbridge.h>

static int failures=0;

#define CHECK(cond,msg) do{ \
    if(!(cond)){ \
        printf("  FAIL: %s   (%s:%d)\n",msg,__FILE__,__LINE__); \
        failures++; \
    } \
}while(0)

static void test_begin(const char *name){
    printf("[test] %s\n",name);
    fflush(stdout);
}

/* ---------------- helpers to run function on a uv thread ---------------- */

struct _sync_run{
    void (*fn)(void *);
    void *p;
    uv_sem_t sem;
};

static void _sync_run_exec(void *p){
    struct _sync_run *r=(struct _sync_run *)p;
    r->fn(r->p);
    uv_sem_post(&r->sem);
}

static void run_on_uvthread(void *uvthread,void (*fn)(void *),void *p){
    struct _sync_run r;
    r.fn=fn;
    r.p=p;
    uv_sem_init(&r.sem,0);
    pxprpc_rtbridge_post_executable(uvthread,_sync_run_exec,&r);
    uv_sem_wait(&r.sem);
    uv_sem_destroy(&r.sem);
}

static void run_on_main(void (*fn)(void *),void *p){
    struct pxprpc_rtbridge_state state;
    pxprpc_rtbridge_get_current_state(&state);
    run_on_uvthread(state.uvthread,fn,p);
}

static void unserve(void *p){
    pxprpc_pipe_serve((const char *)p,NULL,NULL);
}

/* ---------------- post_executable ---------------- */

static uv_thread_t recordedTid;
static int recorded=0;

static void record_thread(void *p){
    (void)p;
    recordedTid=uv_thread_self();
    recorded=1;
}

static void test_post_executable(void){
    struct pxprpc_rtbridge_state state;
    test_begin("post_executable run in main uv thread");
    recorded=0;
    run_on_main(record_thread,NULL);
    pxprpc_rtbridge_get_current_state(&state);
    CHECK(recorded,"posted function not executed");
    CHECK(state.uv_tid!=NULL,"main thread id is NULL");
    if(state.uv_tid!=NULL){
        CHECK(uv_thread_equal(&recordedTid,(const uv_thread_t *)state.uv_tid),
            "posted function did not run in main uv thread");
    }
}

/* ---------------- echo pipe server ---------------- */

#define ECHO_NAME "pxprpc_rtbridge_test/echo"

struct _echo_conn{
    struct pxprpc_abstract_io *io;
    struct pxprpc_bytes recv;
    struct pxprpc_buffer_part sendPart;
    int recvPending;
    int sendPending;
    int closing;
};

static int echoFreed=0;

static void _echo_free_if_done(struct _echo_conn *c){
    if(c->closing && !c->recvPending && !c->sendPending){
        if(c->recv.base!=NULL){
            free(c->recv.base);
            c->recv.base=NULL;
        }
        free(c);
        echoFreed++;
    }
}

static void echo_recv_done(void *p);

static void _echo_receive_next(struct _echo_conn *c){
    c->recv.base=NULL;
    c->recv.length=0;
    c->recvPending=1;
    c->io->receive(c->io,&c->recv,echo_recv_done,c);
}

static void echo_send_done(void *p){
    struct _echo_conn *c=(struct _echo_conn *)p;
    c->sendPending=0;
    if(c->recv.base!=NULL){
        free(c->recv.base);
        c->recv.base=NULL;
    }
    if(c->io->send_error!=NULL){
        c->closing=1;
        c->io->close(c->io);
        _echo_free_if_done(c);
        return;
    }
    _echo_receive_next(c);
}

static void echo_recv_done(void *p){
    struct _echo_conn *c=(struct _echo_conn *)p;
    c->recvPending=0;
    if(c->io->receive_error!=NULL){
        c->closing=1;
        if(c->recv.base!=NULL){
            free(c->recv.base);
            c->recv.base=NULL;
        }
        c->io->close(c->io);
        _echo_free_if_done(c);
        return;
    }
    c->sendPart.bytes=c->recv;
    c->sendPart.next_part=NULL;
    c->sendPending=1;
    c->io->send(c->io,&c->sendPart,echo_send_done,c);
}

static void echo_on_connect(struct pxprpc_abstract_io *io,void *p){
    struct _echo_conn *c=(struct _echo_conn *)calloc(1,sizeof(struct _echo_conn));
    (void)p;
    c->io=io;
    _echo_receive_next(c);
}

static void serve_echo(void *p){
    (void)p;
    pxprpc_pipe_serve(ECHO_NAME,echo_on_connect,NULL);
}

/* ---------------- test: wrap thread safe io ---------------- */

struct _wrap_ctx{
    struct pxprpc_abstract_io *io;
    uv_sem_t sem;
    const char *err;
    struct pxprpc_bytes recv;
};

static void wrap_post_executable(void *p,void (*executable)(void *p2),void *p2){
    (void)p;
    executable(p2);
}

static void wrap_send_done(void *p){
    struct _wrap_ctx *c=(struct _wrap_ctx *)p;
    c->err=c->io->send_error;
    uv_sem_post(&c->sem);
}

static void wrap_recv_done(void *p){
    struct _wrap_ctx *c=(struct _wrap_ctx *)p;
    c->err=c->io->receive_error;
    uv_sem_post(&c->sem);
}

static void test_wrap_thread(void){
    struct _wrap_ctx c;
    struct pxprpc_buffer_part part;
    struct pxprpc_abstract_io *raw;
    struct pxprpc_abstract_io *wrapped;
    const char payload[]="hello pxprpc rtbridge wrap_thread";

    test_begin("wrap_thread send/receive/close");
    echoFreed=0;
    run_on_main(serve_echo,NULL);
    raw=pxprpc_rtbridge_pipe_connect(ECHO_NAME);
    CHECK(raw!=NULL,"pipe connect failed");
    if(raw==NULL)return;
    wrapped=pxprpc_rtbridge_wrap_thread(raw,wrap_post_executable,NULL);
    CHECK(wrapped!=NULL,"wrap_thread failed");
    if(wrapped==NULL)return;

    c.io=wrapped;
    c.err=NULL;
    c.recv.base=NULL;
    c.recv.length=0;
    uv_sem_init(&c.sem,0);

    part.bytes.base=(void *)payload;
    part.bytes.length=(uint32_t)strlen(payload);
    part.next_part=NULL;
    wrapped->send(wrapped,&part,wrap_send_done,&c);
    uv_sem_wait(&c.sem);
    CHECK(c.err==NULL,c.err==NULL?"":c.err);

    c.err=NULL;
    wrapped->receive(wrapped,&c.recv,wrap_recv_done,&c);
    uv_sem_wait(&c.sem);
    CHECK(c.err==NULL,c.err==NULL?"":c.err);
    CHECK(c.recv.length==strlen(payload),"wrapped receive size mismatch");
    if(c.err==NULL&&c.recv.length==strlen(payload)){
        CHECK(memcmp(c.recv.base,payload,strlen(payload))==0,"wrapped receive content mismatch");
    }
    if(c.recv.base!=NULL)wrapped->buf_free(c.recv.base);

    wrapped->close(wrapped);
    CHECK(echoFreed==1,"echo connection not released after wrapped close");
    uv_sem_destroy(&c.sem);
    run_on_main(unserve,(void *)ECHO_NAME);
}

/* ---------------- test: block send/receive large data ---------------- */

#define PART1_SIZE 100000
#define PART2_SIZE 300000

static void test_block_roundtrip(void){
    test_begin("blocking send/receive round trip with large multi-part data");
    struct pxprpc_abstract_io *io;
    uint8_t *part1=(uint8_t *)malloc(PART1_SIZE);
    uint8_t *part2=(uint8_t *)malloc(PART2_SIZE);
    struct pxprpc_buffer_part sendBuf1;
    struct pxprpc_buffer_part sendBuf2;
    struct pxprpc_bytes recvBuf;
    const char *err;

    for(int i=0;i<PART1_SIZE;i++)part1[i]=(uint8_t)(i*7+1);
    for(int i=0;i<PART2_SIZE;i++)part2[i]=(uint8_t)(i*13+3);

    echoFreed=0;
    run_on_main(serve_echo,NULL);
    io=pxprpc_rtbridge_pipe_connect(ECHO_NAME);
    CHECK(io!=NULL,"pipe connect failed");
    if(io==NULL)return;

    sendBuf1.bytes.base=part1;
    sendBuf1.bytes.length=PART1_SIZE;
    sendBuf1.next_part=&sendBuf2;
    sendBuf2.bytes.base=part2;
    sendBuf2.bytes.length=PART2_SIZE;
    sendBuf2.next_part=NULL;
    err=pxprpc_rtbridge_bsend(io,&sendBuf1);
    CHECK(err==NULL,err==NULL?"":err);

    recvBuf.base=NULL;
    recvBuf.length=0;
    err=pxprpc_rtbridge_brecv(io,&recvBuf);
    CHECK(err==NULL,err==NULL?"":err);
    CHECK(recvBuf.length==PART1_SIZE+PART2_SIZE,"received size mismatch");
    if(err==NULL&&recvBuf.length==PART1_SIZE+PART2_SIZE){
        CHECK(memcmp(recvBuf.base,part1,PART1_SIZE)==0,"first part content mismatch");
        CHECK(memcmp((uint8_t *)recvBuf.base+PART1_SIZE,part2,PART2_SIZE)==0,"second part content mismatch");
    }
    if(recvBuf.base!=NULL)io->buf_free(recvBuf.base);

    pxprpc_rtbridge_io_close(io);
    CHECK(echoFreed==1,"echo connection not released after close");
    run_on_main(unserve,(void *)ECHO_NAME);

    free(part1);
    free(part2);
}

/* ---------------- test: receive pump queue and multi packet send ---------------- */

static void test_recv_pump_and_multi_send(void){
    struct pxprpc_abstract_io *io;
    struct pxprpc_buffer_part part;
    struct pxprpc_bytes recvBuf;
    const char *err;
    const char *first="first-frame";
    const char *msgs[3]={"batch-0","batch-one","batch-0002"};
    struct pxprpc_buffer_part parts[3];
    struct pxprpc_buffer_part *packets[3];
    const int burst=8;
    char msg[32];

    test_begin("receive pump queue and bsend_multi");
    echoFreed=0;
    run_on_main(serve_echo,NULL);
    io=pxprpc_rtbridge_pipe_connect(ECHO_NAME);
    CHECK(io!=NULL,"pipe connect failed");
    if(io==NULL)return;

    /*First blocking receive attaches the pump; the pump stays pending afterwards.*/
    part.bytes.base=(void *)first;
    part.bytes.length=(uint32_t)strlen(first);
    part.next_part=NULL;
    err=pxprpc_rtbridge_bsend(io,&part);
    CHECK(err==NULL,err==NULL?"":err);
    recvBuf.base=NULL;
    recvBuf.length=0;
    err=pxprpc_rtbridge_brecv(io,&recvBuf);
    CHECK(err==NULL,err==NULL?"":err);
    CHECK(recvBuf.length==strlen(first),"pump first frame length mismatch");
    if(err==NULL&&recvBuf.length==strlen(first)){
        CHECK(memcmp(recvBuf.base,first,recvBuf.length)==0,"pump first frame content mismatch");
    }
    if(recvBuf.base!=NULL)io->buf_free(recvBuf.base);

    /*Send three packets in one blocking call.*/
    for(int i=0;i<3;i++){
        parts[i].bytes.base=(void *)msgs[i];
        parts[i].bytes.length=(uint32_t)strlen(msgs[i]);
        parts[i].next_part=NULL;
        packets[i]=&parts[i];
    }
    err=pxprpc_rtbridge_bsend_multi(io,packets,3);
    CHECK(err==NULL,err==NULL?"":err);
    for(int i=0;i<3;i++){
        recvBuf.base=NULL;
        recvBuf.length=0;
        err=pxprpc_rtbridge_brecv(io,&recvBuf);
        CHECK(err==NULL,err==NULL?"":err);
        CHECK(recvBuf.length==strlen(msgs[i]),"multi send frame length mismatch");
        if(err==NULL&&recvBuf.length==strlen(msgs[i])){
            CHECK(memcmp(recvBuf.base,msgs[i],recvBuf.length)==0,"multi send frame content mismatch");
        }
        if(recvBuf.base!=NULL)io->buf_free(recvBuf.base);
    }

    /*Burst sends should be queued by the pump while brecv is not called.*/
    for(int i=0;i<burst;i++){
        snprintf(msg,sizeof(msg),"burst-%d",i);
        part.bytes.base=msg;
        part.bytes.length=(uint32_t)strlen(msg);
        part.next_part=NULL;
        err=pxprpc_rtbridge_bsend(io,&part);
        CHECK(err==NULL,err==NULL?"":err);
    }
    for(int i=0;i<burst;i++){
        snprintf(msg,sizeof(msg),"burst-%d",i);
        recvBuf.base=NULL;
        recvBuf.length=0;
        err=pxprpc_rtbridge_brecv(io,&recvBuf);
        CHECK(err==NULL,err==NULL?"":err);
        CHECK(recvBuf.length==strlen(msg),"burst frame length mismatch");
        if(err==NULL&&recvBuf.length==strlen(msg)){
            CHECK(memcmp(recvBuf.base,msg,recvBuf.length)==0,"burst frame content mismatch");
        }
        if(recvBuf.base!=NULL)io->buf_free(recvBuf.base);
    }

    pxprpc_rtbridge_io_close(io);
    CHECK(echoFreed==1,"echo connection not released after pump close");
    run_on_main(unserve,(void *)ECHO_NAME);
}

/* ---------------- test: close idempotent / close peer later ---------------- */

#define LAZY_NAME "pxprpc_rtbridge_test/lazy"

static struct pxprpc_abstract_io *lazyServerIo=NULL;

static void lazy_on_connect(struct pxprpc_abstract_io *io,void *p){
    (void)p;
    lazyServerIo=io;
}

static void serve_lazy(void *p){
    (void)p;
    pxprpc_pipe_serve(LAZY_NAME,lazy_on_connect,NULL);
}

static void close_server_io(void *p){
    struct pxprpc_abstract_io *io=(struct pxprpc_abstract_io *)p;
    io->close(io);
}

static void test_close_idempotent(void){
    struct pxprpc_abstract_io *io;
    struct pxprpc_bytes recvBuf;
    const char *err;

    test_begin("close twice and peer close later (connection release)");
    lazyServerIo=NULL;
    run_on_main(serve_lazy,NULL);
    io=pxprpc_rtbridge_pipe_connect(LAZY_NAME);
    CHECK(io!=NULL,"pipe connect failed");
    CHECK(lazyServerIo!=NULL,"server side on_connect not called");
    if(io==NULL)return;

    /*First close: server side is still open, so the connection must stay valid.*/
    pxprpc_rtbridge_io_close(io);
    /*Second close must be safe (no double free).*/
    pxprpc_rtbridge_io_close(io);

    recvBuf.base=NULL;
    recvBuf.length=0;
    err=pxprpc_rtbridge_brecv(io,&recvBuf);
    CHECK(err==pxprpc_pipe_error_connection_closed,"receive after close should report connection closed");

    err=pxprpc_rtbridge_bsend(io,NULL);
    CHECK(err!=NULL,"send after close should fail");

    /*Close peer side, the connection memory should be released now (checked by ASAN/LSAN).*/
    run_on_main(close_server_io,lazyServerIo);
    run_on_main(unserve,(void *)LAZY_NAME);
}

/* ---------------- test: RPC over runtime bridge pipe ---------------- */

#define RPC_NAME "pxprpc_rtbridge_test/rpc"
#define RPC_SHORT_NAME "pxprpc_rtbridge_test/rpc_short"
#define BIG_RESULT_SIZE 262144

static uint8_t bigResult[BIG_RESULT_SIZE];
static pxprpc_callable bigCallable;
static pxprpc_funcmap rpcFuncmap;

static struct {
    pxprpc_server_context ctx;
    int closed;
} rpcServer={NULL,0};

static pxprpc_callable *rpc_funcmap_get(pxprpc_funcmap *self,char *funcname,int namelen){
    (void)self;
    if(namelen==(int)strlen("test.big")&&memcmp(funcname,"test.big",namelen)==0){
        return &bigCallable;
    }
    return NULL;
}

static void big_call(pxprpc_callable *self,pxprpc_request *r){
    (void)self;
    r->result.bytes.base=bigResult;
    r->result.bytes.length=BIG_RESULT_SIZE;
    r->next_step(r);
}

static void rpc_on_closed(void *p){
    (void)p;
    pxprpc_server_delete(&rpcServer.ctx);
    rpcServer.closed=1;
}

static void rpc_on_connect(struct pxprpc_abstract_io *io,void *p){
    (void)p;
    rpcServer.closed=0;
    pxprpc_server_new(&rpcServer.ctx,io);
    struct pxprpc_server_context_exports *exp=pxprpc_server_get_exports(rpcServer.ctx);
    exp->funcmap=&rpcFuncmap;
    exp->on_closed=rpc_on_closed;
    exp->cb_data=&rpcServer;
    pxprpc_server_start(rpcServer.ctx);
}

static void serve_rpc(void *p){
    (void)p;
    pxprpc_pipe_serve(RPC_NAME,rpc_on_connect,NULL);
}

/*Short packet server, used to check malformed packet handling.*/
static pxprpc_server_context shortServerCtx=NULL;

static void short_on_closed(void *p){
    (void)p;
    pxprpc_server_delete(&shortServerCtx);
}

static void short_on_connect(struct pxprpc_abstract_io *io,void *p){
    (void)p;
    pxprpc_server_new(&shortServerCtx,io);
    struct pxprpc_server_context_exports *exp=pxprpc_server_get_exports(shortServerCtx);
    exp->on_closed=short_on_closed;
    exp->cb_data=NULL;
    pxprpc_server_start(shortServerCtx);
}

static void serve_short(void *p){
    (void)p;
    pxprpc_pipe_serve(RPC_SHORT_NAME,short_on_connect,NULL);
}

struct _rpc_hdr{
    uint32_t session;
    int32_t callableIndex;
};

static int rpc_send(struct pxprpc_abstract_io *io,struct _rpc_hdr *hdr,void *param,int paramLen,struct pxprpc_bytes *resp){
    struct pxprpc_buffer_part parts[2];
    const char *err;
    parts[0].bytes.base=hdr;
    parts[0].bytes.length=sizeof(struct _rpc_hdr);
    parts[0].next_part=NULL;
    if(paramLen>0){
        parts[0].next_part=&parts[1];
        parts[1].bytes.base=param;
        parts[1].bytes.length=paramLen;
        parts[1].next_part=NULL;
    }
    err=pxprpc_rtbridge_bsend(io,parts);
    if(err!=NULL)return -1;
    resp->base=NULL;
    resp->length=0;
    err=pxprpc_rtbridge_brecv(io,resp);
    if(err!=NULL)return -1;
    return 0;
}

static void test_rpc(void){
    struct pxprpc_abstract_io *io;
    struct _rpc_hdr hdr;
    struct pxprpc_bytes resp;
    const char *name="test.big";
    int32_t funcIndex=-1;

    test_begin("RPC get_info/get_func/call/free_ref/invalid index/close over pipe");
    for(int i=0;i<BIG_RESULT_SIZE;i++)bigResult[i]=(uint8_t)(i*31+5);
    bigCallable.user_data=NULL;
    bigCallable.call=big_call;
    rpcFuncmap.get=rpc_funcmap_get;
    rpcFuncmap.p=NULL;

    run_on_main(serve_rpc,NULL);
    io=pxprpc_rtbridge_pipe_connect(RPC_NAME);
    CHECK(io!=NULL,"pipe connect failed");
    if(io==NULL)return;

    /*getInfo*/
    hdr.session=1;
    hdr.callableIndex=-4;
    if(rpc_send(io,&hdr,NULL,0,&resp)==0){
        CHECK(resp.length>4,"getInfo result too short");
        CHECK(*(uint32_t *)resp.base==1,"getInfo session mismatch");
        if(resp.length>=8){
            CHECK(memcmp((uint8_t *)resp.base+4,"serv",4)==0,"getInfo content mismatch");
        }
        io->buf_free(resp.base);
    }else{
        CHECK(0,"getInfo request failed");
    }

    /*getFunc*/
    hdr.session=2;
    hdr.callableIndex=-1;
    if(rpc_send(io,&hdr,(void *)name,(int)strlen(name),&resp)==0){
        CHECK(resp.length>=8,"getFunc result too short");
        CHECK(*(uint32_t *)resp.base==2,"getFunc session mismatch");
        if(resp.length>=8){
            funcIndex=*(int32_t *)((uint8_t *)resp.base+4);
            CHECK(funcIndex>=0,"getFunc returned invalid index");
        }
        io->buf_free(resp.base);
    }else{
        CHECK(0,"getFunc request failed");
    }

    /*call the big result function*/
    if(funcIndex>=0){
        hdr.session=3;
        hdr.callableIndex=funcIndex;
        if(rpc_send(io,&hdr,NULL,0,&resp)==0){
            CHECK(resp.length==4+BIG_RESULT_SIZE,"big result size mismatch");
            if(resp.length==4+BIG_RESULT_SIZE){
                CHECK(*(uint32_t *)resp.base==3,"big result session mismatch");
                CHECK(memcmp((uint8_t *)resp.base+4,bigResult,BIG_RESULT_SIZE)==0,"big result content mismatch");
            }
            io->buf_free(resp.base);
        }else{
            CHECK(0,"big call failed");
        }
    }

    /*freeRef*/
    if(funcIndex>=0){
        hdr.session=4;
        hdr.callableIndex=-2;
        if(rpc_send(io,&hdr,&funcIndex,sizeof(funcIndex),&resp)==0){
            CHECK(*(uint32_t *)resp.base==4,"freeRef session mismatch");
            io->buf_free(resp.base);
        }else{
            CHECK(0,"freeRef failed");
        }
    }

    /*invalid callable index should be rejected, not crash*/
    hdr.session=5;
    hdr.callableIndex=12345;
    if(rpc_send(io,&hdr,NULL,0,&resp)==0){
        CHECK(resp.length==4,"rejected call should have empty result");
        CHECK((*(uint32_t *)resp.base&0x80000000u)!=0,"rejected call should set session flag");
        io->buf_free(resp.base);
    }else{
        CHECK(0,"invalid callable request failed");
    }

    /*close request (-3), server should close the connection*/
    hdr.session=6;
    hdr.callableIndex=-3;
    {
        struct pxprpc_buffer_part part;
        part.bytes.base=&hdr;
        part.bytes.length=sizeof(hdr);
        part.next_part=NULL;
        pxprpc_rtbridge_bsend(io,&part);
    }
    {
        struct pxprpc_bytes buf;
        buf.base=NULL;
        buf.length=0;
        const char *err=pxprpc_rtbridge_brecv(io,&buf);
        CHECK(err==pxprpc_pipe_error_connection_closed,"connection should be closed by server");
    }
    pxprpc_rtbridge_io_close(io);
    CHECK(rpcServer.closed==1,"rpc server context not closed");
    run_on_main(unserve,(void *)RPC_NAME);
}

static void test_malformed_packet(void){
    struct pxprpc_abstract_io *io;
    struct _rpc_hdr hdr;
    struct pxprpc_buffer_part part;
    struct pxprpc_bytes buf;
    const char *err;

    test_begin("malformed short packet should close connection without crash");
    run_on_main(serve_short,NULL);
    io=pxprpc_rtbridge_pipe_connect(RPC_SHORT_NAME);
    CHECK(io!=NULL,"pipe connect failed");
    if(io==NULL)return;

    hdr.session=1;
    hdr.callableIndex=-4;
    part.bytes.base=&hdr;
    part.bytes.length=4;/*shorter than the 8 bytes header*/
    part.next_part=NULL;
    err=pxprpc_rtbridge_bsend(io,&part);
    CHECK(err!=NULL,"send of short packet should fail because server closed");

    buf.base=NULL;
    buf.length=0;
    err=pxprpc_rtbridge_brecv(io,&buf);
    CHECK(err==pxprpc_pipe_error_connection_closed,"connection should be closed");

    pxprpc_rtbridge_io_close(io);
    run_on_main(unserve,(void *)RPC_SHORT_NAME);
}

/* ---------------- test: standalone uv thread ---------------- */

static void test_extra_uvthread(void){
    void *uvthread=NULL;
    const char *err;
    test_begin("new/stop standalone uv thread");
    err=pxprpc_rtbridge_new_uvthread(&uvthread);
    CHECK(err==NULL,"new_uvthread failed");
    CHECK(uvthread!=NULL,"new_uvthread returned NULL thread");
    if(uvthread==NULL)return;
    recorded=0;
    run_on_uvthread(uvthread,record_thread,NULL);
    CHECK(recorded,"posted function not executed in new uv thread");
    err=pxprpc_rtbridge_stop_uvthread(&uvthread);
    CHECK(err==NULL,"stop_uvthread failed");
    CHECK(uvthread==NULL,"stop_uvthread should reset the thread handle");
    /*Give the loop thread time to exit and free its queue.*/
    uv_sleep(100);
}

int main(int argc,char *argv[]){
    const char *err;
    void *mainLoop=NULL;
    (void)argc;
    (void)argv;

    /*Make the test fail instead of hanging forever when a deadlock is introduced.*/
    alarm(120);

    printf("pxprpc runtime bridge tests begin\n");
    err=pxprpc_rtbridge_init_and_run(&mainLoop);
    if(err!=NULL){
        printf("init failed: %s\n",err);
        return 1;
    }

    test_post_executable();
    test_wrap_thread();
    test_block_roundtrip();
    test_recv_pump_and_multi_send();
    test_close_idempotent();
    test_rpc();
    test_malformed_packet();
    test_extra_uvthread();

    err=pxprpc_rtbridge_deinit();
    CHECK(err==NULL,"deinit failed");
    uv_sleep(200);

    printf("pxprpc runtime bridge tests done, failures=%d\n",failures);
    return failures==0?0:1;
}
