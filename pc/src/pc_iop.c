/*
 * PC port: SIF (EE <-> IOP) — RPC, module loading, IOP heap.
 *
 * On the PS2 the game talks to the sound driver (SSD.IRX, src/audio), the
 * memory card, pad and CD drivers through SIF RPC. The sound driver runs for
 * real on a host IOP thread (pc_iop_kernel.c); the other drivers are host
 * code called directly, so their RPCs are stubs.
 */
#include "pc_platform.h"

/*
 * SIF RPC. EE-side servers (sceSifRegisterRpc + sceSifRpcLoop on a queue) are
 * real: a request posted to one wakes the thread that owns the queue, which
 * runs the server function in its own context, as the SDK's loop does. The
 * IOP sound driver (pc_iop_kernel.c, its own host thread) posts to them with
 * pc_sif_call_ee, so the queues are locked.
 * EE-side clients (sceSifCallRpc) of the sound driver (RPC 0x900) block the
 * calling EE thread until the IOP answered; every other RPC has no IOP module
 * and gets a zero reply at once.
 */
#include <pthread.h>

#include "pc_iop.h"

#define RSSD_RPC_IOP 0x900

typedef struct {
    unsigned int cmd;
    int size;
    const void *send;       /* request data (the IOP caller waits until it is served) */
    void *recv;
    int rsize;
    volatile int *done;
} PcSifRequest;

typedef struct {
    void *queue;            /* game sceSifQueueData * */
    int thread;
    PcSifRequest req[16];
    int head, tail;
} PcSifQueue;

typedef struct {
    unsigned int rpc_number;
    void *(*function)(unsigned int, void *, int);
    void *buffer;
    PcSifQueue *queue;
} PcSifServer;

static PcSifQueue pc_queues[8];
static PcSifServer pc_servers[16];
static pthread_mutex_t pc_sif_lock = PTHREAD_MUTEX_INITIALIZER;

extern int GetThreadId(void);
extern void SleepThread(void);
extern int iWakeupThread(int id);

static PcSifQueue *queue_for(void *queue, int create)
{
    int i;

    for (i = 0; i < 8; i++)
        if (pc_queues[i].queue == queue)
            return &pc_queues[i];
    if (!create)
        return NULL;
    for (i = 0; i < 8; i++)
        if (!pc_queues[i].queue) {
            pc_queues[i].queue = queue;
            return &pc_queues[i];
        }
    return NULL;
}

/* IOP -> EE server: queue a request for rpc_number and wake its thread. Any host thread. */
int pc_sif_call_ee(unsigned int rpc_number, unsigned int cmd, const void *send, int ssize, void *recv, int rsize,
                   volatile int *done)
{
    int i, ok = 0, thread = 0;

    pthread_mutex_lock(&pc_sif_lock);
    for (i = 0; i < 16; i++) {
        PcSifServer *s = &pc_servers[i];

        if (s->function && s->rpc_number == rpc_number && s->queue) {
            PcSifQueue *q = s->queue;
            PcSifRequest *r = &q->req[q->tail];

            if (((q->tail + 1) & 15) == q->head) {
                pc_log("sif: EE server 0x%x queue full, request %u dropped", rpc_number, cmd);
                break;
            }
            r->cmd = cmd;
            r->size = ssize;
            r->send = send;
            r->recv = recv;
            r->rsize = rsize;
            r->done = done;
            q->tail = (q->tail + 1) & 15;
            thread = q->thread;
            ok = 1;
            break;
        }
    }
    pthread_mutex_unlock(&pc_sif_lock);
    if (ok)
        iWakeupThread(thread);
    return ok;
}

void sceSifInitRpc(int mode) { (void)mode; }

/* sceSifClientData: +0x24 `server` must become non-NULL for bind loops to end;
 * the RPC number is kept at +0x20 (the SDK keeps it in the client's rpc header). */
int sceSifBindRpc(void *client, unsigned int rpc_number, int mode)
{
    (void)mode;
    if (rpc_number == RSSD_RPC_IOP && !pc_iop_wait_server(rpc_number))
        return -1;
    if (client) {
        ((unsigned int *)client)[8] = rpc_number;
        ((void **)client)[9] = client;
    }
    if (pc_trace)
        pc_log("sceSifBindRpc(0x%x)", rpc_number);
    return 0;
}

int sceSifCallRpc(void *client, int fno, unsigned int mode, void *send, int ssize, void *receive,
                  int rsize, void (*end_func)(void *), void *end_param)
{
    unsigned int rpc = client ? ((unsigned int *)client)[8] : 0;

    (void)mode;
    if (rpc == RSSD_RPC_IOP) {
        if (pc_trace)
            pc_log("rssd cmd 0x%x", fno);
        pc_iop_call(rpc, fno, send, ssize, receive, rsize);
    } else {
        PC_STUB("sif");
        if (pc_trace)
            pc_log("sceSifCallRpc(rpc 0x%x, fno %d): no host module, zero reply", rpc, fno);
        if (receive && rsize > 0 && receive != send)
            memset(receive, 0, rsize);
    }
    if (end_func)
        end_func(end_param);
    return 0;
}

int sceSifCheckStatRpc(void *client) { (void)client; return 0; }

void sceSifSetRpcQueue(void *queue, int thread_id)
{
    PcSifQueue *q;

    pthread_mutex_lock(&pc_sif_lock);
    q = queue_for(queue, 1);
    if (q)
        q->thread = thread_id;
    pthread_mutex_unlock(&pc_sif_lock);
}

void sceSifRegisterRpc(void *server, unsigned int rpc_number, void *(*function)(unsigned int, void *, int),
                       void *buffer, void *(*cfunction)(), void *cbuffer, void *queue)
{
    int i;

    (void)server; (void)cfunction; (void)cbuffer;
    pthread_mutex_lock(&pc_sif_lock);
    for (i = 0; i < 16; i++)
        if (!pc_servers[i].function) {
            pc_servers[i].rpc_number = rpc_number;
            pc_servers[i].buffer = buffer;
            pc_servers[i].queue = queue_for(queue, 1);
            pc_servers[i].function = function;
            break;
        }
    pthread_mutex_unlock(&pc_sif_lock);
}

void *sceSifRemoveRpc(void *sd, void *qd)
{
    (void)qd;
    (void)sd;
    return sd;
}

void sceSifRpcLoop(void *queue)
{
    PcSifQueue *q;
    int i;

    pthread_mutex_lock(&pc_sif_lock);
    q = queue_for(queue, 1);
    pthread_mutex_unlock(&pc_sif_lock);
    for (;;) {
        PcSifRequest r;
        PcSifServer *s = NULL;

        pthread_mutex_lock(&pc_sif_lock);
        while (q->head == q->tail) {
            pthread_mutex_unlock(&pc_sif_lock);
            SleepThread();
            pthread_mutex_lock(&pc_sif_lock);
        }
        r = q->req[q->head];
        q->head = (q->head + 1) & 15;
        for (i = 0; i < 16; i++)
            if (pc_servers[i].function && pc_servers[i].queue == q && pc_servers[i].rpc_number) {
                s = &pc_servers[i];
                break;
            }
        pthread_mutex_unlock(&pc_sif_lock);
        if (s) {
            void *ret;

            if (r.size > 0 && r.send)
                memcpy(s->buffer, r.send, r.size);
            ret = s->function(r.cmd, s->buffer, r.size);
            if (ret && r.recv && r.rsize > 0)
                memcpy(r.recv, ret, r.rsize);
        }
        if (r.done) {
            __atomic_store_n(r.done, 1, __ATOMIC_RELEASE);
            pc_iop_kick();
        }
    }
}

/* Polling loops (SsdSpuDmaCompleted) call this while they wait for the RPC
 * server thread; requests are served by that thread, so just let it run. */
extern void pc_kernel_yield(void);
void *sceSifGetNextRequest(void *queue) { (void)queue; pc_kernel_yield(); return NULL; }
void sceSifExecRequest(void *request) { (void)request; PC_STUB("sif"); }

/* The IOP modules are host code; loading the sound driver (SSD.IRX, then
 * RSSD.IRX) starts the IOP thread that runs both. */
int sceSifLoadModule(const char *path, int args_length, const char *args)
{
    (void)args_length; (void)args;
    pc_log("sceSifLoadModule(%s)", path ? path : "(null)");
    if (path && strstr(path, "SSD"))
        pc_iop_boot();
    return 1;
}
/* The game loads overlays with sceSifLoadElf("cdrom0:\\OVnn.OVL;1"). Every
 * overlay is already linked into the executable; "loading" one selects it for
 * the MAIN->overlay thunks and resets its data (pc_ovl_reset, link glue). */
void pc_ovl_reset(int overlay);

int sceSifLoadElf(const char *path, void *exec_data)
{
    const char *p = path ? strstr(path, "OV") : NULL;

    (void)exec_data;
    if (p && p[2] >= '0' && p[2] <= '9' && p[3] >= '0' && p[3] <= '9') {
        int ovl = (p[2] - '0') * 10 + (p[3] - '0');

        pc_log("overlay OV%02d", ovl);
        pc_ovl_reset(ovl);
        pc_ovl_current = ovl;
        return 0;
    }
    pc_log("sceSifLoadElf(%s): not an overlay", path ? path : "(null)");
    return -1;
}
int sceSifLoadFileReset(void) { PC_STUB("sif"); return 0; }
int sceSifRebootIop(const char *img_file) { (void)img_file; PC_STUB("sif"); return 1; }
int sceSifSyncIop(void) { PC_STUB("sif"); return 1; }

static unsigned char pc_iop_heap[2 << 20];
static unsigned int pc_iop_heap_top;

int sceSifInitIopHeap(void) { PC_STUB("sif"); return 0; }
int sceSifAllocIopHeap(int bytes)
{
    unsigned int at = (pc_iop_heap_top + 63) & ~63u;

    PC_STUB("sif");
    if (bytes < 0 || at + (unsigned int)bytes > sizeof(pc_iop_heap))
        return 0;
    pc_iop_heap_top = at + bytes;
    return (int)(uintptr_t)&pc_iop_heap[at];
}
int sceSifFreeIopHeap(void *buffer) { (void)buffer; PC_STUB("sif"); return 0; }
