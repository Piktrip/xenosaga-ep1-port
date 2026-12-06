/*
 * PC port: core runtime state, logging, newlib odds and ends.
 */
#include <stdarg.h>
#include <time.h>
#include <stdlib.h>

#include "pc_platform.h"
#include "pc_lang.h"

PcVu0 pc_vu0 __attribute__((aligned(16)));
int pc_trace;
/* OV02 (logo/title) is resident at boot: xglCdInitial sets loaded_overlay = 2. */
int pc_ovl_current = 2;

/* EE global pointer: only its address is taken (thread creation). */
int _gp;

/* newlib's struct _reent as the game sees it (ov11 mini_g.c): +0xC stderr. */
static struct {
    unsigned char unmodeled_00[0xC];
    void *stderr_file;
} pc_reent;
void *pcgame_impure_ptr = &pc_reent;

__attribute__((constructor)) static void pc_core_init(void)
{
    const char *t = getenv("XENO_PC_TRACE");

    pc_trace = t && *t && *t != '0';
    pc_vu0.vf[0][3] = 1.0f;
    pc_reent.stderr_file = stderr;
    setvbuf(stdout, NULL, _IOLBF, 0);   /* game printf lines in order with [pc] logs, even in a pipe */
    pc_log("Xenosaga Episode I PC port (step 2 build): platform layer up, game main() next");
}

/* XENO_PC_TIMING_LOG=1: every log line starts with the wall-clock
 * milliseconds and the emulated vsync count, "@ms/vsync" (test tool: the
 * event scripts' subtitles, voice streams and movies are logged too, see
 * msg_init.c, sound.c, pc_movie.c, and so are frame hitches). */
int pc_timing_log = -1;
unsigned int pc_vsync_counter(void) __attribute__((weak));

int pc_timing_log_on(void)
{
    if (pc_timing_log < 0)
        pc_timing_log = getenv("XENO_PC_TIMING_LOG") && *getenv("XENO_PC_TIMING_LOG") == '1';
    return pc_timing_log;
}

void pc_log(const char *fmt, ...)
{
    va_list ap;

    va_start(ap, fmt);
    fputs("[pc] ", stderr);
    if (pc_timing_log_on()) {
        struct timespec t;

        clock_gettime(CLOCK_MONOTONIC, &t);
        fprintf(stderr, "@%llu/%u ", (unsigned long long)t.tv_sec * 1000 + t.tv_nsec / 1000000,
                pc_vsync_counter ? pc_vsync_counter() : 0);
    }
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
}

void pc_stub_hit(const char *subsystem, const char *func, int *once)
{
    if (pc_trace || !*once)
        fprintf(stderr, "[pc stub] %s: %s\n", subsystem, func);
    *once = 1;
}

void pc_ps2_break(const char *where)
{
    pc_log("game asm `break` (debug trap) at %s", where);
}

void pc_ps2_untranslated(const char *file, int line)
{
    pc_log("untranslated inline asm reached: %s:%d", file, line);
}

const char *pc_game_dir(void)
{
    const char *d = getenv("XENO_GAME_DIR");

    return d && *d ? d : "game/extracted-iso";
}

const char *pc_iso_path(void)
{
    const char *p = getenv("XENO_ISO");

    return p && *p ? p : "game/disc.iso";
}

/* ---- newlib functions glibc lacks, or that take newlib's FILE ---- */

char *strlwr(char *s)
{
    char *p;

    for (p = s; *p; p++)
        if (*p >= 'A' && *p <= 'Z')
            *p += 'a' - 'A';
    return s;
}

int pcgame_vfprintf(void *stream, const char *format, va_list args)
{
    (void)stream;           /* newlib FILE *: always stderr in the game */
    return vfprintf(stderr, format, args);
}

/* ---- diagnostics: SIGUSR1 (or XENO_PC_DUMP_AFTER=<seconds>) prints the
 * scheduler state and a raw backtrace of the running game thread; feed the
 * addresses to `addr2line -fe build-pc/xenosaga`. ---- */
#include <execinfo.h>
#include <signal.h>
#include <unistd.h>

void pc_kernel_dump(void);
static void pc_prof_write_now(void);
void pc_fpu_init(void);

static void pc_dump_signal(int sig)
{
    void *frames[32];
    int n = backtrace(frames, 32), i;

    (void)sig;
    pc_kernel_dump();
    fputs("[pc] backtrace:", stderr);
    for (i = 0; i < n; i++)
        fprintf(stderr, " %p", frames[i]);
    fputc('\n', stderr);
    if (sig == SIGALRM) {
        if (getenv("XENO_PC_PROFILE"))
            pc_prof_write_now();
        _exit(4);
    }
}

/* Crash report: what faulted (the instruction and address), a symbolized
 * backtrace of the crashing host thread (addr2line on our own executable),
 * then every game thread's state. Then the default action (core dump). */
#include <sys/wait.h>
#include <ucontext.h>

static void pc_crash_symbolize(void *const *frames, int n)
{
    char exe[64], args[40][24];
    char *argv[44];
    int i, k = 0;
    pid_t pid;

    snprintf(exe, sizeof(exe), "/proc/%d/exe", (int)getppid() == 0 ? 0 : (int)getpid());
    argv[k++] = "addr2line";
    argv[k++] = "-f";
    argv[k++] = "-p";
    argv[k++] = "-e";
    argv[k++] = exe;
    for (i = 0; i < n && i < 38; i++) {
        snprintf(args[i], sizeof(args[i]), "%p", frames[i]);
        argv[k++] = args[i];
    }
    argv[k] = NULL;
    pid = fork();
    if (pid == 0) {
        dup2(2, 1);
        execvp("addr2line", argv);
        _exit(127);
    }
    if (pid > 0)
        waitpid(pid, NULL, 0);
}

static void pc_crash_signal(int sig, siginfo_t *info, void *uc_)
{
    ucontext_t *uc = uc_;
    void *frames[40];
    int n, i;

    signal(sig, SIG_DFL);
    fprintf(stderr, "\n[pc] *** crash: signal %d (%s) at address %p, instruction %p (host thread %ld) ***\n",
            sig, strsignal(sig), info->si_addr, (void *)uc->uc_mcontext.gregs[REG_EIP], (long)gettid());
    frames[0] = (void *)uc->uc_mcontext.gregs[REG_EIP];
    n = backtrace(frames + 1, 39) + 1;
    fputs("[pc] backtrace:", stderr);
    for (i = 0; i < n; i++)
        fprintf(stderr, " %p", frames[i]);
    fputc('\n', stderr);
    pc_crash_symbolize(frames, n);
    pc_kernel_dump();
    fflush(stderr);
    raise(sig);
}

__attribute__((constructor)) static void pc_diag_init(void)
{
    const char *after = getenv("XENO_PC_DUMP_AFTER");
    static char altstack[64 * 1024];
    stack_t ss = { .ss_sp = altstack, .ss_size = sizeof(altstack) };
    struct sigaction sa;
    int crash_signals[] = { SIGSEGV, SIGBUS, SIGFPE, SIGILL, SIGABRT };
    unsigned i;

    sigaltstack(&ss, NULL);
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = pc_crash_signal;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    for (i = 0; i < sizeof(crash_signals) / sizeof(crash_signals[0]); i++)
        sigaction(crash_signals[i], &sa, NULL);
    signal(SIGUSR1, pc_dump_signal);
    if (after && atoi(after) > 0) {
        signal(SIGALRM, pc_dump_signal);
        alarm(atoi(after));
    }
    pc_fpu_init();      /* PS2 float rules on this (the game's) thread: pc_fpu.c */
}

/* ---- writable read-only data ----
 * The PS2 has no memory protection, and the game writes into some of its const
 * data (the menu recolours the "Sort" hint string in place, for one). Make the
 * executable's non-code segments (.rodata, .eh_frame, RELRO) writable, as the
 * EE saw them. */
#include <link.h>
#include <sys/mman.h>

static int pc_rodata_unprotect(struct dl_phdr_info *info, size_t size, void *arg)
{
    int i;

    (void)size;
    (void)arg;
    for (i = 0; i < info->dlpi_phnum; i++) {
        const ElfW(Phdr) *ph = &info->dlpi_phdr[i];
        uintptr_t start, end;
        long page = sysconf(_SC_PAGESIZE);

        if ((ph->p_type != PT_LOAD && ph->p_type != PT_GNU_RELRO) || (ph->p_flags & PF_X))
            continue;
        start = (info->dlpi_addr + ph->p_vaddr) & ~(uintptr_t)(page - 1);
        end = (info->dlpi_addr + ph->p_vaddr + ph->p_memsz + page - 1) & ~(uintptr_t)(page - 1);
        if (mprotect((void *)start, end - start, PROT_READ | PROT_WRITE) != 0)
            pc_log("could not make %#lx-%#lx writable", (unsigned long)start, (unsigned long)end);
    }
    return 1;                      /* the first object is the executable itself */
}

__attribute__((constructor)) static void pc_rodata_init(void)
{
    dl_iterate_phdr(pc_rodata_unprotect, NULL);
}

/* ---- overlay data reset ----
 * On the PS2 loading an overlay rewrites its .data and clears its .bss. The PC
 * executable keeps every overlay resident, so the first snapshot of each
 * overlay's data (taken before main) is copied back, and its bss cleared,
 * whenever the game loads that overlay again. */
#define PC_OVL_SECTIONS(X) X(ov01, 1) X(ov02, 2) X(ov10, 10) X(ov11, 11) X(ov12, 12)
#define PC_OVL_DECL(u, n) \
    extern char __start_pc_##u##_data[] __attribute__((weak)), __stop_pc_##u##_data[] __attribute__((weak)); \
    extern char __start_pc_##u##_bss[] __attribute__((weak)), __stop_pc_##u##_bss[] __attribute__((weak));
PC_OVL_SECTIONS(PC_OVL_DECL)

static struct { int id; char *data, *data_end, *bss, *bss_end, *snapshot; } pc_ovl[5];

__attribute__((constructor)) static void pc_ovl_snapshot(void)
{
    int i = 0;

    /* Reloading an overlay must restore the translated data, not the original. */
    pc_lang_init();

#define PC_OVL_INIT(u, n) \
    pc_ovl[i].id = n; \
    pc_ovl[i].data = __start_pc_##u##_data; pc_ovl[i].data_end = __stop_pc_##u##_data; \
    pc_ovl[i].bss = __start_pc_##u##_bss; pc_ovl[i].bss_end = __stop_pc_##u##_bss; \
    i++;
    PC_OVL_SECTIONS(PC_OVL_INIT)
    for (i = 0; i < 5; i++) {
        size_t n = pc_ovl[i].data ? (size_t)(pc_ovl[i].data_end - pc_ovl[i].data) : 0;

        if (n && (pc_ovl[i].snapshot = malloc(n)) != NULL)
            memcpy(pc_ovl[i].snapshot, pc_ovl[i].data, n);
    }
}

void pc_ovl_reset(int overlay)
{
    int i;

    for (i = 0; i < 5; i++) {
        if (pc_ovl[i].id != overlay)
            continue;
        if (pc_ovl[i].snapshot)
            memcpy(pc_ovl[i].data, pc_ovl[i].snapshot, pc_ovl[i].data_end - pc_ovl[i].data);
        if (pc_ovl[i].bss)
            memset(pc_ovl[i].bss, 0, pc_ovl[i].bss_end - pc_ovl[i].bss);
        return;
    }
}

/* ---- sampling profiler: XENO_PC_PROFILE=<file> records the interrupted
 * instruction pointer and host thread id of whichever thread is running,
 * 1000 times per CPU second, and writes them at exit as (eip, tid) pairs
 * (pc/tools/profsum.py). XENO_PC_PROFILE_FROM / _TO limit the samples to a
 * vsync range. ---- */
#include <sys/syscall.h>
#include <sys/time.h>
#include <ucontext.h>

static unsigned int pc_prof_from, pc_prof_to = ~0u;

static uint32_t *pc_prof_buf;
static volatile unsigned int pc_prof_n;
#define PC_PROF_MAX (4u << 20)

static void pc_prof_handler(int sig, siginfo_t *si, void *uc)
{
    unsigned int v = pc_vsync_counter ? pc_vsync_counter() : 0;
    unsigned int n;

    (void)sig; (void)si;
    if (v < pc_prof_from || v > pc_prof_to)
        return;
    n = __atomic_fetch_add(&pc_prof_n, 1, __ATOMIC_RELAXED);
    if (n < PC_PROF_MAX) {
        pc_prof_buf[2 * n] = (uint32_t)((ucontext_t *)uc)->uc_mcontext.gregs[REG_EIP];
        pc_prof_buf[2 * n + 1] = (uint32_t)syscall(SYS_gettid);
    }
}

static void pc_prof_write(void)
{
    FILE *f = fopen(getenv("XENO_PC_PROFILE"), "wb");
    unsigned int n = pc_prof_n < PC_PROF_MAX ? pc_prof_n : PC_PROF_MAX;

    if (f) {
        fwrite(pc_prof_buf, 8, n, f);
        fclose(f);
    }
}

__attribute__((constructor)) static void pc_prof_init(void)
{
    struct sigaction sa;
    struct itimerval it = { { 0, 1000 }, { 0, 1000 } };

    if (!getenv("XENO_PC_PROFILE"))
        return;
    if (getenv("XENO_PC_PROFILE_FROM"))
        pc_prof_from = strtoul(getenv("XENO_PC_PROFILE_FROM"), NULL, 0);
    if (getenv("XENO_PC_PROFILE_TO"))
        pc_prof_to = strtoul(getenv("XENO_PC_PROFILE_TO"), NULL, 0);
    pc_prof_buf = malloc(PC_PROF_MAX * 8);
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = pc_prof_handler;
    sa.sa_flags = SA_SIGINFO | SA_RESTART;
    sigaction(SIGPROF, &sa, NULL);
    setitimer(ITIMER_PROF, &it, NULL);
    atexit(pc_prof_write);
}

static void pc_prof_write_now(void) { pc_prof_write(); }
