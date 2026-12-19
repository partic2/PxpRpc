/* pxprpc runtime bridge is mainly about communicate between runtime in one process. */




#include <stdint.h>
#include <pxprpc.h>
#include <pxprpc_pipe.h>
#include <uv.h>

#include <pxprpc_rtbridge.h>

#ifdef __linux__
#include <signal.h>
#endif


struct _rtbasyncreq{
    struct _rtbasyncreq *next;
    void (*fn)(void *);
    void *p;
};

struct _threadsafe_pxprpc_io;
static void _threadsafe_pxprpc_io_release(struct _threadsafe_pxprpc_io *self);
/* Marker stored in pxprpc_abstract_io.backend_data for wrapped io objects. */
static char _threadsafe_pxprpc_io_marker;



struct _rtbasyncreqqueue{
    uv_thread_t thread;
    uv_mutex_t mutex;
    struct _rtbasyncreq *queuehead;
    uv_async_t wakeup;
    uv_loop_t *uvloop;
    uv_sem_t initedSignal;
    const char * volatile lastErr;
};

static void _rtbqueuewakeupcb(uv_async_t *asy){
    struct _rtbasyncreq *req;
    struct _rtbasyncreqqueue *queue1=asy->data;
    uv_mutex_lock(&queue1->mutex);
    req=queue1->queuehead;
    queue1->queuehead=NULL;
    uv_mutex_unlock(&queue1->mutex);
    while(req!=NULL){
        struct _rtbasyncreq *r=req;
        req=r->next;
        r->fn(r->p);
        pxprpc__free(r);
    }
}

void pxprpc_rtbridge_post_executable(void *uv_exec_queue,void (*fn)(void *),void *p){
    struct _rtbasyncreqqueue *queue=(struct _rtbasyncreqqueue *)uv_exec_queue;
    struct _rtbasyncreq *r=(struct _rtbasyncreq *)pxprpc__malloc(sizeof(struct _rtbasyncreq));
    r->fn=fn;
    r->p=p;
    uv_mutex_lock(&queue->mutex);
    r->next=queue->queuehead;
    queue->queuehead=r;
    uv_mutex_unlock(&queue->mutex);
    uv_async_send(&queue->wakeup);
}


static struct _rtbasyncreqqueue *_mainrtbqueue=NULL;

static void pxprpc_rtbridge_async_exec_main_loop(void (*fn)(void *),void *p){
    pxprpc_rtbridge_post_executable(_mainrtbqueue,fn,p);
}

struct _rtbioreq{
    struct pxprpc_abstract_io *io;
    /* receive 1, send 2, connect 3, close 4, stop loop 6*/
    char rs;
    union{
       struct pxprpc_buffer_part *send;
       struct pxprpc_bytes *recv;
    } buf;
    /* For send/receive, if post_executable is not null, use post_executable instead of sem， And will also free this _rtbioreq after post_executable return.*/
    void (*post_executable)(void *p,void (*executable)(void *p2),void *p2);
    void *post_executable_p;
    void (*onCompleted)(void *p);
    void *onCompleted_p;
    struct pxprpc_abstract_io *deliveryError;
    uv_sem_t sem;
    const char *err;
    const char *servname;
};


static void _rtbiocb(struct _rtbioreq *req){
    if(req->io!=NULL&&req->rs==1){
        req->err=req->io->receive_error;
        if(req->deliveryError!=NULL){
            req->deliveryError->receive_error=req->io->receive_error;
        }
    }else if(req->io!=NULL&&req->rs==2){
        req->err=req->io->send_error;
        if(req->deliveryError!=NULL){
            req->deliveryError->send_error=req->io->send_error;
        }
    }
    if(req->post_executable!=NULL){
        void (*post_executable)(void *p,void (*executable)(void *p2),void *p2)=req->post_executable;
        void *post_executable_p=req->post_executable_p;
        void (*onCompleted)(void *p)=req->onCompleted;
        void *onCompleted_p=req->onCompleted_p;
        struct pxprpc_abstract_io *deliveryError=req->deliveryError;
        pxprpc__free(req);
        post_executable(post_executable_p,onCompleted,onCompleted_p);
        if(deliveryError!=NULL){
            _threadsafe_pxprpc_io_release((struct _threadsafe_pxprpc_io *)deliveryError);
        }
    }else{
        uv_sem_post(&req->sem);
    }
}

static void _rtbiohandle(struct _rtbioreq *req){
    req->err=NULL;
    switch(req->rs){
        case 1:
        if(req->io==NULL){
            req->err="Invalid io.";
            _rtbiocb(req);
            break;
        }
        req->io->receive(req->io,req->buf.recv,(void (*)(void *))_rtbiocb,req);
        break;
        case 2:
        if(req->io==NULL){
            req->err="Invalid io.";
            _rtbiocb(req);
            break;
        }
        req->io->send(req->io,req->buf.send,(void (*)(void *))_rtbiocb,req);
        break;
        case 3:
        req->io=pxprpc_pipe_connect(req->servname);
        _rtbiocb(req);
        break;
        case 4:
        if(req->io==NULL){
            req->err="Invalid io.";
            _rtbiocb(req);
            break;
        }
        req->io->close(req->io);
        _rtbiocb(req);
        break;
    }
}

static const char *_rtbioreqdispatch(struct _rtbioreq *req){
    if(pxprpc_pipe_executor==NULL){
        return "pxprpc runtime bridge is not inited.";
    }
    uv_sem_init(&req->sem,0);
    pxprpc_pipe_executor((void (*)(void *))_rtbiohandle,req);
    uv_sem_wait(&req->sem);
    uv_sem_destroy(&req->sem);
    return req->err;
}

/* ---------------- receive pump with bounded thread safe queue ---------------- */

#define RTB_RECVQ_MAX_FRAMES 64
#define RTB_RECVQ_MAX_BYTES (8*1024*1024)

struct _rtbrecvframe{
    struct _rtbrecvframe *next;
    struct pxprpc_bytes bytes;
};

struct _rtbrecvpump{
    struct pxprpc_abstract_io *io;
    void (*buf_free)(void *);
    uv_mutex_t mutex;
    uv_cond_t cond;
    struct _rtbrecvframe *head;
    struct _rtbrecvframe *tail;
    int32_t count;
    int32_t bytes;
    int32_t maxFrames;
    int32_t maxBytes;
    const char *err;
    char closing;
    char stopped;
    char paused;
    int32_t refs;
    /* Receive loop state. Only touched on the thread that runs io->receive
       callbacks (the host thread for raw pipe/libuv io). */
    char inLoop;
    char syncCall;
    char syncDone;
    struct pxprpc_bytes pending;
    struct _rtbrecvpump *next;
};

static uv_once_t _rtbrecvpump_lock_once=UV_ONCE_INIT;
static uv_mutex_t _rtbrecvpump_lock;
static struct _rtbrecvpump *_rtbrecvpump_list=NULL;

static void _rtbrecvpump_lock_init(void){
    uv_mutex_init(&_rtbrecvpump_lock);
}

static void _rtbrecvpump_lock2(void){
    uv_once(&_rtbrecvpump_lock_once,_rtbrecvpump_lock_init);
    uv_mutex_lock(&_rtbrecvpump_lock);
}

/* Must be called with _rtbrecvpump_lock held. Returns 1 when the caller got a ref. */
static char _rtbrecvpump_try_ref_locked(struct _rtbrecvpump *p){
    if(p->refs<=0)return 0;
    p->refs++;
    return 1;
}

static void _rtbrecvpump_release(struct _rtbrecvpump *p);

static void _rtbrecvpump_ref(struct _rtbrecvpump *p){
    _rtbrecvpump_lock2();
    p->refs++;
    uv_mutex_unlock(&_rtbrecvpump_lock);
}

static void _rtbrecvpump_release(struct _rtbrecvpump *p){
    int32_t refs;
    _rtbrecvpump_lock2();
    refs=--p->refs;
    uv_mutex_unlock(&_rtbrecvpump_lock);
    if(refs==0){
        struct _rtbrecvframe *f=p->head;
        while(f!=NULL){
            struct _rtbrecvframe *next=f->next;
            if(f->bytes.base!=NULL&&p->buf_free!=NULL){
                p->buf_free(f->bytes.base);
            }
            pxprpc__free(f);
            f=next;
        }
        uv_mutex_destroy(&p->mutex);
        uv_cond_destroy(&p->cond);
        pxprpc__free(p);
    }
}

/* Remove p from registry and drop the registry owner reference.
   The caller must hold its own reference to p. */
static void _rtbrecvpump_detach(struct _rtbrecvpump *p){
    char found=0;
    _rtbrecvpump_lock2();
    {
        struct _rtbrecvpump **pp=&_rtbrecvpump_list;
        while(*pp!=NULL){
            if(*pp==p){
                *pp=p->next;
                p->next=NULL;
                found=1;
                break;
            }
            pp=&(*pp)->next;
        }
    }
    uv_mutex_unlock(&_rtbrecvpump_lock);
    if(found){
        _rtbrecvpump_release(p);
    }
}

static char _rtbrecvpump_can_receive(struct _rtbrecvpump *p){
    char ok;
    uv_mutex_lock(&p->mutex);
    ok=!p->closing&&!p->stopped&&p->err==NULL&&
       p->count<p->maxFrames&&p->bytes<p->maxBytes;
    if(!ok&&!p->closing&&!p->stopped&&p->err==NULL){
        p->paused=1;
    }
    uv_mutex_unlock(&p->mutex);
    return ok;
}

static void _rtbrecvpump_recvcb(void *args);

static void _rtbrecvpump_pump(struct _rtbrecvpump *p){
    if(p->inLoop){
        return;
    }
    p->inLoop=1;
    while(_rtbrecvpump_can_receive(p)){
        p->pending.base=NULL;
        p->pending.length=0;
        p->syncCall=1;
        p->syncDone=0;
        _rtbrecvpump_ref(p);
        p->io->receive(p->io,&p->pending,_rtbrecvpump_recvcb,p);
        p->syncCall=0;
        if(!p->syncDone){
            /* Asynchronous receive: the completion callback releases the ref
               taken above and continues pumping when needed. */
            break;
        }
        {
            char stop=(p->err!=NULL||p->stopped||p->closing)?1:0;
            _rtbrecvpump_release(p);
            if(stop){
                break;
            }
        }
    }
    p->inLoop=0;
}

static void _rtbrecvpump_recvcb(void *args){
    struct _rtbrecvpump *p=(struct _rtbrecvpump *)args;
    char sync=p->syncCall;
    char closing;
    const char *err=NULL;
    struct _rtbrecvframe *f=NULL;

    uv_mutex_lock(&p->mutex);
    closing=p->closing||p->stopped;
    uv_mutex_unlock(&p->mutex);

    if(closing){
        /* The io may be closing or already closed. Don't touch io here. */
        if(p->pending.base!=NULL&&p->buf_free!=NULL){
            p->buf_free(p->pending.base);
        }
        p->pending.base=NULL;
        p->pending.length=0;
        if(sync){
            p->syncDone=1;
        }else{
            _rtbrecvpump_release(p);
        }
        return;
    }

    err=p->io->receive_error;
    if(err!=NULL){
        uv_mutex_lock(&p->mutex);
        if(p->err==NULL){
            p->err=err;
        }
        p->stopped=1;
        p->paused=0;
        uv_cond_broadcast(&p->cond);
        uv_mutex_unlock(&p->mutex);
        /* Terminal error: detach from registry so a later close can not use a
           stale io pointer. Waiters still hold their own references. */
        _rtbrecvpump_detach(p);
        if(sync){
            p->syncDone=1;
        }else{
            _rtbrecvpump_release(p);
        }
        return;
    }

    f=(struct _rtbrecvframe *)pxprpc__malloc(sizeof(struct _rtbrecvframe));
    if(f==NULL){
        /* Out of memory: stop pumping and report an error. */
        uv_mutex_lock(&p->mutex);
        if(p->err==NULL)p->err="Out of memory.";
        p->stopped=1;
        p->paused=0;
        uv_cond_broadcast(&p->cond);
        uv_mutex_unlock(&p->mutex);
        if(p->pending.base!=NULL&&p->buf_free!=NULL){
            p->buf_free(p->pending.base);
        }
        p->pending.base=NULL;
        p->pending.length=0;
        _rtbrecvpump_detach(p);
        if(sync){
            p->syncDone=1;
        }else{
            _rtbrecvpump_release(p);
        }
        return;
    }
    f->next=NULL;
    f->bytes=p->pending;
    p->pending.base=NULL;
    p->pending.length=0;

    uv_mutex_lock(&p->mutex);
    if(p->closing||p->stopped){
        uv_mutex_unlock(&p->mutex);
        if(f->bytes.base!=NULL&&p->buf_free!=NULL){
            p->buf_free(f->bytes.base);
        }
        pxprpc__free(f);
        if(sync){
            p->syncDone=1;
        }else{
            _rtbrecvpump_release(p);
        }
        return;
    }
    if(p->tail!=NULL){
        p->tail->next=f;
    }else{
        p->head=f;
    }
    p->tail=f;
    p->count++;
    p->bytes+=(int32_t)f->bytes.length;
    uv_cond_signal(&p->cond);
    uv_mutex_unlock(&p->mutex);

    if(sync){
        p->syncDone=1;
        return;
    }
    _rtbrecvpump_pump(p);
    _rtbrecvpump_release(p);
}

static void _rtbrecvpump_start(void *p){
    struct _rtbrecvpump *pump=(struct _rtbrecvpump *)p;
    _rtbrecvpump_pump(pump);
    _rtbrecvpump_release(pump);
}

static void _rtbrecvpump_resume(void *p){
    struct _rtbrecvpump *pump=(struct _rtbrecvpump *)p;
    uv_mutex_lock(&pump->mutex);
    pump->paused=0;
    uv_mutex_unlock(&pump->mutex);
    _rtbrecvpump_pump(pump);
    _rtbrecvpump_release(pump);
}

static struct _rtbrecvpump *_rtbrecvpump_get_or_create(struct pxprpc_abstract_io *io){
    struct _rtbrecvpump *p;
    _rtbrecvpump_lock2();
    p=_rtbrecvpump_list;
    while(p!=NULL&&p->io!=io){
        p=p->next;
    }
    if(p!=NULL){
        p->refs++;
        uv_mutex_unlock(&_rtbrecvpump_lock);
        return p;
    }
    p=(struct _rtbrecvpump *)pxprpc__malloc(sizeof(struct _rtbrecvpump));
    if(p==NULL){
        uv_mutex_unlock(&_rtbrecvpump_lock);
        return NULL;
    }
    memset(p,0,sizeof(struct _rtbrecvpump));
    p->io=io;
    p->buf_free=io->buf_free;
    p->maxFrames=RTB_RECVQ_MAX_FRAMES;
    p->maxBytes=RTB_RECVQ_MAX_BYTES;
    uv_mutex_init(&p->mutex);
    uv_cond_init(&p->cond);
    /* One registry owner reference + one returned to caller. */
    p->refs=2;
    p->next=_rtbrecvpump_list;
    _rtbrecvpump_list=p;
    uv_mutex_unlock(&_rtbrecvpump_lock);

    _rtbrecvpump_ref(p);
    pxprpc_rtbridge_post_executable(_mainrtbqueue,_rtbrecvpump_start,p);
    return p;
}

static struct _rtbrecvpump *_rtbrecvpump_find(struct pxprpc_abstract_io *io){
    struct _rtbrecvpump *p;
    _rtbrecvpump_lock2();
    p=_rtbrecvpump_list;
    while(p!=NULL&&p->io!=io){
        p=p->next;
    }
    if(p!=NULL){
        if(!_rtbrecvpump_try_ref_locked(p)){
            p=NULL;
        }
    }
    uv_mutex_unlock(&_rtbrecvpump_lock);
    return p;
}

static void _rtbrecvpump_stop_for_close(struct pxprpc_abstract_io *io){
    struct _rtbrecvpump *p=_rtbrecvpump_find(io);
    struct _rtbrecvframe *frames;
    if(p==NULL)return;
    uv_mutex_lock(&p->mutex);
    p->closing=1;
    p->stopped=1;
    p->paused=0;
    frames=p->head;
    p->head=NULL;
    p->tail=NULL;
    p->count=0;
    p->bytes=0;
    uv_cond_broadcast(&p->cond);
    uv_mutex_unlock(&p->mutex);
    while(frames!=NULL){
        struct _rtbrecvframe *next=frames->next;
        if(frames->bytes.base!=NULL&&p->buf_free!=NULL){
            p->buf_free(frames->bytes.base);
        }
        pxprpc__free(frames);
        frames=next;
    }
    _rtbrecvpump_detach(p);
    _rtbrecvpump_release(p);
}

const char *pxprpc_rtbridge_brecv(struct pxprpc_abstract_io *io,struct pxprpc_bytes *buf){
    struct _rtbrecvpump *p;
    struct _rtbrecvframe *f=NULL;
    const char *err=NULL;
    char resume=0;
    if(io==NULL){
        return "Invalid io.";
    }
    if(pxprpc_pipe_executor==NULL||_mainrtbqueue==NULL){
        return "pxprpc runtime bridge is not inited.";
    }
    if(io->backend_data==&_threadsafe_pxprpc_io_marker){
        struct _rtbioreq req;
        req.deliveryError=NULL;
        req.post_executable=NULL;
        req.io=io;
        req.buf.recv=buf;
        req.rs=1;
        return _rtbioreqdispatch(&req);
    }
    p=_rtbrecvpump_get_or_create(io);
    if(p==NULL){
        return "Out of memory.";
    }
    uv_mutex_lock(&p->mutex);
    while(p->count==0&&p->err==NULL&&!p->closing&&!p->stopped){
        uv_cond_wait(&p->cond,&p->mutex);
    }
    if(p->count>0){
        f=p->head;
        p->head=f->next;
        if(p->head==NULL){
            p->tail=NULL;
        }
        p->count--;
        p->bytes-=(int32_t)f->bytes.length;
        if(p->paused&&p->count<p->maxFrames&&p->bytes<p->maxBytes&&
           !p->closing&&!p->stopped&&p->err==NULL){
            p->paused=0;
            resume=1;
        }
    }else if(p->closing){
        err=pxprpc_pipe_error_connection_closed;
    }else if(p->err!=NULL){
        err=p->err;
    }else{
        err=pxprpc_pipe_error_connection_closed;
    }
    uv_mutex_unlock(&p->mutex);
    if(f!=NULL){
        *buf=f->bytes;
        pxprpc__free(f);
        if(resume){
            _rtbrecvpump_ref(p);
            pxprpc_rtbridge_post_executable(_mainrtbqueue,_rtbrecvpump_resume,p);
        }
    }
    _rtbrecvpump_release(p);
    return err;
}


const char *pxprpc_rtbridge_bsend(struct pxprpc_abstract_io *io,struct pxprpc_buffer_part *buf){
    struct _rtbioreq req;
    req.deliveryError=NULL;
    req.post_executable=NULL;
    req.io=io;
    req.buf.send=buf;
    req.rs=2;
    return _rtbioreqdispatch(&req);
}

/* ---------------- blocking multi packet send ---------------- */

struct _rtbbatchsend{
    struct pxprpc_abstract_io *io;
    struct pxprpc_buffer_part **packets;
    int32_t count;
    int32_t index;
    const char *err;
    char inSend;
    char syncDone;
    uv_mutex_t mutex;
    uv_sem_t sem;
};

static void _rtbbatchsend_cb(void *p);
static void _rtbbatchsend_run(void *p);

static void _rtbbatchsend_cb(void *p){
    struct _rtbbatchsend *b=(struct _rtbbatchsend *)p;
    const char *err=b->io->send_error;
    char inSend;
    uv_mutex_lock(&b->mutex);
    if(err!=NULL&&b->err==NULL){
        b->err=err;
    }
    inSend=b->inSend;
    if(inSend){
        b->syncDone=1;
        uv_mutex_unlock(&b->mutex);
        return;
    }
    uv_mutex_unlock(&b->mutex);
    _rtbbatchsend_run(b);
}

static void _rtbbatchsend_run(void *p){
    struct _rtbbatchsend *b=(struct _rtbbatchsend *)p;
    for(;;){
        struct pxprpc_buffer_part *packet=NULL;
        char done;
        uv_mutex_lock(&b->mutex);
        if(b->err==NULL&&b->index<b->count){
            packet=b->packets[b->index++];
            b->inSend=1;
            b->syncDone=0;
        }
        uv_mutex_unlock(&b->mutex);
        if(packet==NULL){
            break;
        }
        b->io->send(b->io,packet,_rtbbatchsend_cb,b);
        uv_mutex_lock(&b->mutex);
        b->inSend=0;
        done=b->syncDone;
        uv_mutex_unlock(&b->mutex);
        if(!done){
            /* Asynchronous completion will continue from the callback. */
            return;
        }
        if(b->err!=NULL){
            break;
        }
    }
    uv_sem_post(&b->sem);
}

const char *pxprpc_rtbridge_bsend_multi(struct pxprpc_abstract_io *io,struct pxprpc_buffer_part **packets,int32_t count){
    struct _rtbbatchsend b;
    if(io==NULL){
        return "Invalid io.";
    }
    if(count<=0){
        return NULL;
    }
    if(packets==NULL){
        return "Invalid packets.";
    }
    if(pxprpc_pipe_executor==NULL||_mainrtbqueue==NULL){
        return "pxprpc runtime bridge is not inited.";
    }
    memset(&b,0,sizeof(struct _rtbbatchsend));
    b.io=io;
    b.packets=packets;
    b.count=count;
    uv_mutex_init(&b.mutex);
    uv_sem_init(&b.sem,0);
    pxprpc_rtbridge_post_executable(_mainrtbqueue,_rtbbatchsend_run,&b);
    uv_sem_wait(&b.sem);
    uv_sem_destroy(&b.sem);
    uv_mutex_destroy(&b.mutex);
    return b.err;
}


struct pxprpc_abstract_io *pxprpc_rtbridge_pipe_connect(const char *servname){
    struct _rtbioreq req;
    req.deliveryError=NULL;
    req.post_executable=NULL;
    req.io=NULL;
    req.servname=servname;
    req.rs=3;
    _rtbioreqdispatch(&req);
    return req.io;
}

static char _rtb_on_main_thread(void){
    uv_thread_t self;
    if(_mainrtbqueue==NULL){
        return 0;
    }
    self=uv_thread_self();
    return uv_thread_equal(&self,&_mainrtbqueue->thread)?1:0;
}

void pxprpc_rtbridge_io_close(struct pxprpc_abstract_io *io){
    struct _rtbioreq req;
    if(io==NULL){
        return;
    }
    /* Stop the receive pump and wake all waiters before closing the io. */
    _rtbrecvpump_stop_for_close(io);
    if(pxprpc_pipe_executor==NULL||_rtb_on_main_thread()){
        /* Already on the host thread (or bridge is shutting down), close inline
           to avoid dispatching and waiting on ourselves. */
        io->close(io);
        return;
    }
    req.deliveryError=NULL;
    req.post_executable=NULL;
    req.io=io;
    req.rs=4;
    _rtbioreqdispatch(&req);
    return;
}


static void _uvclosenoop(uv_handle_t *arg0){};
static void _uvwalkhandles(uv_handle_t* handle, void* arg) {
    if (!uv_is_closing(handle)) {
        uv_close(handle, _uvclosenoop);
    }
}

static void _newloopthread(void *queueIn){
    struct _rtbasyncreqqueue *queue=(struct _rtbasyncreqqueue *)queueIn;
    uv_loop_t* uvloop=(uv_loop_t *)pxprpc__malloc(sizeof(uv_loop_t));
    uv_loop_init(uvloop);
    queue->uvloop=uvloop;
    if(uv_async_init(queue->uvloop,&queue->wakeup,&_rtbqueuewakeupcb)<0){
        queue->lastErr="uv_async_init failed.";
        uv_loop_close(queue->uvloop);
        pxprpc__free(queue->uvloop);
        uv_sem_post(&queue->initedSignal);
        return;
    }
    queue->wakeup.data=queue;
    uv_mutex_init(&queue->mutex);
    queue->queuehead=NULL;
    uv_sem_post(&queue->initedSignal);
    uv_run(queue->uvloop,UV_RUN_DEFAULT);
    uv_walk(queue->uvloop,_uvwalkhandles,NULL);
    uv_run(queue->uvloop,UV_RUN_DEFAULT);
    uv_loop_close(queue->uvloop);
    pxprpc__free(queue->uvloop);
    uv_mutex_destroy(&queue->mutex);
    pxprpc__free(queueIn);
}

const char *pxprpc_rtbridge_new_uvthread(void **uvthread_output){
    struct _rtbasyncreqqueue *queue=pxprpc__malloc(sizeof(struct _rtbasyncreqqueue));
    uv_sem_init(&queue->initedSignal,0);
    queue->lastErr=NULL;    
    uv_thread_create(&queue->thread,&_newloopthread,queue);
    uv_sem_wait(&queue->initedSignal);
    uv_sem_destroy(&queue->initedSignal);
    if(queue->lastErr==NULL){
        *uvthread_output=queue;
        return NULL;
    }else{
        const char *err=queue->lastErr;
        /*_newloopthread return immediately in error path, so join then free the leaked queue.*/
        uv_thread_join(&queue->thread);
        pxprpc__free(queue);
        return err;
    }
}

static void _rtbStopQueueLoop(void *queueIn){
    struct _rtbasyncreqqueue *queue=queueIn;
    uv_stop(queue->uvloop);
}


const char *pxprpc_rtbridge_stop_uvthread(void **uvthread_inout){
    struct _rtbasyncreqqueue *queue=(struct _rtbasyncreqqueue *)*uvthread_inout;
    if(queue!=NULL){
        pxprpc_rtbridge_post_executable(queue, _rtbStopQueueLoop,queue);
        *uvthread_inout=NULL;
    }
    return NULL;
}


const char *pxprpc_rtbridge_init_and_run(void **uvloop){
    const char *err=NULL;
    #ifdef __linux__
    signal(SIGPIPE, SIG_IGN);
    #endif
    if(_mainrtbqueue==NULL){
       err=pxprpc_rtbridge_new_uvthread((void **)&_mainrtbqueue);
    }
    if(err==NULL){
        *uvloop=_mainrtbqueue->uvloop;
        pxprpc_pipe_executor=&pxprpc_rtbridge_async_exec_main_loop;
    }
    return err;
}


const char *pxprpc_rtbridge_deinit(void){
    const char *err=pxprpc_rtbridge_stop_uvthread((void **)&_mainrtbqueue);
    pxprpc_pipe_executor=NULL;
    return err;
}



void pxprpc_rtbridge_get_uvthread_state(void *uvthread,struct pxprpc_rtbridge_state *out){
    struct _rtbasyncreqqueue * queue=(struct _rtbasyncreqqueue *)uvthread;
    out->uv_loop=queue->uvloop;
    out->uv_tid=&queue->thread;
    out->uvthread=queue;
}


void pxprpc_rtbridge_get_current_state(struct pxprpc_rtbridge_state *out){
    pxprpc_rtbridge_get_uvthread_state(_mainrtbqueue,out);
}


struct _threadsafe_pxprpc_io{
    struct pxprpc_abstract_io export;
    struct pxprpc_abstract_io *wrapped;
    void (*post_executable)(void *p,void (*executable)(void *p2),void *p2);
    void *post_executable_p;
    /*Number of requests which still reference "export"(as deliveryError).*/
    int32_t pending;
    char closed;
    char freed;
};

/*One global lock, because a wrapper may be freed while another thread is
  trying to lock its member mutex.*/
static uv_once_t _threadsafe_io_lock_once=UV_ONCE_INIT;
static uv_mutex_t _threadsafe_io_lock;
static void _threadsafe_io_lock_init(void){
    uv_mutex_init(&_threadsafe_io_lock);
}

static void _threadsafe_io_lock2(void){
    uv_once(&_threadsafe_io_lock_once,_threadsafe_io_lock_init);
    uv_mutex_lock(&_threadsafe_io_lock);
}

/*Must call under "_threadsafe_io_lock".*/
static char _threadsafe_io_can_free(struct _threadsafe_pxprpc_io *self){
    if(self->closed && self->pending==0 && !self->freed){
        self->freed=1;
        return 1;
    }
    return 0;
}

static void _threadsafe_pxprpc_io_release(struct _threadsafe_pxprpc_io *self){
    char doFree;
    _threadsafe_io_lock2();
    self->pending--;
    doFree=_threadsafe_io_can_free(self);
    uv_mutex_unlock(&_threadsafe_io_lock);
    if(doFree)pxprpc__free(self);
}

static char _threadsafe_pxprpc_io_acquire(struct _threadsafe_pxprpc_io *self){
    char ok;
    _threadsafe_io_lock2();
    ok=!self->closed;
    if(ok)self->pending++;
    uv_mutex_unlock(&_threadsafe_io_lock);
    return ok;
}

void _threadsafe_pxprpc_io_receive(struct pxprpc_abstract_io *self2,struct pxprpc_bytes *buf,void (*onCompleted)(void *args),void *p){
    struct _threadsafe_pxprpc_io *self=(struct _threadsafe_pxprpc_io *)self2;
    if(!_threadsafe_pxprpc_io_acquire(self)){
        self->export.receive_error=pxprpc_pipe_error_connection_closed;
        onCompleted(p);
        return;
    }
    struct _rtbioreq *req=(struct _rtbioreq *)pxprpc__malloc(sizeof(struct _rtbioreq));
    req->io=self->wrapped;
    req->buf.recv=buf;
    req->rs=1;
    req->post_executable=self->post_executable;
    req->post_executable_p=self->post_executable_p;
    req->onCompleted=onCompleted;
    req->onCompleted_p=p;
    req->deliveryError=&self->export;
    pxprpc_pipe_executor((void (*)(void *))_rtbiohandle,req);
}

void _threadsafe_pxprpc_io_send(struct pxprpc_abstract_io *self2,struct pxprpc_buffer_part *buf,void (*onCompleted)(void *args),void *p){
    struct _threadsafe_pxprpc_io *self=(struct _threadsafe_pxprpc_io *)self2;
    if(!_threadsafe_pxprpc_io_acquire(self)){
        self->export.send_error=pxprpc_pipe_error_connection_closed;
        onCompleted(p);
        return;
    }
    struct _rtbioreq *req=(struct _rtbioreq *)pxprpc__malloc(sizeof(struct _rtbioreq));
    req->io=self->wrapped;
    req->buf.send=buf;
    req->rs=2;
    req->post_executable=self->post_executable;
    req->post_executable_p=self->post_executable_p;
    req->onCompleted=onCompleted;
    req->onCompleted_p=p;
    req->deliveryError=&self->export;
    pxprpc_pipe_executor((void (*)(void *))_rtbiohandle,req);
}


void _threadsafe_pxprpc_io_close(struct pxprpc_abstract_io *self2){
    struct _threadsafe_pxprpc_io *self=(struct _threadsafe_pxprpc_io *)self2;
    char alreadyClosed;
    _threadsafe_io_lock2();
    alreadyClosed=self->closed;
    self->closed=1;
    if(!alreadyClosed){
        /*Hold a reference while closing. Pending requests completed by the
          wrapped io close will release theirs on the target thread, which
          must not free "self" before this function return.*/
        self->pending++;
    }
    uv_mutex_unlock(&_threadsafe_io_lock);
    if(alreadyClosed)return;
    pxprpc_rtbridge_io_close(self->wrapped);
    _threadsafe_pxprpc_io_release(self);
}


struct pxprpc_abstract_io *pxprpc_rtbridge_wrap_thread(struct pxprpc_abstract_io *io,void (*post_executable)(void *p,void (*executable)(void *p2),void *p2),void *p){
    struct _threadsafe_pxprpc_io *result=(struct _threadsafe_pxprpc_io *)pxprpc__malloc(sizeof(struct _threadsafe_pxprpc_io));
    result->post_executable=post_executable;
    result->post_executable_p=p;
    result->wrapped=io;
    result->export.send=&_threadsafe_pxprpc_io_send;
    result->export.receive=&_threadsafe_pxprpc_io_receive;
    result->export.close=&_threadsafe_pxprpc_io_close;
    result->export.buf_free=io->buf_free;
    result->export.receive_error=NULL;
    result->export.send_error=NULL;
    result->export.user_data=NULL;
    result->export.backend_data=&_threadsafe_pxprpc_io_marker;
    result->pending=0;
    result->closed=0;
    result->freed=0;
    return &result->export;
}