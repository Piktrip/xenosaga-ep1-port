/*
 * PC port: the IOP side -- the game's own sound driver (src/audio, SSD + RSSD)
 * running on a host thread, with the IOP kernel, timer and SIF it imports.
 *
 * The driver is compiled unchanged with every symbol prefixed iop_
 * (pc/configure.py), so its imports are the iop_* functions below and in
 * pc_spu2.c (libsd), and its names never clash with the EE side's.
 *
 * Model:
 *  - One host thread ("the IOP") owns every IOP thread, the timer and the
 *    SPU2. IOP threads are cooperative ucontexts with strict priorities (lower
 *    number = higher priority), like the IOP kernel without time slicing.
 *  - "Interrupt" handlers (hard timer, SPU2 DMA/IRQ) run on the scheduler's own
 *    context between thread switches, so CpuDisableIntr needs to do nothing.
 *  - Emulated time is the SPU2's 48 kHz sample clock (1 sample = 768 IOP
 *    cycles at 36.864 MHz). The loop advances it as fast as the audio device
 *    consumes samples (or by the wall clock without audio), firing the timer
 *    at its due sample.
 *  - EE -> IOP RPC: the calling EE thread blocks on an EE semaphore (other EE
 *    threads, including the EE RPC server, keep running); the IOP server
 *    thread runs the request and signals it.
 *  - IOP -> EE RPC: queued on the EE server (pc_iop.c); the IOP thread waits
 *    until the EE server function has run.
 */
#include <pthread.h>
#include <stdarg.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

#include "pc_platform.h"
#include "pc_iop.h"

#define IOP_MAX_THREAD 16
#define IOP_MAX_SEMA 32
#define IOP_STACK (256u * 1024)
#define IOP_MAX_QUEUE 4
#define IOP_MAX_SERVER 4

enum { IT_FREE, IT_DORMANT, IT_READY, IT_WAIT_SEMA, IT_SLEEP, IT_WAIT_EE };

typedef struct {
    int state, priority;
    int (*entry)(void *);
    void *arg;
    int wakeups, sema;
    unsigned int seq;
    volatile int *wait_flag;
    void *stack;
    ucontext_t ctx;
} IopThread;

static IopThread it[IOP_MAX_THREAD];
static struct { int used, count, max; } isem[IOP_MAX_SEMA];
static int icur;                /* running IOP thread; 0 = scheduler / interrupt context */
static ucontext_t isched;
static unsigned int iseq;

uint64_t pc_iop_samples;        /* emulated time, 48 kHz samples since boot */

/* ---- EE <-> IOP plumbing ---- */
static pthread_mutex_t iop_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t iop_cond = PTHREAD_COND_INITIALIZER;
static PcIopCall *mail_head, *mail_tail;    /* EE -> IOP requests not yet queued on a server */
static volatile int iop_kicked;

typedef struct {
    void *queue;                /* the driver's SifRpcQueueData */
    int thread;
    PcIopCall *head, *tail;
} IopQueue;

typedef struct {
    unsigned int id;
    void *(*function)(int, void *, int);
    void *buffer;
    IopQueue *queue;
} IopServer;

static IopQueue iq[IOP_MAX_QUEUE];
static IopServer isrv[IOP_MAX_SERVER];
static volatile unsigned int iop_registered[IOP_MAX_SERVER];
static int iop_booted;

void pc_iop_kick(void)
{
    pthread_mutex_lock(&iop_lock);
    iop_kicked = 1;
    pthread_cond_broadcast(&iop_cond);
    pthread_mutex_unlock(&iop_lock);
}

/* ---- scheduler ---- */

static void make_ready(int id)
{
    it[id].state = IT_READY;
    it[id].seq = ++iseq;
}

static int pick_ready(void)
{
    int i, best = 0;

    for (i = 1; i < IOP_MAX_THREAD; i++) {
        if (it[i].state == IT_WAIT_EE && *it[i].wait_flag)
            make_ready(i);
        if (it[i].state != IT_READY)
            continue;
        if (!best || it[i].priority < it[best].priority ||
            (it[i].priority == it[best].priority && it[i].seq < it[best].seq))
            best = i;
    }
    return best;
}

/* Runs IOP threads until every one is blocked (scheduler context only). */
static void run_threads(void)
{
    int n;

    while ((n = pick_ready()) != 0) {
        icur = n;
        swapcontext(&isched, &it[n].ctx);
        icur = 0;
    }
}

/* Current thread gives the CPU back to the scheduler (its state says why). */
static void block(void)
{
    if (!icur) {
        pc_log("iop: blocking call from interrupt context ignored");
        return;
    }
    swapcontext(&it[icur].ctx, &isched);
}

/* A just-readied thread outranks the running one: let it run (IOP preemption). */
static void preempt_check(int id)
{
    if (icur && id > 0 && it[id].state == IT_READY && it[id].priority < it[icur].priority)
        block();        /* stays IT_READY with its old seq: first among its peers */
}

static void trampoline(void)
{
    IopThread *t = &it[icur];

    t->entry(t->arg);
    t->state = IT_DORMANT;
    block();
}

/* ---- IOP kernel: threads ---- */

typedef struct {
    unsigned int attributes, option;
    int (*entry)(void *);
    int stackSize, priority;
    unsigned int reserved;
} IopThreadParam;

int iop_CreateThread(IopThreadParam *p)
{
    int i;

    for (i = 1; i < IOP_MAX_THREAD; i++)
        if (it[i].state == IT_FREE) {
            memset(&it[i], 0, sizeof(it[i]));
            it[i].state = IT_DORMANT;
            it[i].entry = p->entry;
            it[i].priority = p->priority;
            it[i].stack = malloc(IOP_STACK);
            return i;
        }
    pc_log("iop: out of threads");
    return -1;
}

int iop_StartThread(int id, void *arg)
{
    if (id <= 0 || id >= IOP_MAX_THREAD || it[id].state != IT_DORMANT)
        return -1;
    it[id].arg = arg;
    getcontext(&it[id].ctx);
    it[id].ctx.uc_stack.ss_sp = it[id].stack;
    it[id].ctx.uc_stack.ss_size = IOP_STACK;
    it[id].ctx.uc_link = NULL;
    makecontext(&it[id].ctx, trampoline, 0);
    make_ready(id);
    preempt_check(id);
    return 0;
}

int iop_GetThreadId(void) { return icur; }

int iop_SleepThread(void)
{
    if (it[icur].wakeups > 0) {
        it[icur].wakeups--;
        return 0;
    }
    it[icur].state = IT_SLEEP;
    block();
    return 0;
}

int iop_iWakeupThread(int id)
{
    if (id <= 0 || id >= IOP_MAX_THREAD || it[id].state == IT_FREE || it[id].state == IT_DORMANT)
        return -1;
    if (it[id].state == IT_SLEEP)
        make_ready(id);
    else
        it[id].wakeups++;
    return 0;
}

int iop_WakeupThread(int id)
{
    int r = iop_iWakeupThread(id);

    preempt_check(id);
    return r;
}

/* ---- semaphores ---- */

typedef struct {
    unsigned int attributes, option;
    int initialCount, maximumCount;
} IopSemaParam;

int iop_CreateSema(IopSemaParam *p)
{
    int i;

    for (i = 1; i < IOP_MAX_SEMA; i++)
        if (!isem[i].used) {
            isem[i].used = 1;
            isem[i].count = p->initialCount;
            isem[i].max = p->maximumCount > 0 ? p->maximumCount : 0x7fffffff;
            return i;
        }
    pc_log("iop: out of semaphores");
    return -1;
}

int iop_WaitSema(int id)
{
    if (id <= 0 || id >= IOP_MAX_SEMA || !isem[id].used)
        return -1;
    if (isem[id].count > 0) {
        isem[id].count--;
        return 0;
    }
    it[icur].state = IT_WAIT_SEMA;
    it[icur].sema = id;
    it[icur].seq = ++iseq;
    block();
    return 0;
}

/* Hands the count to the longest waiter (FIFO), else increments it. Returns the readied thread. */
static int sema_signal(int id)
{
    int i, best = 0;

    if (id <= 0 || id >= IOP_MAX_SEMA || !isem[id].used)
        return -1;
    for (i = 1; i < IOP_MAX_THREAD; i++)
        if (it[i].state == IT_WAIT_SEMA && it[i].sema == id && (!best || it[i].seq < it[best].seq))
            best = i;
    if (best)
        make_ready(best);
    else if (isem[id].count < isem[id].max)
        isem[id].count++;
    return best;
}

int iop_iSignalSema(int id) { return sema_signal(id) < 0 ? -1 : 0; }

int iop_SignalSema(int id)
{
    int t = sema_signal(id);

    if (t < 0)
        return -1;
    preempt_check(t);
    return 0;
}

/* ---- interrupts, memory, misc ---- */

void iop_CpuDisableIntr(void) {}
void iop_CpuEnableIntr(void) {}
int iop_EnableIntr(int n) { (void)n; return 0; }
int iop_DisableIntr(int n, int *prev) { (void)n; if (prev) *prev = 1; return 0; }

void *iop_AllocSysMemory(int mode, unsigned int size, void *address)
{
    void *p = NULL;

    (void)mode; (void)address;
    if (posix_memalign(&p, 64, (size + 63) & ~63u) != 0)
        return NULL;
    memset(p, 0, size);
    return p;
}

int iop_FreeSysMemory(void *p) { free(p); return 0; }
int iop_QueryMaxFreeMemSize(void) { return 0x100000; }
int iop_RegisterLibraryEntries(void *library) { (void)library; return 0; }

static void iop_vlog(const char *fmt, va_list ap)
{
    static char line[512];
    static int len;
    char buf[1024];
    int i, n = vsnprintf(buf, sizeof(buf), fmt, ap);

    if (n > (int)sizeof(buf) - 1)
        n = sizeof(buf) - 1;
    for (i = 0; i < n; i++) {             /* line-buffer so IOP prints read as whole lines */
        if (buf[i] == '\n' || len == (int)sizeof(line) - 1) {
            line[len] = 0;
            pc_log("iop: %s", line);
            len = 0;
            if (buf[i] == '\n')
                continue;
        }
        line[len++] = buf[i];
    }
}

int iop_printf(const char *fmt, ...) { va_list ap; va_start(ap, fmt); iop_vlog(fmt, ap); va_end(ap); return 0; }
int iop_Kprintf(const char *fmt, ...) { va_list ap; va_start(ap, fmt); iop_vlog(fmt, ap); va_end(ap); return 0; }

int iop_sprintf(char *out, const char *fmt, ...)
{
    va_list ap;
    int n;

    va_start(ap, fmt);
    n = vsprintf(out, fmt, ap);
    va_end(ap);
    return n;
}

/* The export table of SSD.IRX (asm in the retail module); never read here. */
int iop_ssd_entry;

/* ---- hard timer (SSD's 2 ms tick) ---- */

typedef unsigned int (*IopTimerHandler)(void *);
typedef struct { unsigned int low, high; } IopSysClock;

static struct {
    int allocated, running;
    unsigned int interval;
    IopTimerHandler handler;
    void *data;
    uint64_t due;           /* IOP cycles */
} itimer[4];

#define IOP_CYCLES_PER_SAMPLE 768u      /* 36.864 MHz / 48 kHz */

static uint64_t iop_cycles(void) { return pc_iop_samples * IOP_CYCLES_PER_SAMPLE; }

void iop_USec2SysClock(unsigned int usec, IopSysClock *clock)
{
    uint64_t c = (uint64_t)usec * 36864 / 1000;

    clock->low = (unsigned int)c;
    clock->high = (unsigned int)(c >> 32);
}

int iop_AllocHardTimer(int source, int size, int prescale)
{
    int i;

    (void)source; (void)size; (void)prescale;
    for (i = 1; i < 4; i++)
        if (!itimer[i].allocated) {
            memset(&itimer[i], 0, sizeof(itimer[i]));
            itimer[i].allocated = 1;
            return i;
        }
    return -1;
}

int iop_SetTimerHandler(int t, unsigned int interval, IopTimerHandler handler, void *data)
{
    if (t <= 0 || t >= 4)
        return -1;
    itimer[t].interval = interval;
    itimer[t].handler = handler;
    itimer[t].data = data;
    return 0;
}

int iop_SetupHardTimer(int t, int source, int mode, int prescale) { (void)t; (void)source; (void)mode; (void)prescale; return 0; }

int iop_StartHardTimer(int t)
{
    if (t <= 0 || t >= 4 || !itimer[t].interval)
        return -1;
    itimer[t].running = 1;
    itimer[t].due = iop_cycles() + itimer[t].interval;
    return 0;
}

int iop_StopHardTimer(int t)
{
    if (t <= 0 || t >= 4)
        return -1;
    itimer[t].running = 0;
    return 0;
}

unsigned int iop_GetTimerCounter(int t) { (void)t; return (unsigned int)iop_cycles(); }

/* Earliest timer deadline in samples (UINT64_MAX if none). */
static uint64_t timer_next_sample(void)
{
    uint64_t best = UINT64_MAX;
    int i;

    for (i = 1; i < 4; i++)
        if (itimer[i].running) {
            uint64_t s = (itimer[i].due + IOP_CYCLES_PER_SAMPLE - 1) / IOP_CYCLES_PER_SAMPLE;

            if (s < best)
                best = s;
        }
    return best;
}

/* Runs the handlers whose deadline has passed; a handler returns its next interval (0 stops it). */
static void timer_fire(void)
{
    uint64_t now = iop_cycles();
    int i;

    for (i = 1; i < 4; i++)
        while (itimer[i].running && itimer[i].due <= now) {
            unsigned int next = itimer[i].handler ? itimer[i].handler(itimer[i].data) : itimer[i].interval;

            if (!next) {
                itimer[i].running = 0;
                break;
            }
            itimer[i].due += next;
        }
}

/* ---- SIF RPC, IOP side ---- */

typedef struct { unsigned int opaque[9]; void *server; } IopRpcClient;

int iop_sceSifCheckInit(void) { return 1; }
void iop_sceSifInit(void) {}
void iop_sceSifInitRpc(int mode) { (void)mode; }

static IopQueue *iop_queue(void *queue, int create)
{
    int i;

    for (i = 0; i < IOP_MAX_QUEUE; i++)
        if (iq[i].queue == queue)
            return &iq[i];
    if (create)
        for (i = 0; i < IOP_MAX_QUEUE; i++)
            if (!iq[i].queue) {
                iq[i].queue = queue;
                return &iq[i];
            }
    return NULL;
}

void iop_sceSifSetRpcQueue(void *queue, int thread)
{
    IopQueue *q = iop_queue(queue, 1);

    if (q)
        q->thread = thread;
}

void iop_sceSifRegisterRpc(void *server, unsigned int id, void *(*function)(int, void *, int), void *buffer,
                           void *cfunction, void *cbuffer, void *queue)
{
    int i;

    (void)server; (void)cfunction; (void)cbuffer;
    for (i = 0; i < IOP_MAX_SERVER; i++)
        if (!isrv[i].function) {
            isrv[i].id = id;
            isrv[i].function = function;
            isrv[i].buffer = buffer;
            isrv[i].queue = iop_queue(queue, 1);
            __atomic_store_n(&iop_registered[i], id, __ATOMIC_RELEASE);
            return;
        }
}

/* Serves requests queued for this queue on its own thread, like the SDK loop. */
void iop_sceSifRpcLoop(void *queue)
{
    IopQueue *q = iop_queue(queue, 1);

    for (;;) {
        PcIopCall *c = q->head;
        int i;

        if (!c) {
            iop_SleepThread();
            continue;
        }
        q->head = c->next;
        if (!q->head)
            q->tail = NULL;
        for (i = 0; i < IOP_MAX_SERVER; i++) {
            IopServer *s = &isrv[i];

            if (s->function && s->queue == q && s->id == c->rpc) {
                void *ret;

                if (c->ssize > 0)
                    memcpy(s->buffer, c->send, c->ssize);
                ret = s->function(c->fno, s->buffer, c->ssize);
                if (ret && c->recv && c->rsize > 0)
                    memcpy(c->recv, ret, c->rsize);
                break;
            }
        }
        pc_iop_call_done(c);
    }
}

int iop_sceSifBindRpc(IopRpcClient *client, unsigned int id, int mode)
{
    (void)mode;
    client->opaque[0] = id;
    client->server = client;    /* the EE server registered before it sent INIT */
    return 0;
}

int iop_sceSifCheckStatRpc(IopRpcClient *client) { (void)client; return 0; }

int iop_sceSifCallRpc(IopRpcClient *client, int cmd, int mode, void *send, int ssize, void *recv, int rsize,
                      void (*callback)(void *), void *arg)
{
    volatile int done = 0;

    (void)mode;
    if (!pc_sif_call_ee(client->opaque[0], cmd, send, ssize, recv, rsize, &done)) {
        pc_log("iop: no EE server for RPC 0x%x (cmd %d)", client->opaque[0], cmd);
        return -1;
    }
    if (icur) {
        it[icur].state = IT_WAIT_EE;
        it[icur].wait_flag = &done;
        block();
    } else {
        while (!__atomic_load_n(&done, __ATOMIC_ACQUIRE))
            usleep(100);
    }
    if (callback)
        callback(arg);
    return 0;
}

/* ---- the IOP host thread ---- */

extern int iop_SsdStart(int argc, char **argv);
extern int iop_start(void);

/* Moves requests posted by EE threads onto their server's queue and wakes it. */
static void drain_mail(void)
{
    PcIopCall *c;

    pthread_mutex_lock(&iop_lock);
    c = mail_head;
    mail_head = mail_tail = NULL;
    iop_kicked = 0;
    pthread_mutex_unlock(&iop_lock);
    while (c) {
        PcIopCall *next = c->next;
        int i;

        c->next = NULL;
        for (i = 0; i < IOP_MAX_SERVER; i++)
            if (isrv[i].function && isrv[i].id == c->rpc)
                break;
        if (i == IOP_MAX_SERVER) {
            pc_log("iop: no server for RPC 0x%x", c->rpc);
            pc_iop_call_done(c);
        } else {
            IopQueue *q = isrv[i].queue;

            if (q->tail)
                q->tail->next = c;
            else
                q->head = c;
            q->tail = c;
            iop_iWakeupThread(q->thread);
        }
        c = next;
    }
}

/* Everything that can make IOP threads runnable, then run them. */
static void settle(void)
{
    int round;

    for (round = 0; round < 64; round++) {
        drain_mail();
        pc_spu2_interrupts();
        run_threads();
        if (!iop_kicked && !pc_spu2_interrupt_pending())
            break;
    }
}

static void *iop_main(void *unused)
{
    (void)unused;
    pc_spu2_open();
    iop_SsdStart(0, NULL);
    iop_start();
    for (;;) {
        uint64_t target;

        if (getenv("XENO_PC_AUDIO_STATS")) {   /* how long since the last top-up */
            static struct timespec last;
            struct timespec now;
            double gap;

            clock_gettime(CLOCK_MONOTONIC, &now);
            gap = (now.tv_sec - last.tv_sec) * 1e3 + (now.tv_nsec - last.tv_nsec) / 1e6;
            if (last.tv_sec && gap > 20)
                pc_log("iop: thread stalled %.1f ms at sample %llu", gap, (unsigned long long)pc_iop_samples);
            last = now;
        }
        settle();
        target = pc_iop_samples + pc_spu2_wanted();
        while (pc_iop_samples < target) {
            uint64_t end = pc_iop_samples + 64, t = timer_next_sample();

            if (end > target)
                end = target;
            if (t < end)
                end = t > pc_iop_samples ? t : pc_iop_samples + 1;
            pc_spu2_run((int)(end - pc_iop_samples));
            pc_iop_samples = end;
            timer_fire();
            settle();
        }
        pthread_mutex_lock(&iop_lock);
        if (!iop_kicked) {
            struct timespec ts;

            clock_gettime(CLOCK_REALTIME, &ts);
            ts.tv_nsec += 1000000;
            if (ts.tv_nsec >= 1000000000) {
                ts.tv_sec++;
                ts.tv_nsec -= 1000000000;
            }
            pthread_cond_timedwait(&iop_cond, &iop_lock, &ts);
        }
        pthread_mutex_unlock(&iop_lock);
    }
    return NULL;
}

/* Starts the IOP (SSD + RSSD modules) once; called when the game loads them. */
void pc_iop_boot(void)
{
    pthread_t th;

    if (iop_booted)
        return;
    iop_booted = 1;
    if (pthread_create(&th, NULL, iop_main, NULL) != 0) {
        pc_log("iop: cannot start the IOP thread");
        return;
    }
    pthread_detach(th);
    pc_log("iop: sound driver (SSD/RSSD from src/audio) started");
}

/* EE side: waits (host-blocking, boot only) until an IOP server is registered. */
int pc_iop_wait_server(unsigned int id)
{
    int tries, i;

    pc_iop_boot();
    for (tries = 0; tries < 3000; tries++) {
        for (i = 0; i < IOP_MAX_SERVER; i++)
            if (__atomic_load_n(&iop_registered[i], __ATOMIC_ACQUIRE) == id)
                return 1;
        usleep(1000);
    }
    pc_log("iop: RPC server 0x%x never registered", id);
    return 0;
}

/* ---- EE side of EE -> IOP calls ---- */

extern int CreateSema(void *param);
extern int WaitSema(int id);
extern int iSignalSema(int id);

static int ee_sema_pool[16], ee_sema_busy[16];

static int ee_sema_get(void)
{
    int i;

    for (i = 0; i < 16; i++)
        if (!ee_sema_busy[i]) {
            if (!ee_sema_pool[i]) {
                int param[6] = { 0, 1, 0, 0, 0, 0 };    /* count, max_count, init_count, ... */

                ee_sema_pool[i] = CreateSema(param);
            }
            ee_sema_busy[i] = 1;
            return i;
        }
    return -1;
}

/* Runs fno on IOP server rpc from an EE thread; returns when the IOP replied. */
int pc_iop_call(unsigned int rpc, int fno, void *send, int ssize, void *recv, int rsize)
{
    PcIopCall c;
    int slot = ee_sema_get();

    if (slot < 0) {
        pc_log("iop: too many EE calls in flight");
        return -1;
    }
    memset(&c, 0, sizeof(c));
    c.rpc = rpc;
    c.fno = fno;
    c.send = send;
    c.ssize = ssize;
    c.recv = recv;
    c.rsize = rsize;
    c.ee_sema = ee_sema_pool[slot];
    pthread_mutex_lock(&iop_lock);
    if (mail_tail)
        mail_tail->next = &c;
    else
        mail_head = &c;
    mail_tail = &c;
    iop_kicked = 1;
    pthread_cond_broadcast(&iop_cond);
    pthread_mutex_unlock(&iop_lock);
    WaitSema(c.ee_sema);
    ee_sema_busy[slot] = 0;
    return 0;
}

/* IOP side: the request is answered; wake the EE thread waiting in pc_iop_call. */
void pc_iop_call_done(PcIopCall *c)
{
    iSignalSema(c->ee_sema);
}
