#ifndef _PXPRPC_SERVER_C
#define _PXPRPC_SERVER_C

#include "utils.c"

#include <pxprpc.h>

#include <stdint.h>
#include <string.h>
#include <stdlib.h>
#include <memory.h>


#define MACRO_TO_STR(x) #x
#define MACRO_TO_STR2(s) MACRO_TO_STR(s)


static const char *ServerInfo="server name:pxprpc for c\n"
"version:2.1\n";

static struct pxprpc_server_context_exports *pxprpc_server_context_exports(pxprpc_server_context context);

struct _pxprpc__ServCo{
    struct pxprpc_server_context_exports exp;
    struct pxprpc_bytes recvBuf;
    /* context should only free when refCount=0. Pending request will hold the reference.*/
    int32_t refCount;
};


//Will free memory of "server_context" when refCount reach 0;
static void pxprpc_refCount_add(pxprpc_server_context server_context,int32_t addend){
    struct _pxprpc__ServCo *self=(struct _pxprpc__ServCo *)server_context;
    self->refCount+=addend;
    if(self->refCount==0){
        if(self->exp.ref_pool!=NULL){
            pxprpc__free(self->exp.ref_pool);
            self->exp.ref_pool=NULL;
        }
        pxprpc__free(server_context);
    }
}

const char* pxprpc_server_close(pxprpc_server_context server_context){
    struct _pxprpc__ServCo *self=(struct _pxprpc__ServCo *)server_context;
    if(self->exp.closed)return NULL;
    self->exp.closed=1;
    for(int i=0;i<self->exp.ref_pool_size;i++){
        pxprpc_ref *ref=&self->exp.ref_pool[i];
        if(ref->on_free!=NULL){
            ref->on_free(&self->exp.ref_pool[i]);
            ref->on_free=NULL;
        }
        ref->object=NULL;
    }
    self->exp.io->close(self->exp.io);
    if(self->exp.on_closed!=NULL){
        self->exp.on_closed(self->exp.cb_data);
    }
    return NULL;
}


static void _pxprpc__step1(struct _pxprpc__ServCo *self);

static void _pxprpc__ExpandRefPool(struct _pxprpc__ServCo *self){
    int start=self->exp.ref_pool_size;
    int end=self->exp.ref_pool_size+REF_POOL_EXPAND_COUNT-1;
    if(self->exp.ref_pool==NULL){
        self->exp.ref_pool=(pxprpc_ref *)pxprpc__malloc(sizeof(pxprpc_ref)*(end+1));
    }else{
        self->exp.ref_pool=(pxprpc_ref *)pxprpc__realloc(self->exp.ref_pool,sizeof(pxprpc_ref)*(end+1));
    }
    self->exp.ref_pool_size=end+1;
    pxprpc_ref *refPool=self->exp.ref_pool;
    for(int i=start;i<end;i++){
        refPool[i].nextFree=&refPool[i+1];
    }
    refPool[end].nextFree=NULL;
    for(int i=start;i<=end;i++){
        refPool[i].on_free=NULL;
        refPool[i].object=NULL;
    }
    refPool[end].nextFree=self->exp.free_ref_entry;
    self->exp.free_ref_entry=&refPool[start];
}

pxprpc_ref *pxprpc_server_alloc_ref(pxprpc_server_context server_context,uint32_t *index){
    struct _pxprpc__ServCo *self=(struct _pxprpc__ServCo *)server_context;
    pxprpc_ref *freeref=self->exp.free_ref_entry;
    if(freeref==NULL){
        _pxprpc__ExpandRefPool(self);
    }
    freeref=self->exp.free_ref_entry;
    self->exp.free_ref_entry=freeref->nextFree;
    *index=freeref-self->exp.ref_pool;
    return freeref;
}

void pxprpc_server_free_ref(pxprpc_server_context server_context,pxprpc_ref *ref2){
    struct _pxprpc__ServCo *self=(struct _pxprpc__ServCo *)server_context;
    if(ref2==NULL)return;
    if(ref2->on_free!=NULL){
        ref2->on_free(ref2);
        ref2->on_free=NULL;
    }
    ref2->object=NULL;
    ref2->nextFree=self->exp.free_ref_entry;
    self->exp.free_ref_entry=ref2;
}

pxprpc_ref *pxprpc_server_get_ref(pxprpc_server_context server_context,uint32_t index){
    struct _pxprpc__ServCo *self=(struct _pxprpc__ServCo *)server_context;
    /*An index coming from a client must not index outside the pool.*/
    if(self->exp.ref_pool==NULL||index>=self->exp.ref_pool_size)return NULL;
    return &self->exp.ref_pool[index];
}

static void _pxprpc__ServCoStart(struct _pxprpc__ServCo *self){
    self->exp.ref_pool_size=0;
    self->exp.ref_pool=NULL;
    self->exp.closed=0;
    _pxprpc__step1(self);
}

static void _pxprpc__prepareRequest(pxprpc_request *req);


static void _pxprpc__finishRequest(pxprpc_request *r){
    struct _pxprpc__ServCo * ctx=(struct _pxprpc__ServCo *)r->server_context;
    if(ctx->exp.io->send_error!=NULL){
        ctx->exp.last_error=ctx->exp.io->send_error;
        pxprpc_server_close(ctx);
    }
    if(r->on_finish!=NULL)r->on_finish(r);
    if(r->parameter.base!=NULL){
        ctx->exp.io->buf_free((uint8_t *)(r->parameter.base)-8);
    }
    pxprpc_refCount_add(r->server_context,-1);
    pxprpc__free(r);
}

/* Should only use _pxprpc__finishRequest to free the request memory allocated by this function. */
static pxprpc_request *_pxprpc__newRequest(pxprpc_server_context context,uint32_t session){
    pxprpc_request *r=(pxprpc_request *)pxprpc__malloc(sizeof(pxprpc_request));
    memset(r,0,sizeof(pxprpc_request));
    r->session=session;
    r->server_context=context;
    pxprpc_refCount_add(r->server_context,1);
    return r;
}


static void _pxprpc__writeResult(pxprpc_request *r){
    struct _pxprpc__ServCo * ctx=(struct _pxprpc__ServCo *)r->server_context;
    r->sendBuf.bytes.base=&r->session;
    if(r->rejected){r->session=r->session^0x80000000;}
    r->sendBuf.bytes.length=4;
    if(r->result.bytes.length){
        r->sendBuf.next_part=&r->result;
    }else{
        r->sendBuf.next_part=NULL;
    }
    if(!ctx->exp.closed){
        ctx->exp.io->send(ctx->exp.io,&r->sendBuf,(void (*)(void *))r->next_step,r);
    }else{
        r->next_step(r);
    }
}

//Call Handler
static void _pxprpc__stepCall2(pxprpc_request *r){
    if(r->session!=0xffffffff){
        r->next_step=_pxprpc__finishRequest;
        _pxprpc__writeResult(r);
    }else{
        _pxprpc__finishRequest(r);
    }
}
static void _pxprpc__stepCall1(pxprpc_request *r){
    struct _pxprpc__ServCo * ctx=(struct _pxprpc__ServCo *)r->server_context;
    if(r->callable_index<0 || r->callable_index>=ctx->exp.ref_pool_size
        || ctx->exp.ref_pool[r->callable_index].object==NULL){
        /*Invalid callable index from client, reject instead of crash.*/
        r->rejected=1;
        _pxprpc__stepCall2(r);
        return;
    }
    pxprpc_callable *callable=(pxprpc_callable *)ctx->exp.ref_pool[r->callable_index].object;
    r->next_step=_pxprpc__stepCall2;
    callable->call(callable,r);
}

static void _pxprpc__stepFreeRef1(pxprpc_request *r){
    struct _pxprpc__ServCo *self=(struct _pxprpc__ServCo *)r->server_context;
    for(int i=0;i+4<=(int)r->parameter.length;i+=4){
        uint32_t index=*(uint32_t *)((char *)r->parameter.base+i);
        if(index<self->exp.ref_pool_size){
            pxprpc_server_free_ref(r->server_context,pxprpc_server_get_ref(r->server_context,index));
        }
    }
    _pxprpc__stepCall2(r);
}

//GetFunc handler
static void _pxprpc__stepGetFunc1(pxprpc_request *r){
    struct _pxprpc__ServCo *self=(struct _pxprpc__ServCo *)r->server_context;
    r->getFuncRes=-1;
    if(self->exp.funcmap!=NULL){
        pxprpc_callable *func=self->exp.funcmap->get(self->exp.funcmap,(char *)r->parameter.base,r->parameter.length);
        if(func!=NULL){
            pxprpc_ref *ref2=pxprpc_server_alloc_ref(self,(uint32_t *)&r->getFuncRes);
            ref2->object=func;
        }
    }
    r->result.bytes.base=&r->getFuncRes;
    r->result.bytes.length=4;
    _pxprpc__stepCall2(r);
}


static void _pxprpc__stepClose1(pxprpc_request *r){
    /*_pxprpc__finishRequest free "r" itself, So save context before call it.*/
    pxprpc_server_context context=r->server_context;
    _pxprpc__finishRequest(r);
    pxprpc_server_close(context);
}


//GetInfo handler
static void _pxprpc__stepGetInfo1(pxprpc_request *r){
    r->result.bytes.base=(void *)ServerInfo;
    r->result.bytes.length=strlen(ServerInfo);
    _pxprpc__stepCall2(r);
}

//poll handler
static void _pxprc_stepPoll2(pxprpc_request *r);

static void _pxprpc__stepPoll3(pxprpc_request *r){
    struct _pxprpc__ServCo * ctx=(struct _pxprpc__ServCo *)r->server_context;
    if(ctx->exp.io->send_error!=NULL){
        ctx->exp.last_error=ctx->exp.io->send_error;
        pxprpc_server_close(ctx);
    }
    if(r->rejected || ctx->exp.closed){
        /* recover request. */
        r->callable_index=-5;
        r->parameter.base=(uint8_t *)r->parameter.base-4;
        r->parameter.length+=4;
        _pxprpc__finishRequest(r);
    }else{
        if(r->on_finish!=NULL)r->on_finish(r);
        _pxprpc__prepareRequest(r);
        pxprpc_callable *callable=(pxprpc_callable *)ctx->exp.ref_pool[r->callable_index].object;
        r->next_step=_pxprc_stepPoll2;
        callable->call(callable,r);
    }
}

static void _pxprc_stepPoll2(pxprpc_request *r){
    r->next_step=_pxprpc__stepPoll3;
    _pxprpc__writeResult(r);
}

static void _pxprpc__stepPoll1(pxprpc_request *r){
    struct _pxprpc__ServCo * ctx=(struct _pxprpc__ServCo *)r->server_context;
    if(r->parameter.length<4){
        _pxprpc__finishRequest(r);
        pxprpc_server_close(ctx);
        return;
    }
    r->callable_index=*((int32_t *)r->parameter.base);
    if(r->callable_index<0 || r->callable_index>=ctx->exp.ref_pool_size
        || ctx->exp.ref_pool[r->callable_index].object==NULL){
        r->rejected=1;
        _pxprpc__finishRequest(r);
        return;
    }
    r->parameter.base=(uint8_t *)r->parameter.base+4;
    r->parameter.length-=4;
    _pxprpc__prepareRequest(r);
    pxprpc_callable *callable=(pxprpc_callable *)ctx->exp.ref_pool[r->callable_index].object;
    r->next_step=_pxprc_stepPoll2;
    callable->call(callable,r);
}

static void _pxprpc__prepareRequest(pxprpc_request *req){
    req->result.bytes.base=0;
    req->result.bytes.length=0;
    req->result.next_part=NULL;
    req->on_finish=NULL;
    req->rejected=0;
    req->callable_data=NULL;
    if(req->callable_index>=0){
        req->next_step=_pxprpc__stepCall1;
    }else{
        switch(-req->callable_index){
            case 1:
            req->next_step=_pxprpc__stepGetFunc1;
            break;
            case 2:
            req->next_step=_pxprpc__stepFreeRef1;
            break;
            case 3:
            req->next_step=_pxprpc__stepClose1;
            break;
            case 4:
            req->next_step=_pxprpc__stepGetInfo1;
            break;
            case 5:
            req->next_step=_pxprpc__stepPoll1;
            break;
            default:
            pxprpc_server_close(req->server_context);
            break;
        }
    }
}

static void _pxprpc__step2(struct _pxprpc__ServCo *self){
    if(self->exp.closed)return;
    self->exp.last_error=self->exp.io->receive_error;
    if(self->exp.last_error!=NULL){
        pxprpc_server_close(self);
        return;
    }
    if(self->recvBuf.length<8){
        /*Malformed packet from client, close the connection instead of reading out of buffer.
          The packet buffer is not owned by any request, free it here.*/
        if(self->recvBuf.base!=NULL){
            self->exp.io->buf_free(self->recvBuf.base);
            self->recvBuf.base=NULL;
        }
        self->recvBuf.length=0;
        self->exp.last_error="invalid request packet";
        pxprpc_server_close(self);
        return;
    }
    /*Callbacks below may finish the last request and close/delete this context,
      So hold a reference until request handling and next receive are done.*/
    pxprpc_refCount_add(self,1);
    pxprpc_request *req=_pxprpc__newRequest(self,*((uint32_t *)(self->recvBuf.base)));
    req->callable_index=*((uint32_t *)(self->recvBuf.base)+1);
    req->parameter.base=(void *)((uint8_t *)(self->recvBuf.base)+8);
    req->parameter.length=self->recvBuf.length-8;
    
    _pxprpc__prepareRequest(req);
    req->next_step(req);
    /*The packet buffer is owned by the request now (freed in _pxprpc__finishRequest).
      Clear it to avoid touching a freed buffer in later steps.*/
    self->recvBuf.base=NULL;
    self->recvBuf.length=0;
    _pxprpc__step1(self);
    pxprpc_refCount_add(self,-1);
}

static void _pxprpc__step1(struct _pxprpc__ServCo *self){
    if(self->exp.closed)return;
    self->exp.io->receive(self->exp.io,&self->recvBuf,(void (*)(void *))_pxprpc__step2,self);
}



const char *pxprpc_server_new(pxprpc_server_context *server_context,struct pxprpc_abstract_io *io1){
    struct _pxprpc__ServCo *ctx=(struct _pxprpc__ServCo *)pxprpc__malloc(sizeof(struct _pxprpc__ServCo));
    memset(ctx,0,sizeof(struct _pxprpc__ServCo));
    ctx->exp.io=io1;
    *server_context=ctx;
    ctx->refCount=1;
    return NULL;
}

const char* pxprpc_server_start(pxprpc_server_context server_context){
    struct _pxprpc__ServCo *ctx=(struct _pxprpc__ServCo *)server_context;
    _pxprpc__ServCoStart(ctx);
    return 0;
}

const char* pxprpc_server_delete(pxprpc_server_context *server_context){
    if(*server_context==NULL)return 0;
    struct _pxprpc__ServCo *ctx=(struct _pxprpc__ServCo *)*server_context;
    pxprpc_server_close(ctx);
    pxprpc_refCount_add(*server_context,-1);
    *server_context=NULL;
    return 0;
}

struct pxprpc_server_context_exports *pxprpc_server_get_exports(pxprpc_server_context context){
    struct _pxprpc__ServCo *self=(struct _pxprpc__ServCo *)context;
    return &self->exp;
}


const char *pxprpc_server_exports_apply(pxprpc_server_context context){
    return NULL;
}



#endif