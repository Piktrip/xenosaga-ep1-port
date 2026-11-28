/*
 * PC port: EE kernel calls (threads, semaphores, interrupts, caches).
 *
 * The EE kernel schedules threads by strict priority (lower number = higher
 * priority) with no time slicing: a thread runs until it blocks (WaitSema,
 * SleepThread) or a higher-priority thread becomes ready. That model maps onto
 * cooperative user-level threads, so every game thread here is a ucontext on a
 * host stack, and all of them run on the one host thread that called main().
 * Context switches happen only inside these kernel calls, so the game code
 * itself needs no locking.
 *
 * The stacks the game passes (0x1000 bytes carved from 0x1E5000..0x1F8000 in
 * xgl_thread.c) are far too small for host C with glibc's stdio, so they are
 * ignored and each thread gets a PC_THREAD_STACK host stack instead.
 *
 * "Interrupt" handlers (vsync, pc_device.c) run on the host device thread and
 * may only use the i* calls; those queue their effect and the game threads see
 * it at their next kernel call (pc_kernel_poll_interrupts).
 *
 * When every game thread is blocked the scheduler idles: it waits for the next
 * interrupt-side event and retries; after PC_DEADLOCK_SECONDS with no thread
 * ready it prints every thread's state and exits.
 */
#include <pthread.h>
#include <sys/mman.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

#include "pc_platform.h"

#define PC_MAX_SEMA 128
#define PC_MAX_THREAD 64
#define PC_THREAD_STACK (1u << 20)
/* The boot thread must rank below every game thread: xglThreadInitial relies
 * on each StartThread running the new thread at once (up to its first
 * xglSleep) before the rotation in xglThreadRotate begins. */
#define PC_MAIN_PRIORITY 127
#define PC_DEADLOCK_SECONDS 10

enum { TS_FREE, TS_DORMANT, TS_READY, TS_WAIT_SEMA, TS_SLEEP };

typedef struct {
    int state;
    int priority;
    void (*entry)(void *);
    void *arg;
    int wakeup_count;
    int wait_sema;
    unsigned int wait_seq;      /* FIFO order among a semaphore's waiters */
    unsigned int ready_seq;     /* FIFO order among equal-priority ready threads */
    void *stack;
    ucontext_t ctx;
} PcThread;

typedef struct {
    int used, count, max;
} PcSema;

static PcThread pc_thr[PC_MAX_THREAD];
static PcSema pc_sem[PC_MAX_SEMA];
static int pc_cur = 1;
static unsigned int pc_seq;

/* Interrupt-side requests, filled by the device thread, drained by game threads. */
static pthread_mutex_t pc_intr_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t pc_intr_cond = PTHREAD_COND_INITIALIZER;
static int pc_intr_signal[64];
static volatile int pc_intr_nsignal;
static int pc_intr_wakeup[64];
static volatile int pc_intr_nwakeup;

/* ee_thread_t / ee_sema_t as the SDK lays them out (all 32-bit fields). */
typedef struct {
    int status;
    void *func;
    void *stack;
    int stack_size;
    void *gp_reg;
    int initial_priority;
    int current_priority;
    unsigned int attr;
    unsigned int option;
} PcEeThread;

typedef struct {
    int count;
    int max_count;
    int init_count;
    int wait_threads;
    unsigned int attr;
    unsigned int option;
} PcEeSema;

static const char *state_name(int s)
{
    static const char *const n[] = { "free", "dormant", "ready", "wait-sema", "sleep" };
    return s >= 0 && s <= TS_SLEEP ? n[s] : "?";
}

__attribute__((constructor)) static void pc_kernel_init(void)
{
    pc_thr[1].state = TS_READY;
    pc_thr[1].priority = PC_MAIN_PRIORITY;
}

static void make_ready(int id)
{
    pc_thr[id].state = TS_READY;
    pc_thr[id].ready_seq = ++pc_seq;
}

static int pick_ready(void)
{
    int i, best = 0;

    for (i = 1; i < PC_MAX_THREAD; i++) {
        if (pc_thr[i].state != TS_READY)
            continue;
        if (!best || pc_thr[i].priority < pc_thr[best].priority ||
            (pc_thr[i].priority == pc_thr[best].priority && pc_thr[i].ready_seq < pc_thr[best].ready_seq))
            best = i;
    }
    return best;
}

static void dump_threads(const char *why)
{
    int i;

    pc_log("scheduler: %s", why);
    for (i = 1; i < PC_MAX_THREAD; i++) {
        if (pc_thr[i].state == TS_FREE)
            continue;
        pc_log("  thread %2d prio %2d %-9s entry %p sema %d wakeups %d%s", i, pc_thr[i].priority,
               state_name(pc_thr[i].state), (void *)pc_thr[i].entry, pc_thr[i].wait_sema,
               pc_thr[i].wakeup_count, i == pc_cur ? "  <- current" : "");
        /* a suspended thread: the code addresses on its stack, innermost first
         * (a heuristic backtrace; pc code has no frame pointers). addr2line them. */
        if (i != pc_cur && pc_thr[i].state != TS_DORMANT && pc_thr[i].stack) {
            extern char __executable_start[], etext[];
            uintptr_t lo = (uintptr_t)pc_thr[i].stack, hi = lo + PC_THREAD_STACK;
            uintptr_t sp = (uintptr_t)pc_thr[i].ctx.uc_mcontext.gregs[REG_ESP];
            char line[600];
            int n = snprintf(line, sizeof(line), "     stack:"), found = 0;

            for (; sp >= lo && sp + 4 <= hi && found < 24 && n < (int)sizeof(line) - 12; sp += 4) {
                uintptr_t v = *(uintptr_t *)sp;

                if (v >= (uintptr_t)__executable_start && v < (uintptr_t)etext) {
                    n += snprintf(line + n, sizeof(line) - n, " %#lx", (unsigned long)v);
                    found++;
                }
            }
            pc_log("%s", line);
        }
    }
}

static void sema_signal_one(int id);
static void thread_wakeup(int id);

/* Applies queued interrupt-side iSignalSema/iWakeupThread calls (game-thread context). */
static void pc_kernel_poll_interrupts(void)
{
    int sig[64], wak[64], ns, nw, i;

    if (!pc_intr_nsignal && !pc_intr_nwakeup)
        return;
    pthread_mutex_lock(&pc_intr_lock);
    ns = pc_intr_nsignal;
    nw = pc_intr_nwakeup;
    memcpy(sig, pc_intr_signal, sizeof(int) * ns);
    memcpy(wak, pc_intr_wakeup, sizeof(int) * nw);
    pc_intr_nsignal = pc_intr_nwakeup = 0;
    pthread_mutex_unlock(&pc_intr_lock);
    for (i = 0; i < ns; i++)
        sema_signal_one(sig[i]);
    for (i = 0; i < nw; i++)
        thread_wakeup(wak[i]);
}

/* Switches to the highest-priority ready thread (the current one may stay). */
static void reschedule(void)
{
    int next, prev;
    time_t idle_since = 0;

    for (;;) {
        pc_kernel_poll_interrupts();
        next = pick_ready();
        if (next)
            break;
        if (!idle_since)
            idle_since = time(NULL);
        else if (time(NULL) - idle_since >= PC_DEADLOCK_SECONDS) {
            dump_threads("every thread is blocked and no interrupt woke one: deadlock");
            exit(3);
        }
        {
            struct timespec ts;

            pthread_mutex_lock(&pc_intr_lock);
            clock_gettime(CLOCK_REALTIME, &ts);
            ts.tv_nsec += 20 * 1000000;
            if (ts.tv_nsec >= 1000000000) {
                ts.tv_sec++;
                ts.tv_nsec -= 1000000000;
            }
            if (!pc_intr_nsignal && !pc_intr_nwakeup)
                pthread_cond_timedwait(&pc_intr_cond, &pc_intr_lock, &ts);
            pthread_mutex_unlock(&pc_intr_lock);
        }
    }
    if (next == pc_cur)
        return;
    if (pc_thr[pc_cur].state == TS_READY && pc_thr[pc_cur].priority < pc_thr[next].priority)
        return;
    prev = pc_cur;
    pc_cur = next;
    if (pc_trace)
        pc_log("switch thread %d -> %d", prev, next);
    swapcontext(&pc_thr[prev].ctx, &pc_thr[next].ctx);
    /* back on prev: someone switched to us */
}

/* Lets a just-readied higher-priority thread run (EE kernel preemption point). */
static void preempt_check(void)
{
    int next = pick_ready();

    if (next && next != pc_cur && pc_thr[next].priority < pc_thr[pc_cur].priority) {
        /* the current thread stays ready but goes behind equal-priority peers */
        pc_thr[pc_cur].ready_seq = ++pc_seq;
        reschedule();
    }
}

static void thread_trampoline(void)
{
    PcThread *t = &pc_thr[pc_cur];

    t->entry(t->arg);
    pc_log("thread %d returned from its entry %p", pc_cur, (void *)t->entry);
    t->state = TS_DORMANT;
    reschedule();
    for (;;)
        pause();
}

/* ---- semaphores ---- */

int CreateSema(PcEeSema *sema)
{
    int i;

    for (i = 1; i < PC_MAX_SEMA; i++) {
        if (!pc_sem[i].used) {
            pc_sem[i].used = 1;
            pc_sem[i].count = sema ? sema->init_count : 0;
            pc_sem[i].max = sema && sema->max_count > 0 ? sema->max_count : 0x7fffffff;
            return i;
        }
    }
    pc_log("CreateSema: out of semaphores");
    return -1;
}

int DeleteSema(int id)
{
    int i;

    if (id <= 0 || id >= PC_MAX_SEMA || !pc_sem[id].used)
        return -1;
    pc_sem[id].used = 0;
    for (i = 1; i < PC_MAX_THREAD; i++)
        if (pc_thr[i].state == TS_WAIT_SEMA && pc_thr[i].wait_sema == id)
            make_ready(i);
    return id;
}

static void sema_signal_one(int id)
{
    int i, best = 0;

    if (id <= 0 || id >= PC_MAX_SEMA || !pc_sem[id].used)
        return;
    for (i = 1; i < PC_MAX_THREAD; i++)
        if (pc_thr[i].state == TS_WAIT_SEMA && pc_thr[i].wait_sema == id &&
            (!best || pc_thr[i].wait_seq < pc_thr[best].wait_seq))
            best = i;
    if (best) {
        pc_thr[best].wait_sema = 0;
        make_ready(best);
    } else if (pc_sem[id].count < pc_sem[id].max) {
        pc_sem[id].count++;
    }
}

int SignalSema(int id)
{
    if (id <= 0 || id >= PC_MAX_SEMA || !pc_sem[id].used)
        return -1;
    sema_signal_one(id);
    preempt_check();
    return id;
}

int WaitSema(int id)
{
    if (id <= 0 || id >= PC_MAX_SEMA || !pc_sem[id].used)
        return -1;
    pc_kernel_poll_interrupts();
    if (pc_sem[id].count > 0) {
        pc_sem[id].count--;
        return id;
    }
    pc_thr[pc_cur].state = TS_WAIT_SEMA;
    pc_thr[pc_cur].wait_sema = id;
    pc_thr[pc_cur].wait_seq = ++pc_seq;
    reschedule();
    return id;
}

int PollSema(int id)
{
    if (id <= 0 || id >= PC_MAX_SEMA || !pc_sem[id].used)
        return -1;
    pc_kernel_poll_interrupts();
    if (pc_sem[id].count > 0) {
        pc_sem[id].count--;
        return id;
    }
    return -419;    /* KE_SEMA_ZERO */
}

int iSignalSema(int id)
{
    pthread_mutex_lock(&pc_intr_lock);
    if (pc_intr_nsignal < 64)
        pc_intr_signal[pc_intr_nsignal++] = id;
    pthread_cond_broadcast(&pc_intr_cond);
    pthread_mutex_unlock(&pc_intr_lock);
    return id;
}

/* ---- threads ---- */

int CreateThread(PcEeThread *param)
{
    int i;

    if (!param || !param->func)
        return -1;
    for (i = 2; i < PC_MAX_THREAD; i++) {
        if (pc_thr[i].state == TS_FREE) {
            PcThread *t = &pc_thr[i];

            memset(t, 0, sizeof(*t));
            t->state = TS_DORMANT;
            t->entry = (void (*)(void *))param->func;
            t->priority = param->initial_priority;
            t->stack = mmap(NULL, PC_THREAD_STACK, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            if (t->stack == MAP_FAILED) {
                t->state = TS_FREE;
                return -1;
            }
            if (pc_trace)
                pc_log("CreateThread %d entry %p prio %d", i, param->func, t->priority);
            return i;
        }
    }
    pc_log("CreateThread: out of threads");
    return -1;
}

int StartThread(int id, void *args)
{
    PcThread *t;

    if (id <= 1 || id >= PC_MAX_THREAD || pc_thr[id].state != TS_DORMANT)
        return -1;
    t = &pc_thr[id];
    t->arg = args;
    getcontext(&t->ctx);
    t->ctx.uc_stack.ss_sp = t->stack;
    t->ctx.uc_stack.ss_size = PC_THREAD_STACK;
    t->ctx.uc_link = NULL;
    makecontext(&t->ctx, thread_trampoline, 0);
    make_ready(id);
    preempt_check();
    return id;
}

int ExitThread(void)
{
    pc_thr[pc_cur].state = TS_DORMANT;
    reschedule();
    return 0;
}

int DeleteThread(int id)
{
    if (id <= 1 || id >= PC_MAX_THREAD || pc_thr[id].state != TS_DORMANT)
        return -1;
    munmap(pc_thr[id].stack, PC_THREAD_STACK);
    pc_thr[id].state = TS_FREE;
    return id;
}

int TerminateThread(int id)
{
    if (id <= 1 || id >= PC_MAX_THREAD || id == pc_cur || pc_thr[id].state == TS_FREE)
        return -1;
    pc_thr[id].state = TS_DORMANT;
    return id;
}

int GetThreadId(void) { return pc_cur; }

int ChangeThreadPriority(int id, int priority)
{
    if (id == 0)
        id = pc_cur;
    if (id <= 0 || id >= PC_MAX_THREAD || pc_thr[id].state == TS_FREE)
        return -1;
    pc_thr[id].priority = priority;
    preempt_check();
    return 0;
}

int RotateThreadReadyQueue(int priority)
{
    (void)priority;
    pc_thr[pc_cur].ready_seq = ++pc_seq;
    reschedule();
    return 0;
}

void SleepThread(void)
{
    pc_kernel_poll_interrupts();
    if (pc_thr[pc_cur].wakeup_count > 0) {
        pc_thr[pc_cur].wakeup_count--;
        return;
    }
    pc_thr[pc_cur].state = TS_SLEEP;
    reschedule();
}

static void thread_wakeup(int id)
{
    if (id <= 0 || id >= PC_MAX_THREAD)
        return;
    if (pc_thr[id].state == TS_SLEEP)
        make_ready(id);
    else if (pc_thr[id].state != TS_FREE && pc_thr[id].state != TS_DORMANT)
        pc_thr[id].wakeup_count++;
}

int WakeupThread(int id)
{
    if (id <= 0 || id >= PC_MAX_THREAD || id == pc_cur || pc_thr[id].state == TS_FREE)
        return -1;
    thread_wakeup(id);
    preempt_check();
    return id;
}

int iWakeupThread(int id)
{
    pthread_mutex_lock(&pc_intr_lock);
    if (pc_intr_nwakeup < 64)
        pc_intr_wakeup[pc_intr_nwakeup++] = id;
    pthread_cond_broadcast(&pc_intr_cond);
    pthread_mutex_unlock(&pc_intr_lock);
    return id;
}

int CancelWakeupThread(int id)
{
    int n;

    if (id == 0)
        id = pc_cur;
    if (id <= 0 || id >= PC_MAX_THREAD)
        return -1;
    n = pc_thr[id].wakeup_count;
    pc_thr[id].wakeup_count = 0;
    return n;
}

/* A game thread that spins on hardware state calls this so others can run. */
void pc_kernel_yield(void)
{
    pc_kernel_poll_interrupts();
    preempt_check();
}

void pc_kernel_dump(void) { dump_threads("state dump"); }

int DIntr(void) { return 1; }
int EIntr(void) { return 1; }
void FlushCache(int mode) { (void)mode; }
void SyncDCache(void *start, void *end) { (void)start; (void)end; }

/* Wakeup from host "hardware" code running in game-thread context (SIF
 * delivery): like iWakeupThread, valid for the calling thread too. */
void pc_kernel_wakeup_any(int id)
{
    thread_wakeup(id);
    if (id != pc_cur)
        preempt_check();
}
