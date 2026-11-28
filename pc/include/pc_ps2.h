/*
 * PC port: emulated EE register state for translated inline asm.
 *
 * pc/tools/pcfix.py replaces every R5900/VU0 inline-asm statement of a game
 * TU with C code operating on:
 *   - pc_vu0: the VU0 macro-mode register file (vf0..vf31, vi0..vi15, ACC,
 *     Q, I, R, clip flags, CMSAR0). It is global because the game keeps
 *     values in VU0 registers across asm statements (e.g. a matrix loaded
 *     into vf16..vf19 once and used by later statements).
 *   - block-local 128-bit GPR and FPU temporaries (the R5900 scratch the
 *     statement names: $2, $8..$11, $f0, ...).
 *
 * This header is force-included into every game TU (via pc_prelude.h) and
 * deliberately uses no system headers: game TUs are compiled with
 * -malign-double and the EE `long` rewrite, which system headers must not see.
 */
#ifndef PC_PS2_H
#define PC_PS2_H

typedef __UINT8_TYPE__ pc_u8;
typedef __UINT16_TYPE__ pc_u16;
typedef __INT16_TYPE__ pc_s16;
typedef __UINT32_TYPE__ pc_u32;
typedef __INT32_TYPE__ pc_s32;
typedef __UINT64_TYPE__ pc_u64;
typedef __INT64_TYPE__ pc_s64;
typedef __UINTPTR_TYPE__ pc_uptr;

/* The 128-bit integer types of the game (mode(TI)) become this vector shape. */
typedef unsigned int pc_v4u __attribute__((vector_size(16)));

/* One 128-bit R5900 general-purpose register. */
typedef union pc_gpr {
    pc_u64 d[2];
    pc_s64 sd[2];
    pc_u32 w[4];
    pc_s32 sw[4];
    pc_u16 h[8];
    pc_s16 sh[8];
    pc_u8 b[16];
    float f[4];
} __attribute__((aligned(16))) pc_gpr;

/* One FPU (COP1) register. */
typedef union pc_fpr {
    float f;
    pc_u32 u;
    pc_s32 s;
} pc_fpr;

typedef struct PcVu0 {
    float vf[32][4] __attribute__((aligned(16)));
    float acc[4];
    float q;
    float i;
    pc_u32 r;
    pc_u32 vi[16];
    pc_u32 clip;
    pc_u32 status;
    pc_u32 mac;
    pc_u32 cmsar0;
} PcVu0;

extern PcVu0 pc_vu0;

/* VU0 micro-mode program call (vcallms/vcallmsr): pc/src/vu0_micro.c. */
void pc_vu0_callms(pc_u32 address);
/* `break` inside game asm (debug traps). */
void pc_ps2_break(const char *where);

#define PC_INLINE static inline __attribute__((always_inline, unused))

/* The R5900 ignores the low 4 address bits of lq/sq/lqc2/sqc2. The PS2 code
 * only uses 16-byte-aligned addresses there, but an object aligned by accident
 * of the PS2 link need not be aligned on i386, so the exact address is used. */
PC_INLINE pc_uptr pc_qaddr(pc_uptr a) { return a; }

PC_INLINE void pc_copy16(void *d, const void *s) { __builtin_memcpy(d, s, 16); }

/* ---- VU0 field helpers: mask bit 1=x 2=y 4=z 8=w ---- */

PC_INLINE void pcv_put(float *d, const float *r, int m)
{
    if (m & 1) d[0] = r[0];
    if (m & 2) d[1] = r[1];
    if (m & 4) d[2] = r[2];
    if (m & 8) d[3] = r[3];
    pc_vu0.vf[0][0] = 0.0f; pc_vu0.vf[0][1] = 0.0f;
    pc_vu0.vf[0][2] = 0.0f; pc_vu0.vf[0][3] = 1.0f;
}

/* t operand: bc < 0 means per-lane, otherwise broadcast lane bc. */
#define PCV_T(t, bc, k) ((bc) < 0 ? (t)[k] : (t)[bc])

PC_INLINE void pcv_add(float *d, const float *s, const float *t, int bc, int m)
{ float r[4]; int k; for (k = 0; k < 4; k++) r[k] = s[k] + PCV_T(t, bc, k); pcv_put(d, r, m); }
PC_INLINE void pcv_sub(float *d, const float *s, const float *t, int bc, int m)
{ float r[4]; int k; for (k = 0; k < 4; k++) r[k] = s[k] - PCV_T(t, bc, k); pcv_put(d, r, m); }
PC_INLINE void pcv_mul(float *d, const float *s, const float *t, int bc, int m)
{ float r[4]; int k; for (k = 0; k < 4; k++) r[k] = s[k] * PCV_T(t, bc, k); pcv_put(d, r, m); }
PC_INLINE void pcv_madd(float *d, const float *s, const float *t, int bc, int m)
{ float r[4]; int k; for (k = 0; k < 4; k++) r[k] = pc_vu0.acc[k] + s[k] * PCV_T(t, bc, k); pcv_put(d, r, m); }
PC_INLINE void pcv_msub(float *d, const float *s, const float *t, int bc, int m)
{ float r[4]; int k; for (k = 0; k < 4; k++) r[k] = pc_vu0.acc[k] - s[k] * PCV_T(t, bc, k); pcv_put(d, r, m); }
PC_INLINE void pcv_max(float *d, const float *s, const float *t, int bc, int m)
{ float r[4]; int k; for (k = 0; k < 4; k++) { float b = PCV_T(t, bc, k); r[k] = s[k] > b ? s[k] : b; } pcv_put(d, r, m); }
PC_INLINE void pcv_mini(float *d, const float *s, const float *t, int bc, int m)
{ float r[4]; int k; for (k = 0; k < 4; k++) { float b = PCV_T(t, bc, k); r[k] = s[k] < b ? s[k] : b; } pcv_put(d, r, m); }

/* ACC-destination forms */
PC_INLINE void pcv_adda(const float *s, const float *t, int bc, int m) { pcv_add(pc_vu0.acc, s, t, bc, m); }
PC_INLINE void pcv_suba(const float *s, const float *t, int bc, int m) { pcv_sub(pc_vu0.acc, s, t, bc, m); }
PC_INLINE void pcv_mula(const float *s, const float *t, int bc, int m) { pcv_mul(pc_vu0.acc, s, t, bc, m); }
PC_INLINE void pcv_madda(const float *s, const float *t, int bc, int m) { pcv_madd(pc_vu0.acc, s, t, bc, m); }
PC_INLINE void pcv_msuba(const float *s, const float *t, int bc, int m) { pcv_msub(pc_vu0.acc, s, t, bc, m); }

PC_INLINE void pcv_opmula(const float *s, const float *t)
{
    float r[4];
    r[0] = s[1] * t[2];
    r[1] = s[2] * t[0];
    r[2] = s[0] * t[1];
    r[3] = pc_vu0.acc[3];
    pcv_put(pc_vu0.acc, r, 7);
}
PC_INLINE void pcv_opmsub(float *d, const float *s, const float *t)
{
    float r[4];
    r[0] = pc_vu0.acc[0] - s[1] * t[2];
    r[1] = pc_vu0.acc[1] - s[2] * t[0];
    r[2] = pc_vu0.acc[2] - s[0] * t[1];
    r[3] = d[3];
    pcv_put(d, r, 7);
}

PC_INLINE void pcv_move(float *d, const float *s, int m) { float r[4]; pc_copy16(r, s); pcv_put(d, r, m); }
PC_INLINE void pcv_mr32(float *d, const float *s, int m)
{ float r[4]; r[0] = s[1]; r[1] = s[2]; r[2] = s[3]; r[3] = s[0]; pcv_put(d, r, m); }
PC_INLINE void pcv_abs(float *d, const float *s, int m)
{ float r[4]; int k; for (k = 0; k < 4; k++) r[k] = __builtin_fabsf(s[k]); pcv_put(d, r, m); }

PC_INLINE float pcv_fdiv(float a, float b)
{
    /* The VU has no infinities: division by zero yields +-max. */
    if (b == 0.0f) {
        pc_u32 u; float r;
        __builtin_memcpy(&u, &a, 4);
        u = (u & 0x80000000u) ^ 0x7f7fffffu;
        __builtin_memcpy(&r, &u, 4);
        return r;
    }
    return a / b;
}
PC_INLINE void pcv_div(float a, float b) { pc_vu0.q = pcv_fdiv(a, b); }
PC_INLINE void pcv_sqrt(float a) { pc_vu0.q = __builtin_sqrtf(__builtin_fabsf(a)); }
PC_INLINE void pcv_rsqrt(float a, float b) { pc_vu0.q = pcv_fdiv(a, __builtin_sqrtf(__builtin_fabsf(b))); }

PC_INLINE void pcv_itof(float *d, const float *s, int shift, int m)
{
    float r[4]; int k; pc_s32 v;
    for (k = 0; k < 4; k++) {
        __builtin_memcpy(&v, &s[k], 4);
        r[k] = (float)v / (float)(1 << shift);
    }
    pcv_put(d, r, m);
}
PC_INLINE pc_s32 pc_ftoi_sat(float x)
{
    if (x != x) return 0;
    if (x >= 2147483647.0f) return 0x7fffffff;
    if (x <= -2147483648.0f) return (pc_s32)0x80000000u;
    return (pc_s32)x;
}
PC_INLINE void pcv_ftoi(float *d, const float *s, int shift, int m)
{
    float r[4]; int k; pc_s32 v;
    for (k = 0; k < 4; k++) {
        v = pc_ftoi_sat(s[k] * (float)(1 << shift));
        __builtin_memcpy(&r[k], &v, 4);
    }
    pcv_put(d, r, m);
}

PC_INLINE void pcv_clipw(const float *s, float w)
{
    pc_u32 f = 0;
    w = __builtin_fabsf(w);
    if (s[0] > w) f |= 0x01;
    if (s[0] < -w) f |= 0x02;
    if (s[1] > w) f |= 0x04;
    if (s[1] < -w) f |= 0x08;
    if (s[2] > w) f |= 0x10;
    if (s[2] < -w) f |= 0x20;
    pc_vu0.clip = ((pc_vu0.clip << 6) | f) & 0xffffff;
}

PC_INLINE void pcv_rinit(float x)
{
    pc_u32 u; __builtin_memcpy(&u, &x, 4);
    pc_vu0.r = 0x3f800000u | (u & 0x007fffffu);
}
PC_INLINE void pcv_rnext(float *d, int m)
{
    pc_u32 x = (pc_vu0.r >> 4) & 1, y = (pc_vu0.r >> 22) & 1;
    float r[4], f;
    pc_vu0.r = (((pc_vu0.r << 1) ^ x ^ y) & 0x007fffffu) | 0x3f800000u;
    __builtin_memcpy(&f, &pc_vu0.r, 4);
    r[0] = r[1] = r[2] = r[3] = f;
    pcv_put(d, r, m);
}
PC_INLINE void pcv_mfir(float *d, pc_u32 vi, int m)
{
    float r[4]; pc_s32 v = (pc_s16)vi; int k;
    for (k = 0; k < 4; k++) __builtin_memcpy(&r[k], &v, 4);
    pcv_put(d, r, m);
}

/* COP2 control registers (ctc2/cfc2). */
PC_INLINE pc_u32 pcv_cfc2(int reg)
{
    if (reg < 16) return pc_vu0.vi[reg];
    switch (reg) {
    case 16: return pc_vu0.status;
    case 17: return pc_vu0.mac;
    case 18: return pc_vu0.clip;
    case 20: return pc_vu0.r;
    case 21: { pc_u32 u; __builtin_memcpy(&u, &pc_vu0.i, 4); return u; }
    case 22: { pc_u32 u; __builtin_memcpy(&u, &pc_vu0.q, 4); return u; }
    case 27: return pc_vu0.cmsar0;
    default: return 0;
    }
}
PC_INLINE void pcv_ctc2(int reg, pc_u32 v)
{
    if (reg == 0) return;
    if (reg < 16) { pc_vu0.vi[reg] = v & 0xffff; return; }
    switch (reg) {
    case 16: pc_vu0.status = v; break;
    case 17: pc_vu0.mac = v; break;
    case 18: pc_vu0.clip = v & 0xffffff; break;
    case 20: pc_vu0.r = v; break;
    case 21: __builtin_memcpy(&pc_vu0.i, &v, 4); break;
    case 22: __builtin_memcpy(&pc_vu0.q, &v, 4); break;
    case 27: pc_vu0.cmsar0 = v; break;
    default: break;
    }
}

/* ---- GPR helpers ---- */

PC_INLINE pc_s64 pc_sext32(pc_u32 v) { return (pc_s64)(pc_s32)v; }

/* Bring a C value into a 128-bit GPR (32-bit values sign-extended, as on MIPS). */
#define PC_GPR_IN(g, x) do { \
        __auto_type _pc_v = (x); \
        __builtin_memset(&(g), 0, 16); \
        __builtin_memcpy(&(g), &_pc_v, sizeof(_pc_v) > 16 ? 16 : sizeof(_pc_v)); \
        if (sizeof(_pc_v) == 4) (g).sd[0] = (pc_s64)(g).sw[0]; \
    } while (0)
#define PC_GPR_OUT(lv, g) __builtin_memcpy(&(lv), &(g), sizeof(lv) > 16 ? 16 : sizeof(lv))

PC_INLINE pc_u32 pc_ld32(pc_uptr a) { pc_u32 v; __builtin_memcpy(&v, (const void *)a, 4); return v; }
PC_INLINE pc_u64 pc_ld64(pc_uptr a) { pc_u64 v; __builtin_memcpy(&v, (const void *)a, 8); return v; }
PC_INLINE pc_u16 pc_ld16(pc_uptr a) { pc_u16 v; __builtin_memcpy(&v, (const void *)a, 2); return v; }
PC_INLINE void pc_st32(pc_uptr a, pc_u32 v) { __builtin_memcpy((void *)a, &v, 4); }
PC_INLINE void pc_st64(pc_uptr a, pc_u64 v) { __builtin_memcpy((void *)a, &v, 8); }
PC_INLINE void pc_st16(pc_uptr a, pc_u16 v) { __builtin_memcpy((void *)a, &v, 2); }

PC_INLINE void pc_pextlw(pc_gpr *d, pc_gpr s, pc_gpr t)
{ pc_gpr r; r.w[0] = t.w[0]; r.w[1] = s.w[0]; r.w[2] = t.w[1]; r.w[3] = s.w[1]; *d = r; }
PC_INLINE void pc_pextuw(pc_gpr *d, pc_gpr s, pc_gpr t)
{ pc_gpr r; r.w[0] = t.w[2]; r.w[1] = s.w[2]; r.w[2] = t.w[3]; r.w[3] = s.w[3]; *d = r; }
PC_INLINE void pc_pextlh(pc_gpr *d, pc_gpr s, pc_gpr t)
{ pc_gpr r; int k; for (k = 0; k < 4; k++) { r.h[2 * k] = t.h[k]; r.h[2 * k + 1] = s.h[k]; } *d = r; }
PC_INLINE void pc_pcpyld(pc_gpr *d, pc_gpr s, pc_gpr t) { pc_gpr r; r.d[0] = t.d[0]; r.d[1] = s.d[0]; *d = r; }
PC_INLINE void pc_pcpyud(pc_gpr *d, pc_gpr s, pc_gpr t) { pc_gpr r; r.d[0] = s.d[1]; r.d[1] = t.d[1]; *d = r; }
PC_INLINE void pc_pcgth(pc_gpr *d, pc_gpr s, pc_gpr t)
{ pc_gpr r; int k; for (k = 0; k < 8; k++) r.h[k] = s.sh[k] > t.sh[k] ? 0xffff : 0; *d = r; }
PC_INLINE void pc_pcgtw(pc_gpr *d, pc_gpr s, pc_gpr t)
{ pc_gpr r; int k; for (k = 0; k < 4; k++) r.w[k] = s.sw[k] > t.sw[k] ? 0xffffffffu : 0; *d = r; }
PC_INLINE void pc_pexew(pc_gpr *d, pc_gpr t)
{ pc_gpr r; r.w[0] = t.w[2]; r.w[1] = t.w[1]; r.w[2] = t.w[0]; r.w[3] = t.w[3]; *d = r; }
PC_INLINE void pc_pmaxw(pc_gpr *d, pc_gpr s, pc_gpr t)
{ pc_gpr r; int k; for (k = 0; k < 4; k++) r.sw[k] = s.sw[k] > t.sw[k] ? s.sw[k] : t.sw[k]; *d = r; }
PC_INLINE void pc_pminw(pc_gpr *d, pc_gpr s, pc_gpr t)
{ pc_gpr r; int k; for (k = 0; k < 4; k++) r.sw[k] = s.sw[k] < t.sw[k] ? s.sw[k] : t.sw[k]; *d = r; }
PC_INLINE void pc_ppach(pc_gpr *d, pc_gpr s, pc_gpr t)
{ pc_gpr r; int k; for (k = 0; k < 4; k++) { r.h[k] = t.h[2 * k]; r.h[4 + k] = s.h[2 * k]; } *d = r; }
PC_INLINE void pc_ppacb(pc_gpr *d, pc_gpr s, pc_gpr t)
{ pc_gpr r; int k; for (k = 0; k < 8; k++) { r.b[k] = t.b[2 * k]; r.b[8 + k] = s.b[2 * k]; } *d = r; }
PC_INLINE void pc_ppacw(pc_gpr *d, pc_gpr s, pc_gpr t)
{ pc_gpr r; r.w[0] = t.w[0]; r.w[1] = t.w[2]; r.w[2] = s.w[0]; r.w[3] = s.w[2]; *d = r; }

#endif /* PC_PS2_H */
