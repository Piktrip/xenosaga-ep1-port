/*
 * PC port: PS2 float semantics for the game thread.
 *
 * The EE FPU (and VU0) has no infinity and no NaN. Division by zero gives
 * +-FLT_MAX, the square root of a negative number is the root of its
 * magnitude, overflow clamps to +-FLT_MAX, denormals are zero, an exponent of
 * 255 is just a big number, and float->int conversion saturates. The game was
 * written against that: it divides by zero on cameras that are not set up
 * yet, normalizes zero vectors, and so on. With IEEE floats those make NaN
 * and Inf, which then spread -- hair strands stretched across the screen, an
 * alpha sort that never ends.
 *
 * The game code is compiled for SSE (scalar single precision, like the EE).
 * On the game's host thread (all EE threads run on it) the SSE invalid,
 * divide-by-zero and overflow exceptions are unmasked. The faulting
 * instruction is decoded here and its result computed with PS2 rules, written
 * into the saved registers, and execution resumes after it. Nothing costs
 * anything until such an operation happens.
 *
 * Other threads keep IEEE floats: threads the port creates start masked (see
 * pc_pthread_create); a library thread that traps is masked on its first
 * trap; a library instruction trapping on the game thread runs once with
 * IEEE rules (single-stepped with the exceptions masked).
 *
 * XENO_PC_IEEE=1 turns this off. XENO_PC_FPE_LOG=1 logs each new place that
 * traps (instruction address; addr2line -e build-pc/xenosaga ADDR).
 */
#include <float.h>
#include <math.h>
#include <pthread.h>
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <ucontext.h>
#include <unistd.h>

#include "pc_platform.h"

#undef pthread_create

/* The i386 signal frame's FPU state (asm/sigcontext.h struct _fpstate_32,
 * which cannot be included next to glibc's signal.h). */
struct pc_fx32 {
    uint32_t cw, sw, tag, ipoff, cssel, dataoff, datasel;
    uint16_t st[8][5];
    uint16_t status, magic;
    uint32_t fxsr_env[6];
    uint32_t mxcsr, reserved;
    uint32_t fxsr_st[8][4];
    uint32_t xmm[8][4];
};
_Static_assert(offsetof(struct pc_fx32, mxcsr) == 136, "fpstate layout");
_Static_assert(offsetof(struct pc_fx32, xmm) == 272, "fpstate layout");

#define MX_FLAGS 0x3fu
#define MX_DAZ (1u << 6)
#define MX_IM (1u << 7)
#define MX_ZM (1u << 9)
#define MX_OM (1u << 10)
#define MX_FTZ (1u << 15)
#define MX_TRAPS (MX_IM | MX_ZM | MX_OM)
#define MX_DEFAULT 0x1f80u
#define MX_GAME ((MX_DEFAULT & ~MX_TRAPS) | MX_DAZ | MX_FTZ)

#define EFL_TF 0x100u
#define EFL_CMP (0x001u | 0x004u | 0x010u | 0x040u | 0x080u | 0x800u)
#define EFL_CF 0x001u
#define EFL_PF 0x004u
#define EFL_ZF 0x040u

extern char __executable_start[], etext[];

static int fpu_on, fpu_log;
static pid_t game_tid;
static struct sigaction old_fpe, old_trap;
static __thread int step_pending;
static volatile unsigned long fpu_traps, fpu_steps;

static inline uint32_t mx_get(void) { return __builtin_ia32_stmxcsr(); }
static inline void mx_set(uint32_t v) { __builtin_ia32_ldmxcsr(v); }

/* ---- PS2 single-precision rules ---- */

static double ps2_in(uint32_t b)
{
    uint32_t e = (b >> 23) & 0xff;
    double v = e ? ldexp(1.0 + (double)(b & 0x7fffff) / 8388608.0, (int)e - 127) : 0.0;

    return (b >> 31) ? -v : v;
}

static uint32_t ps2_out(double v)
{
    uint32_t s = signbit(v) ? 0x80000000u : 0, r, e;
    float f;

    if (v != v || fabs(v) > (double)FLT_MAX)
        return s | 0x7f7fffffu;
    f = (float)v;
    memcpy(&r, &f, 4);
    e = (r >> 23) & 0xff;
    if (e == 0xff)
        return s | 0x7f7fffffu;
    if (e == 0)
        return s;
    return r;
}

static uint32_t ps2_arith(int op, uint32_t a, uint32_t b)
{
    double x = ps2_in(a), y = ps2_in(b);

    switch (op) {
    case 0x58: return ps2_out(x + y);
    case 0x5c: return ps2_out(x - y);
    case 0x59: return ps2_out(x * y);
    case 0x5e:
        if (y == 0.0)
            return ((a ^ b) & 0x80000000u) | 0x7f7fffffu;
        return ps2_out(x / y);
    case 0x51: return ps2_out(sqrt(fabs(y)));
    case 0x5d: return ps2_out(x < y ? x : y);
    case 0x5f: return ps2_out(x > y ? x : y);
    }
    return a;
}

static int32_t sat_int(double v)
{
    if (v != v || v >= 2147483647.0)
        return 0x7fffffff;
    if (v <= -2147483648.0)
        return (int32_t)0x80000000u;
    return (int32_t)v;
}

static int cmp_pred(int imm, double x, double y)
{
    int un = x != x || y != y;

    switch (imm & 7) {
    case 0: return !un && x == y;
    case 1: return !un && x < y;
    case 2: return !un && x <= y;
    case 3: return un;
    case 4: return un || x != y;
    case 5: return un || !(x < y);
    case 6: return un || !(x <= y);
    default: return !un;
    }
}

static double d_of(const uint32_t *w) { double d; memcpy(&d, w, 8); return d; }
static void d_to(uint32_t *w, double d) { memcpy(w, &d, 8); }

static double d_arith(int op, double x, double y)
{
    switch (op) {
    case 0x58: return x + y;
    case 0x5c: return x - y;
    case 0x59: return x * y;
    case 0x5e: return x / y;
    case 0x51: return sqrt(y);
    case 0x5d: return x < y ? x : y;
    case 0x5f: return x > y ? x : y;
    }
    return x;
}

/* ---- decoding the faulting SSE instruction ---- */

static const int gpr_slot[8] = { REG_EAX, REG_ECX, REG_EDX, REG_EBX, REG_ESP, REG_EBP, REG_ESI, REG_EDI };

typedef struct {
    int pfx;        /* mandatory prefix: 0, 0x66, 0xf2, 0xf3 */
    int op, reg, rm, mem, imm, len;
    uint32_t addr;
} Insn;

static uint32_t rd32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }

static int decode(const uint8_t *p, const greg_t *g, Insn *d)
{
    const uint8_t *s = p;
    int rep = 0, o66 = 0, modrm, mod;

    for (;; p++) {
        if (*p == 0x66)
            o66 = 1;
        else if (*p == 0xf2 || *p == 0xf3)
            rep = *p;
        else
            break;
    }
    if (*p++ != 0x0f)
        return 0;
    d->pfx = rep ? rep : o66 ? 0x66 : 0;
    d->op = *p++;
    modrm = *p++;
    mod = modrm >> 6;
    d->reg = (modrm >> 3) & 7;
    d->rm = modrm & 7;
    d->mem = mod != 3;
    d->addr = 0;
    if (d->mem) {
        uint32_t a = 0;

        if (d->rm == 4) {
            int sib = *p++, idx = (sib >> 3) & 7, base = sib & 7;

            if (idx != 4)
                a += (uint32_t)g[gpr_slot[idx]] << (sib >> 6);
            if (base == 5 && mod == 0) {
                a += rd32(p);
                p += 4;
            } else
                a += (uint32_t)g[gpr_slot[base]];
        } else if (d->rm == 5 && mod == 0) {
            a = rd32(p);
            p += 4;
        } else
            a = (uint32_t)g[gpr_slot[d->rm]];
        if (mod == 1)
            a += (uint32_t)(int32_t)(int8_t)*p++;
        else if (mod == 2) {
            a += rd32(p);
            p += 4;
        }
        d->addr = a;
    }
    d->imm = 0;
    if (d->op == 0xc2)
        d->imm = *p++;
    d->len = (int)(p - s);
    return 1;
}

/* source operand: up to 16 bytes from an xmm register or memory */
static void src_of(const Insn *d, const struct pc_fx32 *fx, uint32_t out[4], int bytes)
{
    memset(out, 0, 16);
    if (d->mem)
        memcpy(out, (const void *)(uintptr_t)d->addr, bytes);
    else
        memcpy(out, fx->xmm[d->rm], 16);
}

/* Computes the instruction's result with PS2 (single) / IEEE (double)
 * rules. Returns 0 when it is not one handled here. */
static int emulate(ucontext_t *uc, struct pc_fx32 *fx, const Insn *d)
{
    greg_t *g = uc->uc_mcontext.gregs;
    uint32_t s[4], *x = fx->xmm[d->reg];
    int i, op = d->op;

    switch (op) {
    case 0x51: case 0x58: case 0x59: case 0x5c: case 0x5d: case 0x5e: case 0x5f:
        if (d->pfx == 0xf3) {                       /* ss */
            src_of(d, fx, s, 4);
            x[0] = ps2_arith(op, x[0], s[0]);
        } else if (d->pfx == 0) {                   /* ps */
            src_of(d, fx, s, 16);
            for (i = 0; i < 4; i++)
                x[i] = ps2_arith(op, x[i], s[i]);
        } else if (d->pfx == 0xf2) {                /* sd */
            src_of(d, fx, s, 8);
            d_to(x, d_arith(op, d_of(x), d_of(s)));
        } else {                                    /* pd */
            src_of(d, fx, s, 16);
            d_to(x, d_arith(op, d_of(x), d_of(s)));
            d_to(x + 2, d_arith(op, d_of(x + 2), d_of(s + 2)));
        }
        return 1;
    case 0x2e: case 0x2f: {                         /* (u)comiss / (u)comisd */
        double a, b;
        uint32_t f = 0;

        if (d->pfx == 0) {
            src_of(d, fx, s, 4);
            a = ps2_in(x[0]);
            b = ps2_in(s[0]);
        } else if (d->pfx == 0x66) {
            src_of(d, fx, s, 8);
            a = d_of(x);
            b = d_of(s);
        } else
            return 0;
        if (a != a || b != b)
            f = EFL_ZF | EFL_PF | EFL_CF;
        else if (a == b)
            f = EFL_ZF;
        else if (a < b)
            f = EFL_CF;
        g[REG_EFL] = (g[REG_EFL] & ~EFL_CMP) | f;
        return 1;
    }
    case 0x2c: case 0x2d: {                         /* cvt(t)ss2si / cvt(t)sd2si */
        double v;

        if (d->pfx == 0xf3) {
            src_of(d, fx, s, 4);
            v = ps2_in(s[0]);
        } else if (d->pfx == 0xf2) {
            src_of(d, fx, s, 8);
            v = d_of(s);
        } else
            return 0;
        if (op == 0x2d)
            v = nearbyint(v);
        g[gpr_slot[d->reg]] = (greg_t)sat_int(v);
        return 1;
    }
    case 0x5a:
        if (d->pfx == 0xf3) {                       /* cvtss2sd */
            src_of(d, fx, s, 4);
            d_to(x, ps2_in(s[0]));
        } else if (d->pfx == 0xf2) {                /* cvtsd2ss */
            src_of(d, fx, s, 8);
            x[0] = ps2_out(d_of(s));
        } else if (d->pfx == 0) {                   /* cvtps2pd */
            src_of(d, fx, s, 8);
            d_to(x + 2, ps2_in(s[1]));
            d_to(x, ps2_in(s[0]));
        } else {                                    /* cvtpd2ps */
            src_of(d, fx, s, 16);
            x[0] = ps2_out(d_of(s));
            x[1] = ps2_out(d_of(s + 2));
            x[2] = x[3] = 0;
        }
        return 1;
    case 0x5b:                                      /* cvttps2dq / cvtps2dq */
        if (d->pfx != 0xf3 && d->pfx != 0x66)
            return 0;
        src_of(d, fx, s, 16);
        for (i = 0; i < 4; i++) {
            double v = ps2_in(s[i]);

            x[i] = (uint32_t)sat_int(d->pfx == 0x66 ? nearbyint(v) : v);
        }
        return 1;
    case 0xc2:                                      /* cmpss/ps/sd/pd */
        if (d->pfx == 0xf3 || d->pfx == 0) {
            int n = d->pfx ? 1 : 4;

            src_of(d, fx, s, n * 4);
            for (i = 0; i < n; i++)
                x[i] = cmp_pred(d->imm, ps2_in(x[i]), ps2_in(s[i])) ? 0xffffffffu : 0;
        } else {
            int n = d->pfx == 0xf2 ? 1 : 2;

            src_of(d, fx, s, n * 8);
            for (i = 0; i < n; i++) {
                uint32_t m = cmp_pred(d->imm, d_of(x + 2 * i), d_of(s + 2 * i)) ? 0xffffffffu : 0;

                x[2 * i] = x[2 * i + 1] = m;
            }
        }
        return 1;
    }
    return 0;
}

/* ---- trap handlers ---- */

#define LOG_SITES 512
static uint32_t logged[LOG_SITES];
static int nlogged;

static void log_site(uint32_t eip, const char *what)
{
    int i;

    if (!fpu_log)
        return;
    for (i = 0; i < nlogged; i++)
        if (logged[i] == eip)
            return;
    if (nlogged < LOG_SITES)
        logged[nlogged++] = eip;
    fprintf(stderr, "[pc] fpu: %s at %#x (trap %lu)\n", what, eip, fpu_traps);
}

static void chain(struct sigaction *old, int sig, siginfo_t *si, void *ucv)
{
    if (old->sa_flags & SA_SIGINFO) {
        if (old->sa_sigaction)
            old->sa_sigaction(sig, si, ucv);
        return;
    }
    if (old->sa_handler != SIG_IGN && old->sa_handler != SIG_DFL) {
        old->sa_handler(sig);
        return;
    }
    signal(sig, SIG_DFL);
    raise(sig);
}

static void fpe_handler(int sig, siginfo_t *si, void *ucv)
{
    ucontext_t *uc = ucv;
    struct pc_fx32 *fx = (struct pc_fx32 *)uc->uc_mcontext.fpregs;
    greg_t *g = uc->uc_mcontext.gregs;
    uint32_t eip = (uint32_t)g[REG_EIP];
    Insn d;

    if (!fx || fx->magic != 0 || !(fx->mxcsr & MX_FLAGS & ~(fx->mxcsr >> 7))) {
        chain(&old_fpe, sig, si, ucv);              /* not an SSE float trap */
        return;
    }
    fpu_traps++;
    if ((pid_t)syscall(SYS_gettid) != game_tid) {
        fx->mxcsr = (fx->mxcsr | MX_TRAPS) & ~MX_FLAGS;      /* not the game: IEEE from now on */
        log_site(eip, "other thread masked");
        return;
    }
    if (eip >= (uint32_t)(uintptr_t)__executable_start && eip < (uint32_t)(uintptr_t)etext &&
        decode((const uint8_t *)(uintptr_t)eip, g, &d) && emulate(uc, fx, &d)) {
        fx->mxcsr &= ~MX_FLAGS;
        g[REG_EIP] = (greg_t)(eip + d.len);
        log_site(eip, "PS2 result");
        return;
    }
    /* a library or unhandled instruction: run it once with IEEE rules */
    fpu_steps++;
    fx->mxcsr = (fx->mxcsr | MX_TRAPS) & ~MX_FLAGS;
    g[REG_EFL] |= EFL_TF;
    step_pending = 1;
    log_site(eip, "IEEE single step");
}

static void trap_handler(int sig, siginfo_t *si, void *ucv)
{
    ucontext_t *uc = ucv;
    struct pc_fx32 *fx = (struct pc_fx32 *)uc->uc_mcontext.fpregs;

    if (step_pending) {
        step_pending = 0;
        uc->uc_mcontext.gregs[REG_EFL] &= ~EFL_TF;
        if (fx && fx->magic == 0)
            fx->mxcsr = (fx->mxcsr & ~MX_TRAPS & ~MX_FLAGS);
        return;
    }
    chain(&old_trap, sig, si, ucv);
}

/* ---- misaligned 16-byte moves ----
 * With SSE the compiler moves 16-byte types (the PS2's quadwords) with
 * movaps/movdqa, which fault unless the address is 16-aligned. On the PS2
 * the same data had to be aligned too (lq/sq), but some of the game's work
 * buffers are carved out with PC struct sizes that differ, so the address
 * can be off (a crash on the battle results screen). The fault (#GP, no
 * address) is decoded here and the move done unaligned. */
static struct sigaction old_segv;
static volatile unsigned long fpu_unaligned;

static void segv_handler(int sig, siginfo_t *si, void *ucv)
{
    ucontext_t *uc = ucv;
    struct pc_fx32 *fx = (struct pc_fx32 *)uc->uc_mcontext.fpregs;
    greg_t *g = uc->uc_mcontext.gregs;
    uint32_t eip = (uint32_t)g[REG_EIP];
    Insn d;

    if (si->si_code == SI_KERNEL && fx && fx->magic == 0 &&
        eip >= (uint32_t)(uintptr_t)__executable_start && eip < (uint32_t)(uintptr_t)etext &&
        decode((const uint8_t *)(uintptr_t)eip, g, &d) && d.mem && (d.addr & 15) && d.addr >= 0x1000) {
        int load = -1;

        if ((d.pfx == 0 || d.pfx == 0x66) && (d.op == 0x28 || d.op == 0x29))
            load = d.op == 0x28;                    /* movaps / movapd */
        else if (d.pfx == 0x66 && (d.op == 0x6f || d.op == 0x7f))
            load = d.op == 0x6f;                    /* movdqa */
        if (load >= 0) {
            if (load)
                memcpy(fx->xmm[d.reg], (const void *)(uintptr_t)d.addr, 16);
            else
                memcpy((void *)(uintptr_t)d.addr, fx->xmm[d.reg], 16);
            g[REG_EIP] = (greg_t)(eip + d.len);
            fpu_unaligned++;
            log_site(eip, "unaligned 16-byte move");
            return;
        }
    }
    chain(&old_segv, sig, si, ucv);
}

/* Threads the port creates (GS workers, device, IOP, movie readers) start
 * with IEEE floats: they are created with the exceptions masked. */
int pc_pthread_create(pthread_t *restrict t, const pthread_attr_t *restrict attr,
                      void *(*fn)(void *), void *restrict arg)
{
    uint32_t saved = mx_get();
    int r;

    mx_set((saved | MX_TRAPS) & ~(MX_DAZ | MX_FTZ));
    r = pthread_create(t, attr, fn, arg);
    mx_set(saved);
    return r;
}

/* Called on the game's host thread once the crash handlers are in place. */
void pc_fpu_init(void)
{
    const char *e = getenv("XENO_PC_IEEE");
    struct sigaction sa;

    int ieee = e && *e && *e != '0';

    e = getenv("XENO_PC_FPE_LOG");
    fpu_log = e && *e && *e != '0';
    game_tid = (pid_t)syscall(SYS_gettid);
    memset(&sa, 0, sizeof(sa));
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sa.sa_sigaction = segv_handler;             /* needed with IEEE floats too */
    sigaction(SIGSEGV, &sa, &old_segv);
    if (ieee)
        return;
    sa.sa_sigaction = fpe_handler;
    sigaction(SIGFPE, &sa, &old_fpe);
    sa.sa_sigaction = trap_handler;
    sigaction(SIGTRAP, &sa, &old_trap);
    mx_set(MX_GAME);
    fpu_on = 1;
}

unsigned long pc_fpu_trap_count(void) { return fpu_traps; }
