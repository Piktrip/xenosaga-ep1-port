/*
 * PC port: VIF1 and VU1 (micro mode) interpreter.
 *
 * VIF1 decodes the word stream DMA channel 1 delivers: unpacks into VU1 data
 * memory (every format, CL/WL cycles, masks, offset/difference modes, the
 * TOPS double buffer), loads microprograms (MPG), passes DIRECT/DIRECTHL
 * data to the GIF and starts VU1 (MSCAL/MSCNT/MSCALF), which runs to its
 * E-bit before VIF1 continues -- the ordering the FLUSH* codes guarantee.
 *
 * VU1 executes upper/lower instruction pairs with the branch delay slot, the
 * E-bit delay slot and the I-bit LOI. Each pair is decoded once (the decode
 * cache is invalidated by MPG uploads) and the four-lane arithmetic runs as
 * SSE vectors. Timing is modelled only as far as microcode can observe it:
 * each pair is one cycle, reads of an FMAC result still in flight stall until
 * it is ready (4 cycles), DIV/SQRT/RSQRT deliver Q after 7/7/13 cycles, EFU
 * results reach P after their latency, and MAC/status/clip flags become
 * visible 4 cycles after the instruction that set them. These pipelines are
 * evaluated lazily, when Q, P or a flag is read; MAC flags are computed at
 * all only while the resident microcode contains an instruction that reads
 * them, and the translated code skips the ones no read can see (vu1gen's
 * mac_live) and stall checks that cannot stall (stall_free). VU floats never produce Inf/NaN: results clamp to +-FLT_MAX, and the
 * VU1 thread runs with denormals flushed to zero, as the VU does.
 */
#include <float.h>
#include <math.h>
#include <xmmintrin.h>
#include <emmintrin.h>

#include "pc_platform.h"
#include "pc_gs.h"

typedef float v4f __attribute__((vector_size(16)));
typedef int32_t v4i __attribute__((vector_size(16)));

typedef union {
    v4f v;
    v4i vi;
    float f[4];
    uint32_t u[4];
    int32_t i[4];
} Vec;

#define HIST 8
#define AFTER(a, b) ((int32_t)((a) - (b)) > 0)      /* a later than b */

static struct {
    Vec vf[32];
    Vec acc;
    uint16_t vi[16];
    float i, r;
    uint32_t pc;
    uint32_t cycle;         /* 32-bit, compared with wrap-safe differences */
    uint32_t vf_ready[32];
    /* Q and P: value visible now and the one in flight */
    float q, q_pending, p, p_pending;
    uint32_t q_ready, p_ready;
    int q_busy, p_busy;
    /* flag histories: entry k becomes visible at at[k] */
    uint32_t mac_at[HIST], clip_at[HIST];
    uint32_t mac_val[HIST], clip_val[HIST];
    unsigned int mac_n, clip_n;
    uint32_t clip_base, mac_base, sticky, mac_or;   /* mac_or: every MAC since FSSET */
} vu;

static uint8_t vu1_mem[0x4000] __attribute__((aligned(16)));
static uint8_t vu1_code[0x4000] __attribute__((aligned(8)));
uint32_t vu1_top, vu1_itop;
unsigned int pc_stat_vu1, pc_stat_xgkick;
unsigned long long pc_tsc_vu1, pc_tsc_kick, pc_stat_pairs;
unsigned long long pc_prog_pairs[2048], pc_prog_calls[2048];

unsigned long long pc_stat_aot_calls, pc_stat_interp_calls;

void pc_vu1_prog_report(void)
{
    int k, j;

    pc_log("  vu1 calls: translated %llu, interpreted %llu", pc_stat_aot_calls, pc_stat_interp_calls);
    pc_stat_aot_calls = pc_stat_interp_calls = 0;

    for (j = 0; j < 5; j++) {
        int best = -1;
        for (k = 0; k < 2048; k++)
            if (pc_prog_pairs[k] && (best < 0 || pc_prog_pairs[k] > pc_prog_pairs[best]))
                best = k;
        if (best < 0)
            break;
        pc_log("  vu1 prog @%d: %llu calls, %.1fM pairs (%.0f/call)", best, pc_prog_calls[best],
               pc_prog_pairs[best] / 1e6, (double)pc_prog_pairs[best] / pc_prog_calls[best]);
        pc_prog_pairs[best] = 0;
    }
    memset(pc_prog_pairs, 0, sizeof(pc_prog_pairs));
    memset(pc_prog_calls, 0, sizeof(pc_prog_calls));
}

uint8_t *vu1_data_mem(void) { return vu1_mem; }
uint8_t *vu1_code_mem(void) { return vu1_code; }

static inline Vec *mem_qw(uint32_t a) { return (Vec *)(vu1_mem + (a & 0x3FF) * 16); }

/* ------------------------------------------------------------------ */
/* lane masks, clamping                                                 */

/* dest field (x = bit 3) -> lane mask; constant, so translated code with a
 * known dest folds the masking away */
#define DM(d) { (d) & 8 ? -1 : 0, (d) & 4 ? -1 : 0, (d) & 2 ? -1 : 0, (d) & 1 ? -1 : 0 }
static const v4i dest_mask[16] = {
    DM(0), DM(1), DM(2), DM(3), DM(4), DM(5), DM(6), DM(7),
    DM(8), DM(9), DM(10), DM(11), DM(12), DM(13), DM(14), DM(15),
};
#undef DM
static const v4f vmax = { FLT_MAX, FLT_MAX, FLT_MAX, FLT_MAX };
static const v4f vmin = { -FLT_MAX, -FLT_MAX, -FLT_MAX, -FLT_MAX };

static inline v4f clampv(v4f r)
{
    return (v4f)_mm_min_ps(_mm_max_ps((__m128)r, (__m128)vmin), (__m128)vmax);
}

static inline v4f bcast(float f) { return (v4f){ f, f, f, f }; }

static inline void store_masked(Vec *d, v4f r, unsigned dest)
{
    v4i m = dest_mask[dest];
    d->vi = (d->vi & ~m) | ((v4i)r & m);
}

/* ------------------------------------------------------------------ */
/* lazy pipelines                                                       */

static inline float q_now(void)
{
    if (vu.q_busy && !AFTER(vu.q_ready, vu.cycle)) {
        vu.q = vu.q_pending;
        vu.q_busy = 0;
    }
    return vu.q;
}

static inline float p_now(void)
{
    if (vu.p_busy && !AFTER(vu.p_ready, vu.cycle)) {
        vu.p = vu.p_pending;
        vu.p_busy = 0;
    }
    return vu.p;
}

static int uses_mac;        /* resident code reads MAC/status flags */

static inline void mac_push(uint32_t m)
{
    unsigned k = vu.mac_n++ & (HIST - 1);

    vu.mac_at[k] = vu.cycle + 4;
    vu.mac_val[k] = m;
    vu.mac_or |= m;
}

static uint32_t mac_now(void)
{
    uint32_t v = vu.mac_base;
    unsigned k, n = vu.mac_n < HIST ? vu.mac_n : HIST;

    /* newest entry that is already visible: walk back from the newest */
    for (k = 0; k < n; k++) {
        unsigned e = (vu.mac_n - 1 - k) & (HIST - 1);
        if (!AFTER(vu.mac_at[e], vu.cycle))
            return vu.mac_val[e];
    }
    return n == HIST ? vu.mac_val[vu.mac_n & (HIST - 1)] : v;
}

static uint32_t status_now(void)
{
    uint32_t m = mac_now(), st = 0;

    uint32_t sticky = vu.sticky;

    if (m & 0x000F) st |= 1;
    if (m & 0x00F0) st |= 2;
    if (vu.mac_or & 0x000F) sticky |= 1 << 6;
    if (vu.mac_or & 0x00F0) sticky |= 2 << 6;
    return st | (sticky & 0xFC0);
}

static inline void clip_push(uint32_t c)
{
    unsigned k = vu.clip_n++ & (HIST - 1);

    vu.clip_at[k] = vu.cycle + 4;
    vu.clip_val[k] = c & 0xFFFFFF;
}

/* clip visible at the current cycle */
static uint32_t clip_now(void)
{
    uint32_t v = vu.clip_base;
    unsigned k, n = vu.clip_n < HIST ? vu.clip_n : HIST;

    /* newest entry that is already visible: walk back from the newest */
    for (k = 0; k < n; k++) {
        unsigned e = (vu.clip_n - 1 - k) & (HIST - 1);
        if (!AFTER(vu.clip_at[e], vu.cycle))
            return vu.clip_val[e];
    }
    return n == HIST ? vu.clip_val[vu.clip_n & (HIST - 1)] : v;
}

/* newest clip value including in-flight ones (CLIP shifts the latest) */
static inline uint32_t clip_latest(void)
{
    return vu.clip_n ? vu.clip_val[(vu.clip_n - 1) & (HIST - 1)] : vu.clip_base;
}

static inline __attribute__((always_inline)) void need_vf(int r)
{
    if (AFTER(vu.vf_ready[r], vu.cycle))
        vu.cycle = vu.vf_ready[r];
}

/* ------------------------------------------------------------------ */
/* decoding                                                             */

enum {      /* upper operations */
    U_NOP, U_ADD, U_SUB, U_MADD, U_MSUB, U_MUL, U_MAX, U_MINI,
    U_ITOF, U_FTOI, U_ABS, U_CLIP, U_OPMULA, U_OPMSUB,
};
enum { OPK_REG, OPK_BC, OPK_Q, OPK_I };     /* second operand */

enum {      /* lower operations */
    L_NOP, L_LQ, L_SQ, L_ILW, L_ISW, L_IADDIU, L_ISUBIU,
    L_FCEQ, L_FCSET, L_FCAND, L_FCOR, L_FSEQ, L_FSSET, L_FSAND, L_FSOR,
    L_FMEQ, L_FMAND, L_FMOR, L_FCGET,
    L_B, L_BAL, L_JR, L_JALR, L_IBEQ, L_IBNE, L_IBLTZ, L_IBGTZ, L_IBLEZ, L_IBGEZ,
    L_IADD, L_ISUB, L_IADDI, L_IAND, L_IOR,
    L_MOVE, L_MR32, L_LQI, L_SQI, L_LQD, L_SQD, L_DIV, L_SQRT, L_RSQRT, L_WAITQ,
    L_MTIR, L_MFIR, L_ILWR, L_ISWR, L_RNEXT, L_RGET, L_RINIT, L_RXOR,
    L_MFP, L_XTOP, L_XITOP, L_XGKICK,
    L_ESADD, L_ERSADD, L_ELENG, L_ERLENG, L_EATANXY, L_EATANXZ, L_ESUM,
    L_ESQRT, L_ERSQRT, L_ERCPR, L_WAITP, L_ESIN, L_EATAN, L_EEXP,
};

typedef struct {
    uint8_t uop, opk, bc, dest, fd, fs, ft, to_acc, setmac, scale;
    uint8_t lop, ldest, it, is, id, fsf, ftf;
    uint8_t ibit, ebit;
    uint8_t ns;             /* translated code: reads proven not to stall (NS_*) */
    int32_t imm;            /* immediate, or absolute branch target */
    float loi;
} Dec;

/* Dec.ns: the source register's last write is at least 4 pairs back on
 * every path (vu1gen proves it), so need_vf() is a no-op there */
enum { NS_UFS = 1, NS_UFT = 2, NS_LIS = 4, NS_LIT = 8 };
#define NEED(bit, r) do { if (!(d->ns & (bit))) need_vf(r); } while (0)

static Dec dec[2048];
static uint8_t dec_ok[2048];

static int lower_reads_mac(uint32_t lo)
{
    uint32_t o = lo >> 25;

    return o == 0x14 || o == 0x16 || o == 0x17 || o == 0x18 || o == 0x1A || o == 0x1B;
}

/* called after an MPG upload of n instructions at instruction address at */
void vu1_code_changed(uint32_t at, uint32_t n)
{
    uint32_t k;

    for (k = 0; k < n; k++)
        dec_ok[(at + k) & 2047] = 0;
    uses_mac = 0;
    for (k = 0; k < 2048 && !uses_mac; k++) {
        uint32_t lo, hi;

        memcpy(&lo, vu1_code + k * 8, 4);
        memcpy(&hi, vu1_code + k * 8 + 4, 4);
        if (!(hi & 0x80000000u) && lower_reads_mac(lo))
            uses_mac = 1;
    }
}

static int16_t imm11(uint32_t op) { return (int16_t)((op & 0x400) ? (op & 0x7FF) | 0xF800 : (op & 0x7FF)); }

static void decode_upper(Dec *d, uint32_t op)
{
    uint32_t opc = op & 0x3F;

    d->dest = (op >> 21) & 15;
    d->ft = (op >> 16) & 31;
    d->fs = (op >> 11) & 31;
    d->fd = (op >> 6) & 31;
    d->to_acc = 0;
    d->setmac = 1;
    d->opk = OPK_REG;
    d->bc = 0;
    d->uop = U_NOP;
    if (opc >= 0x3C) {
        uint32_t sp = (((op >> 6) & 31) << 2) | (op & 3);
        static const uint8_t acc_bc_op[8] = { U_ADD, U_SUB, U_MADD, U_MSUB, 0, 0, U_MUL, 0 };

        d->to_acc = 1;
        if (sp < 0x10 || (sp >= 0x18 && sp < 0x1C)) {
            d->uop = acc_bc_op[sp >> 2];
            d->opk = OPK_BC;
            d->bc = sp & 3;
            return;
        }
        switch (sp) {
        case 0x10: case 0x11: case 0x12: case 0x13:
            d->uop = U_ITOF; d->scale = sp & 3; d->to_acc = 0; d->setmac = 0; d->fd = d->ft; return;
        case 0x14: case 0x15: case 0x16: case 0x17:
            d->uop = U_FTOI; d->scale = sp & 3; d->to_acc = 0; d->setmac = 0; d->fd = d->ft; return;
        case 0x1C: d->uop = U_MUL; d->opk = OPK_Q; return;
        case 0x1D: d->uop = U_ABS; d->to_acc = 0; d->setmac = 0; d->fd = d->ft; return;
        case 0x1E: d->uop = U_MUL; d->opk = OPK_I; return;
        case 0x1F: d->uop = U_CLIP; d->to_acc = 0; d->setmac = 0; return;
        case 0x20: d->uop = U_ADD; d->opk = OPK_Q; return;
        case 0x21: d->uop = U_MADD; d->opk = OPK_Q; return;
        case 0x22: d->uop = U_ADD; d->opk = OPK_I; return;
        case 0x23: d->uop = U_MADD; d->opk = OPK_I; return;
        case 0x24: d->uop = U_SUB; d->opk = OPK_Q; return;
        case 0x25: d->uop = U_MSUB; d->opk = OPK_Q; return;
        case 0x26: d->uop = U_SUB; d->opk = OPK_I; return;
        case 0x27: d->uop = U_MSUB; d->opk = OPK_I; return;
        case 0x28: d->uop = U_ADD; return;
        case 0x29: d->uop = U_MADD; return;
        case 0x2A: d->uop = U_MUL; return;
        case 0x2C: d->uop = U_SUB; return;
        case 0x2D: d->uop = U_MSUB; return;
        case 0x2E: d->uop = U_OPMULA; d->dest = 0xE; return;
        default: d->uop = U_NOP; d->to_acc = 0; return;
        }
    }
    if (opc < 0x1C) {
        static const uint8_t bc_op[7] = { U_ADD, U_SUB, U_MADD, U_MSUB, U_MAX, U_MINI, U_MUL };

        d->uop = bc_op[opc >> 2];
        d->opk = OPK_BC;
        d->bc = opc & 3;
        if (d->uop == U_MAX || d->uop == U_MINI)
            d->setmac = 0;
        return;
    }
    switch (opc) {
    case 0x1C: d->uop = U_MUL; d->opk = OPK_Q; return;
    case 0x1D: d->uop = U_MAX; d->opk = OPK_I; d->setmac = 0; return;
    case 0x1E: d->uop = U_MUL; d->opk = OPK_I; return;
    case 0x1F: d->uop = U_MINI; d->opk = OPK_I; d->setmac = 0; return;
    case 0x20: d->uop = U_ADD; d->opk = OPK_Q; return;
    case 0x21: d->uop = U_MADD; d->opk = OPK_Q; return;
    case 0x22: d->uop = U_ADD; d->opk = OPK_I; return;
    case 0x23: d->uop = U_MADD; d->opk = OPK_I; return;
    case 0x24: d->uop = U_SUB; d->opk = OPK_Q; return;
    case 0x25: d->uop = U_MSUB; d->opk = OPK_Q; return;
    case 0x26: d->uop = U_SUB; d->opk = OPK_I; return;
    case 0x27: d->uop = U_MSUB; d->opk = OPK_I; return;
    case 0x28: d->uop = U_ADD; return;
    case 0x29: d->uop = U_MADD; return;
    case 0x2A: d->uop = U_MUL; return;
    case 0x2B: d->uop = U_MAX; d->setmac = 0; return;
    case 0x2C: d->uop = U_SUB; return;
    case 0x2D: d->uop = U_MSUB; return;
    case 0x2E: d->uop = U_OPMSUB; d->dest = 0xE; return;
    case 0x2F: d->uop = U_MINI; d->setmac = 0; return;
    default: d->uop = U_NOP; return;
    }
}

static void decode_lower(Dec *d, uint32_t op, uint32_t pc)
{
    uint32_t opc = op >> 25;

    d->ldest = (op >> 21) & 15;
    d->it = (op >> 16) & 31;
    d->is = (op >> 11) & 31;
    d->id = (op >> 6) & 31;
    d->fsf = (op >> 21) & 3;
    d->ftf = (op >> 23) & 3;
    d->imm = imm11(op);
    d->lop = L_NOP;
    if (opc == 0x40) {
        uint32_t low = op & 0x3F;

        if (low < 0x3C) {
            switch (low) {
            case 0x30: d->lop = L_IADD; break;
            case 0x31: d->lop = L_ISUB; break;
            case 0x32: {
                int imm = (op >> 6) & 31;
                d->lop = L_IADDI;
                d->imm = (imm & 16) ? imm - 32 : imm;
                break;
            }
            case 0x34: d->lop = L_IAND; break;
            case 0x35: d->lop = L_IOR; break;
            }
            return;
        }
        switch ((((op >> 6) & 31) << 2) | (op & 3)) {
        case 0x30: d->lop = L_MOVE; break;
        case 0x31: d->lop = L_MR32; break;
        case 0x34: d->lop = L_LQI; break;
        case 0x35: d->lop = L_SQI; break;
        case 0x36: d->lop = L_LQD; break;
        case 0x37: d->lop = L_SQD; break;
        case 0x38: d->lop = L_DIV; break;
        case 0x39: d->lop = L_SQRT; break;
        case 0x3A: d->lop = L_RSQRT; break;
        case 0x3B: d->lop = L_WAITQ; break;
        case 0x3C: d->lop = L_MTIR; break;
        case 0x3D: d->lop = L_MFIR; break;
        case 0x3E: d->lop = L_ILWR; break;
        case 0x3F: d->lop = L_ISWR; break;
        case 0x40: d->lop = L_RNEXT; break;
        case 0x41: d->lop = L_RGET; break;
        case 0x42: d->lop = L_RINIT; break;
        case 0x43: d->lop = L_RXOR; break;
        case 0x64: d->lop = L_MFP; break;
        case 0x68: d->lop = L_XTOP; break;
        case 0x69: d->lop = L_XITOP; break;
        case 0x6C: d->lop = L_XGKICK; break;
        case 0x70: d->lop = L_ESADD; break;
        case 0x71: d->lop = L_ERSADD; break;
        case 0x72: d->lop = L_ELENG; break;
        case 0x73: d->lop = L_ERLENG; break;
        case 0x74: d->lop = L_EATANXY; break;
        case 0x75: d->lop = L_EATANXZ; break;
        case 0x76: d->lop = L_ESUM; break;
        case 0x78: d->lop = L_ESQRT; break;
        case 0x79: d->lop = L_ERSQRT; break;
        case 0x7A: d->lop = L_ERCPR; break;
        case 0x7B: d->lop = L_WAITP; break;
        case 0x7C: d->lop = L_ESIN; break;
        case 0x7D: d->lop = L_EATAN; break;
        case 0x7E: d->lop = L_EEXP; break;
        }
        return;
    }
    switch (opc) {
    case 0x00: d->lop = L_LQ; break;
    case 0x01: d->lop = L_SQ; break;
    case 0x04: d->lop = L_ILW; break;
    case 0x05: d->lop = L_ISW; break;
    case 0x08: d->lop = L_IADDIU; d->imm = ((op >> 10) & 0x7800) | (op & 0x7FF); break;
    case 0x09: d->lop = L_ISUBIU; d->imm = ((op >> 10) & 0x7800) | (op & 0x7FF); break;
    case 0x10: d->lop = L_FCEQ; d->imm = op & 0xFFFFFF; break;
    case 0x11: d->lop = L_FCSET; d->imm = op & 0xFFFFFF; break;
    case 0x12: d->lop = L_FCAND; d->imm = op & 0xFFFFFF; break;
    case 0x13: d->lop = L_FCOR; d->imm = op & 0xFFFFFF; break;
    case 0x14: d->lop = L_FSEQ; d->imm = ((op >> 10) & 0x800) | (op & 0x7FF); break;
    case 0x15: d->lop = L_FSSET; d->imm = ((op >> 10) & 0x800) | (op & 0x7FF); break;
    case 0x16: d->lop = L_FSAND; d->imm = ((op >> 10) & 0x800) | (op & 0x7FF); break;
    case 0x17: d->lop = L_FSOR; d->imm = ((op >> 10) & 0x800) | (op & 0x7FF); break;
    case 0x18: d->lop = L_FMEQ; break;
    case 0x1A: d->lop = L_FMAND; break;
    case 0x1B: d->lop = L_FMOR; break;
    case 0x1C: d->lop = L_FCGET; break;
    case 0x20: d->lop = L_B; d->imm = (pc + 1 + imm11(op)) & 0x7FF; break;
    case 0x21: d->lop = L_BAL; d->imm = (pc + 1 + imm11(op)) & 0x7FF; break;
    case 0x24: d->lop = L_JR; break;
    case 0x25: d->lop = L_JALR; break;
    case 0x28: d->lop = L_IBEQ; d->imm = (pc + 1 + imm11(op)) & 0x7FF; break;
    case 0x29: d->lop = L_IBNE; d->imm = (pc + 1 + imm11(op)) & 0x7FF; break;
    case 0x2C: d->lop = L_IBLTZ; d->imm = (pc + 1 + imm11(op)) & 0x7FF; break;
    case 0x2D: d->lop = L_IBGTZ; d->imm = (pc + 1 + imm11(op)) & 0x7FF; break;
    case 0x2E: d->lop = L_IBLEZ; d->imm = (pc + 1 + imm11(op)) & 0x7FF; break;
    case 0x2F: d->lop = L_IBGEZ; d->imm = (pc + 1 + imm11(op)) & 0x7FF; break;
    }
}

static const Dec *decode(uint32_t pc)
{
    Dec *d = &dec[pc];

    if (!dec_ok[pc]) {
        uint32_t lo, hi;

        memcpy(&lo, vu1_code + pc * 8, 4);
        memcpy(&hi, vu1_code + pc * 8 + 4, 4);
        memset(d, 0, sizeof(*d));
        decode_upper(d, hi);
        d->ibit = (hi >> 31) & 1;
        d->ebit = (hi >> 30) & 1;
        if (d->ibit) {
            memcpy(&d->loi, &lo, 4);
            d->lop = L_NOP;
        } else {
            decode_lower(d, lo, pc);
        }
        dec_ok[pc] = 1;
    }
    return d;
}

/* ------------------------------------------------------------------ */
/* upper execution: result held until the lower op has read its sources */

typedef struct { int valid, to_acc, reg, setmac; unsigned dest; v4f v; } UpRes;   /* a local of pair_body */

static inline uint32_t mac_flags(v4f r, unsigned dest)
{
    /* movmskps gives x in bit 0; the MAC flag has x in bit 3 */
    static const uint8_t rev[16] = { 0, 8, 4, 12, 2, 10, 6, 14, 1, 9, 5, 13, 3, 11, 7, 15 };
    unsigned s = rev[_mm_movemask_ps((__m128)r)] & dest;
    unsigned z = rev[_mm_movemask_ps(_mm_cmpeq_ps((__m128)r, _mm_setzero_ps()))] & dest;

    return z | s << 4;
}

static inline __attribute__((always_inline)) void exec_upper(const Dec *d, UpRes *upp)
{
    v4f a, b, r;

    upp->valid = 0;
    switch (d->uop) {
    case U_NOP:
        return;
    case U_CLIP: {
        uint32_t c;
        float w;
        Vec *s = &vu.vf[d->fs];

        NEED(NS_UFS, d->fs);
        NEED(NS_UFT, d->ft);
        w = fabsf(vu.vf[d->ft].f[3]);
        c = (clip_latest() << 6) & 0xFFFFFF;
        if (s->f[0] > w) c |= 1;
        if (s->f[0] < -w) c |= 2;
        if (s->f[1] > w) c |= 4;
        if (s->f[1] < -w) c |= 8;
        if (s->f[2] > w) c |= 16;
        if (s->f[2] < -w) c |= 32;
        clip_push(c);
        return;
    }
    case U_ITOF: {
        static const float sc[4] = { 1.0f, 1.0f / 16, 1.0f / 4096, 1.0f / 32768 };
        NEED(NS_UFS, d->fs);
        r = __builtin_convertvector(vu.vf[d->fs].vi, v4f) * bcast(sc[d->scale]);
        break;
    }
    case U_FTOI: {
        static const float sc[4] = { 1.0f, 16.0f, 4096.0f, 32768.0f };
        __m128 f;
        __m128i t;
        NEED(NS_UFS, d->fs);
        /* cvttps2dq gives 0x80000000 out of range (and for NaN): flip it to
         * 0x7FFFFFFF where the value is >= 2^31, saturating like the VU */
        f = _mm_mul_ps((__m128)vu.vf[d->fs].v, _mm_set1_ps(sc[d->scale]));
        t = _mm_cvttps_epi32(f);
        t = _mm_xor_si128(t, _mm_castps_si128(_mm_cmpge_ps(f, _mm_set1_ps(2147483648.0f))));
        r = (v4f)t;
        break;
    }
    case U_ABS:
        NEED(NS_UFS, d->fs);
        r = (v4f)(vu.vf[d->fs].vi & (v4i){ 0x7FFFFFFF, 0x7FFFFFFF, 0x7FFFFFFF, 0x7FFFFFFF });
        break;
    case U_OPMULA: case U_OPMSUB: {
        Vec s = vu.vf[d->fs], t = vu.vf[d->ft];
        v4f x = { s.f[1], s.f[2], s.f[0], 0 }, y = { t.f[2], t.f[0], t.f[1], 0 };
        NEED(NS_UFS, d->fs);
        NEED(NS_UFT, d->ft);
        r = d->uop == U_OPMULA ? clampv(x * y) : clampv(vu.acc.v - x * y);
        upp->valid = 1;
        upp->to_acc = d->uop == U_OPMULA;
        upp->reg = d->fd;
        upp->dest = 0xE;
        upp->setmac = d->setmac;
        upp->v = r;
        return;
    }
    default:
        NEED(NS_UFS, d->fs);
        a = vu.vf[d->fs].v;
        switch (d->opk) {
        case OPK_REG: NEED(NS_UFT, d->ft); b = vu.vf[d->ft].v; break;
        case OPK_BC: NEED(NS_UFT, d->ft); b = bcast(vu.vf[d->ft].f[d->bc]); break;
        case OPK_Q: b = bcast(q_now()); break;
        default: b = bcast(vu.i); break;
        }
        switch (d->uop) {
        case U_ADD: r = clampv(a + b); break;
        case U_SUB: r = clampv(a - b); break;
        case U_MUL: r = clampv(a * b); break;
        case U_MADD: r = clampv(vu.acc.v + a * b); break;
        case U_MSUB: r = clampv(vu.acc.v - a * b); break;
        case U_MAX: r = (v4f)_mm_max_ps((__m128)a, (__m128)b); break;
        default: r = (v4f)_mm_min_ps((__m128)a, (__m128)b); break;
        }
        break;
    }
    upp->valid = 1;
    upp->to_acc = d->to_acc;
    upp->reg = d->fd;
    upp->dest = d->dest;
    upp->setmac = d->setmac;
    upp->v = r;
}

static inline __attribute__((always_inline)) void upper_commit(UpRes *upp)
{
    if (!upp->valid)
        return;
    upp->valid = 0;
    if (upp->to_acc) {
        store_masked(&vu.acc, upp->v, upp->dest);
    } else if (upp->reg) {
        store_masked(&vu.vf[upp->reg], upp->v, upp->dest);
        vu.vf_ready[upp->reg] = vu.cycle + 4;
    }
    if (upp->setmac && uses_mac)
        mac_push(mac_flags(upp->v, upp->dest));
}

/* ------------------------------------------------------------------ */
/* lower execution                                                      */

static int branch_pending, branch_target;

static inline void set_vi(int r, uint32_t v)
{
    if (r)
        vu.vi[r] = (uint16_t)v;
}

static inline void write_vf(int r, unsigned dest, v4f v)
{
    if (!r)
        return;
    store_masked(&vu.vf[r], v, dest);
    vu.vf_ready[r] = vu.cycle + 4;
}

static inline float vfin(float f)
{
    return f > FLT_MAX ? FLT_MAX : f < -FLT_MAX ? -FLT_MAX : f != f ? FLT_MAX : f;
}

static void p_set(float v, int lat)
{
    if (vu.p_busy && AFTER(vu.p_ready, vu.cycle))
        vu.cycle = vu.p_ready;
    p_now();
    vu.p_pending = vfin(v);
    vu.p_ready = vu.cycle + lat;
    vu.p_busy = 1;
}

static void q_set(float v, int lat)
{
    if (vu.q_busy && AFTER(vu.q_ready, vu.cycle))
        vu.cycle = vu.q_ready;
    q_now();
    vu.q_pending = vfin(v);
    vu.q_ready = vu.cycle + lat;
    vu.q_busy = 1;
}

#define take_branch(t) (*bpend = 1, *btgt = (t))

static void store_fields(Vec *m, const Vec *s, unsigned dest)
{
    store_masked(m, s->v, dest);
}

/* differential check (XENO_PC_VU1_CHECK): kicks are recorded, not sent */
#define KCAP_MAX 64
static int kcap_on, kcap_n;
static struct { uint32_t addr; uint8_t mem[0x4000]; } *kcap;

static void xgkick(uint32_t addr)
{
    unsigned long long t0 = __builtin_ia32_rdtsc();

    if (kcap_on) {
        if (kcap_n < KCAP_MAX) {
            kcap[kcap_n].addr = addr;
            memcpy(kcap[kcap_n].mem, vu1_mem, sizeof(vu1_mem));
        }
        kcap_n++;
        return;
    }

    pc_stat_xgkick++;
    gif_xgkick(vu1_mem, addr);
    pc_tsc_kick += __builtin_ia32_rdtsc() - t0;
}

static inline __attribute__((always_inline)) void exec_lower(const Dec *d, uint32_t pc, int *bpend, int *btgt)
{
    int it = d->it, is = d->is;
    Vec *s;

    switch (d->lop) {
    case L_NOP: return;
    case L_LQ: write_vf(it, d->ldest, mem_qw(vu.vi[is] + d->imm)->v); return;
    case L_SQ: NEED(NS_LIS, is); store_fields(mem_qw(vu.vi[it] + d->imm), &vu.vf[is], d->ldest); return;
    case L_ILW: case L_ILWR: {
        Vec *m = mem_qw(vu.vi[is] + (d->lop == L_ILW ? d->imm : 0));
        int k;
        for (k = 0; k < 4; k++)
            if (d->ldest & (8 >> k)) { set_vi(it, m->u[k] & 0xFFFF); break; }
        return;
    }
    case L_ISW: case L_ISWR: {
        Vec *m = mem_qw(vu.vi[is] + (d->lop == L_ISW ? d->imm : 0));
        int k;
        for (k = 0; k < 4; k++)
            if (d->ldest & (8 >> k)) m->u[k] = vu.vi[it];
        return;
    }
    case L_IADDIU: set_vi(it, vu.vi[is] + d->imm); return;
    case L_ISUBIU: set_vi(it, vu.vi[is] - d->imm); return;
    case L_IADD: set_vi(d->id, vu.vi[is] + vu.vi[it]); return;
    case L_ISUB: set_vi(d->id, vu.vi[is] - vu.vi[it]); return;
    case L_IADDI: set_vi(it, vu.vi[is] + d->imm); return;
    case L_IAND: set_vi(d->id, vu.vi[is] & vu.vi[it]); return;
    case L_IOR: set_vi(d->id, vu.vi[is] | vu.vi[it]); return;
    case L_FCEQ: set_vi(1, clip_now() == (uint32_t)d->imm); return;
    case L_FCSET: clip_push((uint32_t)d->imm); return;
    case L_FCAND: set_vi(1, (clip_now() & (uint32_t)d->imm) != 0); return;
    case L_FCOR: set_vi(1, ((clip_now() | (uint32_t)d->imm) & 0xFFFFFF) == 0xFFFFFF); return;
    case L_FCGET: set_vi(it, clip_now() & 0xFFF); return;
    case L_FSEQ: set_vi(it, (status_now() & 0xFFF) == (uint32_t)d->imm); return;
    case L_FSSET: vu.sticky = (uint32_t)d->imm & 0xFC0; vu.mac_or = 0; return;
    case L_FSAND: set_vi(it, status_now() & (uint32_t)d->imm); return;
    case L_FSOR: set_vi(it, ((status_now() | (uint32_t)d->imm) & 0xFFF) == 0xFFF); return;
    case L_FMEQ: set_vi(it, (mac_now() & 0xFFFF) == vu.vi[is]); return;
    case L_FMAND: set_vi(it, mac_now() & vu.vi[is]); return;
    case L_FMOR: set_vi(it, ((mac_now() | vu.vi[is]) & 0xFFFF) == 0xFFFF); return;
    case L_B: take_branch(d->imm); return;
    case L_BAL: take_branch(d->imm); set_vi(it, pc + 2); return;
    case L_JR: take_branch(vu.vi[is] & 0x7FF); return;
    case L_JALR: take_branch(vu.vi[is] & 0x7FF); set_vi(it, pc + 2); return;
    case L_IBEQ: if (vu.vi[it] == vu.vi[is]) take_branch(d->imm); return;
    case L_IBNE: if (vu.vi[it] != vu.vi[is]) take_branch(d->imm); return;
    case L_IBLTZ: if ((int16_t)vu.vi[is] < 0) take_branch(d->imm); return;
    case L_IBGTZ: if ((int16_t)vu.vi[is] > 0) take_branch(d->imm); return;
    case L_IBLEZ: if ((int16_t)vu.vi[is] <= 0) take_branch(d->imm); return;
    case L_IBGEZ: if ((int16_t)vu.vi[is] >= 0) take_branch(d->imm); return;
    case L_MOVE: NEED(NS_LIS, is); write_vf(it, d->ldest, vu.vf[is].v); return;
    case L_MR32: {
        Vec t;
        NEED(NS_LIS, is);
        s = &vu.vf[is];
        t.u[0] = s->u[1]; t.u[1] = s->u[2]; t.u[2] = s->u[3]; t.u[3] = s->u[0];
        write_vf(it, d->ldest, t.v);
        return;
    }
    case L_LQI: write_vf(it, d->ldest, mem_qw(vu.vi[is])->v); set_vi(is, vu.vi[is] + 1); return;
    case L_SQI: NEED(NS_LIS, is); store_fields(mem_qw(vu.vi[it]), &vu.vf[is], d->ldest); set_vi(it, vu.vi[it] + 1); return;
    case L_LQD: set_vi(is, vu.vi[is] - 1); write_vf(it, d->ldest, mem_qw(vu.vi[is])->v); return;
    case L_SQD: NEED(NS_LIS, is); set_vi(it, vu.vi[it] - 1); store_fields(mem_qw(vu.vi[it]), &vu.vf[is], d->ldest); return;
    case L_DIV: {
        float a, b;
        NEED(NS_LIS, is); NEED(NS_LIT, it);
        a = vu.vf[is].f[d->fsf]; b = vu.vf[it].f[d->ftf];
        q_set(b != 0.0f ? a / b : ((a < 0) != (signbit(b) != 0) ? -FLT_MAX : FLT_MAX), 7);
        return;
    }
    case L_SQRT: NEED(NS_LIT, it); q_set(sqrtf(fabsf(vu.vf[it].f[d->ftf])), 7); return;
    case L_RSQRT: {
        float a, b;
        NEED(NS_LIS, is); NEED(NS_LIT, it);
        a = vu.vf[is].f[d->fsf]; b = sqrtf(fabsf(vu.vf[it].f[d->ftf]));
        q_set(b != 0.0f ? a / b : (a < 0 ? -FLT_MAX : FLT_MAX), 13);
        return;
    }
    case L_WAITQ: if (vu.q_busy && AFTER(vu.q_ready, vu.cycle)) vu.cycle = vu.q_ready; q_now(); return;
    case L_MTIR: NEED(NS_LIS, is); set_vi(it, vu.vf[is].u[d->fsf] & 0xFFFF); return;
    case L_MFIR: {
        int32_t v = (int16_t)vu.vi[is];
        write_vf(it, d->ldest, (v4f)(v4i){ v, v, v, v });
        return;
    }
    case L_RNEXT: case L_RGET: {
        uint32_t r;
        memcpy(&r, &vu.r, 4);
        if (d->lop == L_RNEXT) {
            int x = (r >> 4) & 1, y = (r >> 22) & 1;
            r = (((r << 1) | (x ^ y)) & 0x7FFFFF) | 0x3F800000;
            memcpy(&vu.r, &r, 4);
        }
        write_vf(it, d->ldest, (v4f)(v4i){ (int)r, (int)r, (int)r, (int)r });
        return;
    }
    case L_RINIT: {
        uint32_t r = (vu.vf[is].u[d->fsf] & 0x7FFFFF) | 0x3F800000;
        memcpy(&vu.r, &r, 4);
        return;
    }
    case L_RXOR: {
        uint32_t r;
        memcpy(&r, &vu.r, 4);
        r = ((r ^ vu.vf[is].u[d->fsf]) & 0x7FFFFF) | 0x3F800000;
        memcpy(&vu.r, &r, 4);
        return;
    }
    case L_MFP: write_vf(it, d->ldest, bcast(p_now())); return;
    case L_XTOP: set_vi(it, vu1_top); return;
    case L_XITOP: set_vi(it, vu1_itop); return;
    case L_XGKICK: xgkick(vu.vi[is]); return;
    case L_WAITP: if (vu.p_busy && AFTER(vu.p_ready, vu.cycle)) vu.cycle = vu.p_ready; p_now(); return;
    default: break;
    }
    /* EFU */
    NEED(NS_LIS, is);
    s = &vu.vf[is];
    {
        float x = s->f[0], y = s->f[1], z = s->f[2], f = s->f[d->fsf];
        float sq = x * x + y * y + z * z;

        switch (d->lop) {
        case L_ESADD: p_set(sq, 10); break;
        case L_ERSADD: p_set(sq ? 1.0f / sq : FLT_MAX, 17); break;
        case L_ELENG: p_set(sqrtf(sq), 17); break;
        case L_ERLENG: p_set(sq ? 1.0f / sqrtf(sq) : FLT_MAX, 23); break;
        case L_EATANXY: p_set(atan2f(y, x), 53); break;
        case L_EATANXZ: p_set(atan2f(z, x), 53); break;
        case L_ESUM: p_set(x + y + z + s->f[3], 11); break;
        case L_ESQRT: p_set(sqrtf(fabsf(f)), 11); break;
        case L_ERSQRT: { float r = sqrtf(fabsf(f)); p_set(r ? 1.0f / r : FLT_MAX, 17); break; }
        case L_ERCPR: p_set(f ? 1.0f / f : FLT_MAX, 11); break;
        case L_ESIN: p_set(sinf(f), 28); break;
        case L_EATAN: p_set(atanf(f), 53); break;
        case L_EEXP: p_set(expf(-f), 43); break;
        default: break;
        }
    }
}

/* One instruction pair: the interpreter loop body and the translated code
 * (vu1_aot.inc) share it, so both have exactly the same semantics; in the
 * translated code d is a compile-time constant and the switches fold away. */
static inline __attribute__((always_inline)) void pair_body(const Dec *d, uint32_t pc, int *bpend, int *btgt)
{
    UpRes u;

    if (d->uop != U_NOP) {
        exec_upper(d, &u);
        if (d->ibit) {
            upper_commit(&u);
            vu.i = d->loi;
        } else {
            if (d->lop != L_NOP)
                exec_lower(d, pc, bpend, btgt);
            upper_commit(&u);
        }
    } else if (d->ibit) {
        vu.i = d->loi;
    } else if (d->lop != L_NOP) {
        exec_lower(d, pc, bpend, btgt);
    }
}

#define VU1_GUARD (50L * 1000 * 1000)
void pc_vif_dump(const char *why);


/* Runs from vu.pc until the program ends (E bit + delay slot). */
static void vu1_interp(int end_after, long guard, uint32_t entry)
{
    int bpend = branch_pending, btgt = branch_target;

    for (;;) {
        const Dec *d = decode(vu.pc);
        int take = bpend, target = btgt;

        bpend = 0;
        pair_body(d, vu.pc, &bpend, &btgt);
        vu.vi[0] = 0;
        vu.cycle++;
        guard++;
        if (end_after == 0)
            break;
        if (end_after > 0)
            end_after--;
        if (d->ebit)
            end_after = 0;
        vu.pc = take ? (uint32_t)target : (vu.pc + 1) & 0x7FF;
        if (guard > VU1_GUARD) {
            pc_log("VU1: program at %u ran away (pc %u), stopped", entry, vu.pc);
#ifndef VU1_GEN
            pc_vif_dump("VU1 program ran away");
#endif
            break;
        }
    }
    pc_stat_pairs += guard;
    pc_prog_pairs[entry] += guard;
    pc_prog_calls[entry]++;
}

#ifndef VU1_GEN
/* ---- ahead-of-time translated microcode (generated by vu1gen) ---- */
#include "vu1_aot.inc"

static int8_t code_owner[2048];             /* AOT image owning each address, -1 none */
static uint32_t blob_owned[AOT_NBLOBS];
static int aot_disabled = -1;

/* An MPG of n pairs at `at` from host address src: if it is a piece of one of
 * the translated images, those addresses now hold that image's code. */
/* Rebuilds the translated programs' images from their packets (no microcode
 * bytes are compiled in); a program whose image does not match its hash is
 * never owned, so it runs in the interpreter. */
static void aot_build_images(void)
{
    static int built;
    int b;

    if (built)
        return;
    built = 1;
    for (b = 0; b < AOT_NBLOBS; b++) {
        const uint32_t *w = (const uint32_t *)aot_blobs[b].packet, *m = aot_mpg[b];
        uint8_t *img = (uint8_t *)aot_blobs[b].img;
        unsigned long long h = 0xcbf29ce484222325ull;
        uint32_t k;

        for (; m[0] != 0xffffffffu; m += 3)
            if (m[1] + m[2] <= aot_blobs[b].n && (m[0] + m[2] * 2) * 4 <= aot_blobs[b].packet_bytes)
                memcpy(img + m[1] * 8, w + m[0], m[2] * 8);
        for (k = 0; k < aot_blobs[b].n * 8; k++)
            h = (h ^ img[k]) * 0x100000001b3ull;
        if (h != aot_img_fnv[b]) {
            pc_log("VU1 AOT: %s image does not match its hash; it runs interpreted", aot_blobs[b].name);
            memset(img, 0xff, aot_blobs[b].n * 8);
        }
    }
}

static void aot_note_mpg(uint32_t at, uint32_t n, const void *src)
{
    int b, owner = -1;
    uint32_t k;

    aot_build_images();

    for (b = 0; b < AOT_NBLOBS; b++) {
        const uint8_t *pk = aot_blobs[b].packet;

        if ((const uint8_t *)src >= pk && (const uint8_t *)src < pk + aot_blobs[b].packet_bytes &&
            at + n <= aot_blobs[b].n && memcmp(vu1_code + at * 8, &aot_blobs[b].img[at], n * 8) == 0) {
            owner = b;
            break;
        }
    }
    for (k = at; k < at + n; k++) {
        int a = k & 2047;

        if (code_owner[a] >= 0)
            blob_owned[code_owner[a]]--;
        code_owner[a] = (int8_t)owner;
        if (owner >= 0)
            blob_owned[owner]++;
    }
}
#endif

#ifndef VU1_GEN
/* Runs the program translated and interpreted from the same state and
 * compares registers, VU1 memory and the kicked GIF packets. */
static int aot_check = -1;

static void mac_norm(__typeof__(vu) *s)
{
    s->mac_base = s->mac_n ? s->mac_val[(s->mac_n - 1) & (HIST - 1)] : s->mac_base;
    s->mac_n = 0;
    s->mac_or = 0;
    memset(s->mac_at, 0, sizeof(s->mac_at));
    memset(s->mac_val, 0, sizeof(s->mac_val));
}

static void aot_check_run(int b, uint32_t pc)
{
    static __typeof__(vu) pre, post;
    static uint8_t mem_pre[0x4000], mem_post[0x4000];
    static unsigned long mism, runs;
    static int kn_a;
    static __typeof__(*kcap) *ka;
    int end_after = -1, k;
    long g = 0;

    if (!kcap) {
        kcap = malloc(sizeof(*kcap) * KCAP_MAX);
        ka = malloc(sizeof(*kcap) * KCAP_MAX);
    }
    pre = vu;
    memcpy(mem_pre, vu1_mem, sizeof(vu1_mem));
    /* translated */
    kcap_on = 1;
    kcap_n = 0;
    branch_pending = 0;
    if (!aot_blobs[b].fn(pc, &end_after, &g))
        vu1_interp(end_after, g, pc);
    post = vu;
    memcpy(mem_post, vu1_mem, sizeof(vu1_mem));
    kn_a = kcap_n;
    memcpy(ka, kcap, sizeof(*kcap) * (kn_a < KCAP_MAX ? kn_a : KCAP_MAX));
    /* interpreted, from the same state */
    vu = pre;
    memcpy(vu1_mem, mem_pre, sizeof(vu1_mem));
    kcap_n = 0;
    branch_pending = 0;
    vu1_interp(-1, 0, pc);
    kcap_on = 0;
    runs++;
    {
        const char *what = NULL;
        static __typeof__(vu) na, nb;

        /* the translated code skips MAC flag writes no instruction can see
         * (vu1gen): compare the flag every later read starts from, not the
         * history or the sticky bits (which no game microcode reads) */
        na = post;
        nb = vu;
        mac_norm(&na);
        mac_norm(&nb);
        if (memcmp(&na, &nb, sizeof(vu)) != 0)
            what = "registers/state";
        else if (memcmp(mem_post, vu1_mem, sizeof(vu1_mem)) != 0)
            what = "VU1 memory";
        else if (kn_a != kcap_n)
            what = "kick count";
        else
            for (k = 0; k < kcap_n && k < KCAP_MAX && !what; k++)
                if (ka[k].addr != kcap[k].addr || memcmp(ka[k].mem, kcap[k].mem, sizeof(vu1_mem)) != 0)
                    what = "kicked packet";
        if (what && mism++ < 20)
            pc_log("VU1 AOT check: %s differs (%s, entry %u)", what, aot_blobs[b].name, pc);
        if (runs % 20000 == 0)
            pc_log("VU1 AOT check: %lu programs compared, %lu mismatches", runs, mism);
    }
    /* carry on with the interpreter's result */
    for (k = 0; k < kcap_n && k < KCAP_MAX; k++)
        gif_xgkick(kcap[k].mem, kcap[k].addr);
}
#endif

void vu1_exec(uint32_t pc)
{
    unsigned long long t_start = __builtin_ia32_rdtsc();
    static int mxcsr_set;
    int end_after = -1;
    long guard = 0;

    if (!mxcsr_set) {       /* the VU has no denormals: flush to zero, treat inputs as zero */
        _mm_setcsr(_mm_getcsr() | 0x8040);
        mxcsr_set = 1;
    }
    pc_stat_vu1++;
    pc &= 0x7FF;
    vu.pc = pc;
    branch_pending = 0;
#ifndef VU1_GEN
    if (aot_disabled < 0) {
        aot_disabled = getenv("XENO_PC_NO_VU1_AOT") != NULL;
        aot_check = getenv("XENO_PC_VU1_CHECK") != NULL;
    }
    {
        int b = code_owner[pc];

        if (!aot_disabled && b >= 0 && blob_owned[b] == aot_blobs[b].n && aot_check) {
            aot_check_run(b, pc);
            goto finished;
        }
        if (!aot_disabled && b >= 0 && blob_owned[b] == aot_blobs[b].n) {
            long g0 = 0;

            pc_stat_aot_calls++;
            if (aot_blobs[b].fn(pc, &end_after, &g0)) {
                guard = g0;
                pc_stat_pairs += guard;
                pc_prog_pairs[pc] += guard;
                pc_prog_calls[pc]++;
                goto finished;
            }
            guard = g0;     /* left the image: the interpreter carries on at vu.pc */
        } else {
            pc_stat_interp_calls++;
        }
    }
#endif
    vu1_interp(end_after, guard, pc);
#ifndef VU1_GEN
finished:
#endif
    /* program end: pending results land; flag histories collapse to bases */
    vu.cycle += 64;
    q_now();
    p_now();
    if (vu.clip_n) {
        vu.clip_base = clip_latest();
        vu.clip_n = 0;
    }
    if (vu.mac_n) {
        vu.mac_base = vu.mac_val[(vu.mac_n - 1) & (HIST - 1)];
        vu.mac_n = 0;
    }
    /* every register is ready: the next program starts with no stall
     * pending (vu1gen relies on it), and old ready times can never look
     * "later" once the 32-bit cycle wraps */
    {
        int r;

        for (r = 0; r < 32; r++)
            vu.vf_ready[r] = vu.cycle;
    }
    pc_tsc_vu1 += __builtin_ia32_rdtsc() - t_start;
}

__attribute__((constructor)) static void vu1_core_init(void)
{
#ifndef VU1_GEN
    memset(code_owner, -1, sizeof(code_owner));
#endif
}

/* ------------------------------------------------------------------ */
/* VIF1                                                                 */

static struct {
    uint32_t cl, wl, mode, mask, row[4], col[4];
    uint32_t base, ofst, tops, itops, dbf;
    uint32_t mark;
    uint32_t next_pc;
    /* command being collected */
    uint32_t cmd, need, have;
    uint32_t buf[0x40000 + 8];
} vif;

void vif1_reset(void)
{
    memset(&vif, 0, sizeof(vif));
    vif.cl = vif.wl = 1;
}

static void vif_start_vu(uint32_t pc, int cont)
{
    vu1_top = vif.tops;
    vu1_itop = vif.itops;
    vif.dbf ^= 1;
    vif.tops = vif.base + (vif.dbf ? vif.ofst : 0);
    vu1_exec(cont ? vif.next_pc : pc);
    vif.next_pc = (vu.pc + 1) & 0x7FF;   /* MSCNT resumes after the E-bit delay slot */
}

static uint32_t unpack_words(uint32_t code)
{
    uint32_t num = (code >> 16) & 0xFF, vn = (code >> 26) & 3, vl = (code >> 24) & 3;
    uint32_t bits = (32 >> vl) * (vn + 1), n;
    /* CL/WL of 0 mean 256, as in do_unpack: with the raw 0 a CL=0 unpack
     * was sized 0 words, its data then parsed as VIF commands (runaway VU1
     * programs, XGKICKs without EOP, a NULL unpack at the real-combat load) */
    uint32_t cl = vif.cl ? vif.cl : 256, wl = vif.wl ? vif.wl : 256;

    if (num == 0)
        num = 256;
    if (vn == 3 && vl == 3)
        bits = 16;      /* V4-5 */
    if (wl <= cl)
        n = num;
    else
        n = cl * (num / wl) + (num % wl < cl ? num % wl : cl);
    return (n * bits + 31) / 32;
}

/* Unmasked, mode 0 unpacks (the common case): one tight loop per format. */
static int unpack_fast(uint32_t code, const uint32_t *data)
{
    uint32_t num = (code >> 16) & 0xFF, vn = (code >> 26) & 3, vl = (code >> 24) & 3;
    int usn = (code >> 14) & 1, flg = (code >> 15) & 1;
    uint32_t addr = (code & 0x3FF) + (flg ? vif.tops : 0);
    uint32_t cl = vif.cl ? vif.cl : 256, wl = vif.wl ? vif.wl : 256;
    uint32_t i, k;
    const uint8_t *b = (const uint8_t *)data;

    if (((code >> 28) & 1) || vif.mode != 0 || wl > cl || (vn == 3 && vl == 3))
        return 0;
    if (num == 0)
        num = 256;
#define QADDR(i) (cl == wl ? addr + (i) : addr + ((i) / wl) * cl + ((i) % wl))
    switch ((vn << 2) | vl) {
    case 0xC:       /* V4-32 */
        for (i = 0; i < num; i++, b += 16)
            memcpy(mem_qw(QADDR(i)), b, 16);
        return 1;
    case 0x8:       /* V3-32: w keeps its value */
        for (i = 0; i < num; i++, b += 12)
            memcpy(mem_qw(QADDR(i)), b, 12);
        return 1;
    case 0x4:       /* V2-32: z = x, w = y */
        for (i = 0; i < num; i++, b += 8) {
            Vec *d = mem_qw(QADDR(i));
            memcpy(&d->u[0], b, 8);
            memcpy(&d->u[2], b, 8);
        }
        return 1;
    case 0x0:       /* S-32 */
        for (i = 0; i < num; i++, b += 4) {
            uint32_t v;
            memcpy(&v, b, 4);
            mem_qw(QADDR(i))->vi = (v4i){ (int)v, (int)v, (int)v, (int)v };
        }
        return 1;
    default:
        break;
    }
    /* 16- and 8-bit components */
    {
        uint32_t comps = vn + 1, w = 32 >> vl;

        if (w == 32)
            return 0;
        for (i = 0; i < num; i++) {
            uint32_t val[4];
            Vec *d = mem_qw(QADDR(i));

            for (k = 0; k < comps; k++) {
                if (w == 16) {
                    uint16_t h;
                    memcpy(&h, b, 2);
                    val[k] = usn ? h : (uint32_t)(int32_t)(int16_t)h;
                    b += 2;
                } else {
                    val[k] = usn ? *b : (uint32_t)(int32_t)(int8_t)*b;
                    b += 1;
                }
            }
            switch (vn) {
            case 0: d->u[0] = d->u[1] = d->u[2] = d->u[3] = val[0]; break;
            case 1: d->u[0] = d->u[2] = val[0]; d->u[1] = d->u[3] = val[1]; break;
            case 2: d->u[0] = val[0]; d->u[1] = val[1]; d->u[2] = val[2]; break;
            default: d->u[0] = val[0]; d->u[1] = val[1]; d->u[2] = val[2]; d->u[3] = val[3]; break;
            }
        }
    }
#undef QADDR
    return 1;
}

static void do_unpack(uint32_t code, const uint32_t *data)
{
    if (unpack_fast(code, data))
        return;
    {
    uint32_t num = (code >> 16) & 0xFF, vn = (code >> 26) & 3, vl = (code >> 24) & 3;
    int masked = (code >> 28) & 1, usn = (code >> 14) & 1, flg = (code >> 15) & 1;
    uint32_t addr = (code & 0x3FF) + (flg ? vif.tops : 0);
    uint32_t cl = vif.cl ? vif.cl : 256, wl = vif.wl ? vif.wl : 256;
    uint32_t i, bitpos = 0, cycle = 0;
    const uint8_t *bytes = (const uint8_t *)data;

    if (num == 0)
        num = 256;
    for (i = 0; i < num; i++) {
        uint32_t val[4] = { 0, 0, 0, 0 }, k;
        int from_data = wl <= cl || cycle < cl;
        Vec *dst;
        uint32_t qaddr;

        /* destination: skipping write advances by CL per WL block */
        if (wl <= cl)
            qaddr = addr + (i / wl) * cl + (i % wl);
        else
            qaddr = addr + i;
        dst = mem_qw(qaddr);
        if (from_data) {
            if (vn == 3 && vl == 3) {       /* V4-5: RGBA 5551 */
                uint16_t c = bytes[bitpos / 8] | bytes[bitpos / 8 + 1] << 8;
                val[0] = (c & 31) << 3;
                val[1] = ((c >> 5) & 31) << 3;
                val[2] = ((c >> 10) & 31) << 3;
                val[3] = (c >> 15) << 7;
                bitpos += 16;
            } else {
                uint32_t comps = vn + 1, w = 32 >> vl;

                for (k = 0; k < comps; k++) {
                    uint32_t raw;

                    if (w == 32) {
                        memcpy(&raw, bytes + bitpos / 8, 4);
                    } else if (w == 16) {
                        uint16_t h;
                        memcpy(&h, bytes + bitpos / 8, 2);
                        raw = usn ? h : (uint32_t)(int32_t)(int16_t)h;
                    } else {
                        uint8_t b = bytes[bitpos / 8];
                        raw = usn ? b : (uint32_t)(int32_t)(int8_t)b;
                    }
                    val[k] = raw;
                    bitpos += w;
                }
                if (vn == 0)
                    val[1] = val[2] = val[3] = val[0];
                else if (vn == 1) {
                    val[2] = val[0];
                    val[3] = val[1];
                }
            }
        }
        for (k = 0; k < 4; k++) {
            uint32_t m = masked ? (vif.mask >> ((cycle < 3 ? cycle : 3) * 8 + k * 2)) & 3 : 0;
            uint32_t v;

            if (!from_data && !masked)
                m = 1;      /* filling write without a mask writes the row */
            if (vn == 2 && k == 3 && from_data && !masked && !(vl == 3))
                continue;   /* V3: w keeps its value */
            switch (m) {
            case 0:
                v = val[k];
                if (vif.mode == 1)
                    v += vif.row[k];
                else if (vif.mode == 2) {
                    vif.row[k] += v;
                    v = vif.row[k];
                }
                dst->u[k] = v;
                break;
            case 1: dst->u[k] = vif.row[k]; break;
            case 2: dst->u[k] = vif.col[cycle < 3 ? cycle : 3]; break;
            default: break;
            }
        }
        if (++cycle >= wl)
            cycle = 0;
    }
}
}

unsigned long long pc_tsc_vifcat[4];      /* unpack, direct, mpg, other */

static void vif_exec_inner(uint32_t code, const uint32_t *data);

/* last VIF1 commands, dumped once when a VU1 program or kick goes wrong */
static struct { uint32_t code, cl, wl, tops, d0, d1; const void *src; } vif_hist[64];
static unsigned vif_hist_n;

void pc_vif_dump(const char *why)
{
    static int dumps;
    unsigned k;

    if (dumps++ >= 2)
        return;
    pc_log("VIF1 history (%s), oldest first:", why);
    for (k = vif_hist_n > 64 ? vif_hist_n - 64 : 0; k < vif_hist_n; k++) {
        const typeof(vif_hist[0]) *h = &vif_hist[k & 63];

        pc_log("  #%u %08x cmd %02x num %u imm %u | cl %u wl %u tops %u | data %08x %08x @%p", k, h->code,
               (h->code >> 24) & 0x7f, (h->code >> 16) & 0xff, h->code & 0xffff, h->cl, h->wl, h->tops, h->d0, h->d1, h->src);
    }
}

static void vif_exec(uint32_t code, const uint32_t *data)
{
    uint32_t cmd = (code >> 24) & 0x7F;
    {
        typeof(vif_hist[0]) *h = &vif_hist[vif_hist_n++ & 63];

        h->code = code; h->cl = vif.cl; h->wl = vif.wl; h->tops = vif.tops;
        h->d0 = data ? data[0] : 0; h->d1 = data ? data[1] : 0; h->src = data;
    }
    int cat = cmd >= 0x60 ? 0 : (cmd == 0x50 || cmd == 0x51) ? 1 : cmd == 0x4A ? 2 : 3;
    unsigned long long t0 = __builtin_ia32_rdtsc();

    vif_exec_inner(code, data);
    pc_tsc_vifcat[cat] += __builtin_ia32_rdtsc() - t0;
}

static void vif_exec_inner(uint32_t code, const uint32_t *data)
{
    uint32_t cmd = (code >> 24) & 0x7F, imm = code & 0xFFFF, num = (code >> 16) & 0xFF;

    switch (cmd) {
    case 0x00: break;
    case 0x01: vif.cl = imm & 0xFF; vif.wl = (imm >> 8) & 0xFF; break;
    case 0x02: vif.ofst = imm & 0x3FF; vif.dbf = 0; vif.tops = vif.base; break;
    case 0x03: vif.base = imm & 0x3FF; break;
    case 0x04: vif.itops = imm & 0x3FF; break;
    case 0x05: vif.mode = imm & 3; break;
    case 0x06: break;   /* MSKPATH3 */
    case 0x07: vif.mark = imm; break;
    case 0x10: case 0x11: case 0x13: break;    /* FLUSHE/FLUSH/FLUSHA: VU1 already done */
    case 0x14: case 0x15: vif_start_vu(imm, 0); break;
    case 0x17: vif_start_vu(0, 1); break;
    case 0x20: vif.mask = data[0]; break;
    case 0x30: memcpy(vif.row, data, 16); break;
    case 0x31: memcpy(vif.col, data, 16); break;
    case 0x4A: {
        uint32_t n = num ? num : 256;
        uint32_t at = (imm * 8) & 0x3FFF;

        if (at + n * 8 <= sizeof(vu1_code))
            memcpy(vu1_code + at, data, n * 8);
        else {
            uint32_t first = sizeof(vu1_code) - at;
            memcpy(vu1_code + at, data, first);
            memcpy(vu1_code, (const uint8_t *)data + first, n * 8 - first);
        }
        vu1_code_changed(at / 8, n);
#ifndef VU1_GEN
        aot_note_mpg(at / 8, n, data);
#endif
        if (getenv("XENO_PC_TRACE_MPG")) {
            uint32_t h = 2166136261u, k;
            for (k = 0; k < n * 8; k++)
                h = (h ^ ((const uint8_t *)data)[k]) * 16777619u;
            pc_log("MPG at %u, %u instrs, src %p, fnv %08x", at / 8, n, (const void *)data, h);
        }
        break;
    }
    case 0x50: case 0x51:
        gif_transfer(2, data, imm ? imm : 65536);
        break;
    default:
        if (cmd >= 0x60)
            do_unpack(code, data);
        else {
#ifndef VU1_GEN
            extern void pc_dma_bad_vif(uint32_t);
            pc_dma_bad_vif(code);
            pc_vif_dump("impossible VIF command");
#endif
            if (pc_trace)
                pc_log("VIF1: unknown command 0x%08x", code);
        }
        break;
    }
}

static uint32_t vif_data_words(uint32_t code)
{
    uint32_t cmd = (code >> 24) & 0x7F, imm = code & 0xFFFF, num = (code >> 16) & 0xFF;

    switch (cmd) {
    case 0x20: return 1;
    case 0x30: case 0x31: return 4;
    case 0x4A: return (num ? num : 256) * 2;
    case 0x50: case 0x51: return (imm ? imm : 65536) * 4;
    default: return cmd >= 0x60 ? unpack_words(code) : 0;
    }
}

void vif1_transfer(const uint32_t *w, uint32_t count)
{
    uint32_t i = 0;

    while (i < count) {
        if (vif.need == 0) {
            vif.cmd = w[i++];
            vif.need = vif_data_words(vif.cmd);
            vif.have = 0;
            if (vif.need == 0) {
                vif_exec(vif.cmd, NULL);
                continue;
            }
            if (vif.need > 0x40000) {
                pc_log("VIF1: command 0x%08x wants %u words, dropped", vif.cmd, vif.need);
                vif.need = 0;
                continue;
            }
        }
        if (vif.have == 0 && count - i >= vif.need) {     /* whole command here: no copy */
            uint32_t n = vif.need;

            vif.need = 0;
            vif_exec(vif.cmd, w + i);
            i += n;
            continue;
        }
        {
            uint32_t take = count - i < vif.need - vif.have ? count - i : vif.need - vif.have;

            memcpy(vif.buf + vif.have, w + i, take * 4);
            vif.have += take;
            i += take;
            if (vif.have == vif.need) {
                vif.need = 0;
                vif_exec(vif.cmd, vif.buf);
            }
        }
    }
}

__attribute__((constructor)) static void vu1_init(void)
{
    vif1_reset();
    vu.vf[0].f[3] = 1.0f;
}

#ifdef VU1_GEN
/* ------------------------------------------------------------------ */
/* vu1gen: writes vu1_aot.inc, the game's VU1 microprograms as C.       */
/*                                                                      */
/* Each microcode packet (a VIF stream of MPG chunks, linked from the  */
/* retail data) is replayed into an image of VU1 code memory; every    */
/* pair is decoded with the interpreter's own decoder and emitted as   */
/* pair_body() with a constant Dec, plus the same per-pair sequencing  */
/* as vu1_interp (delay slots, E bit, guard). Jumps inside the image   */
/* are direct gotos; anything that leaves it returns to the            */
/* interpreter, which continues from vu.pc.                            */

#define BLOBS(X) X(NewVu1AddEnv) X(NewVu1Add) X(NewVu1Drop) X(NewVu1Env) X(NewVu1) X(NewVu1Pro) X(NewVu1TexEnv)
#define DECL(n) extern unsigned char PacketData##n##MicroCode[], PacketSize##n##MicroCode[];
BLOBS(DECL)

static void emit_dec(const Dec *d)
{
    printf("{ .uop = %u, .opk = %u, .bc = %u, .dest = %u, .fd = %u, .fs = %u, .ft = %u, .to_acc = %u, "
           ".setmac = %u, .scale = %u, .lop = %u, .ldest = %u, .it = %u, .is = %u, .id = %u, .fsf = %u, "
           ".ftf = %u, .ibit = %u, .ebit = %u, .ns = %u, .imm = %d, .loi = %a }",
           d->uop, d->opk, d->bc, d->dest, d->fd, d->fs, d->ft, d->to_acc, d->setmac, d->scale, d->lop,
           d->ldest, d->it, d->is, d->id, d->fsf, d->ftf, d->ibit, d->ebit, d->ns, (int)d->imm, (double)d->loi);
}

static int is_branch(const Dec *d)
{
    return !d->ibit && d->lop >= L_B && d->lop <= L_IBGEZ;
}

/* ---- static analysis of an image (pairs 0..n-1 of vu1_code) ----
 *
 * Successors of a pair as the translated code runs them. EXIT: the program
 * ends or the interpreter takes over; IND: JR/JALR, which may land on any
 * pair (the targets come from VU memory). A delay slot also falls through
 * to the next pair, as it does when reached by a jump instead of its
 * branch. */
enum { S_EXIT = -1, S_IND = -2 };

static int succs(uint32_t p, uint32_t n, int *s)
{
    const Dec *d = decode(p);
    int k = 0;

    if (d->ebit) {
        s[k++] = S_EXIT;
        return k;
    }
    if (p > 0 && is_branch(decode(p - 1))) {
        const Dec *b = decode(p - 1);

        if (b->lop == L_JR || b->lop == L_JALR)
            s[k++] = S_IND;
        else
            s[k++] = (uint32_t)b->imm < n ? b->imm : S_EXIT;
    }
    s[k++] = p + 1 < n ? (int)(p + 1) : S_EXIT;
    return k;
}

static int writes_mac(const Dec *d) { return d->uop != U_NOP && d->setmac; }

static int reads_mac(const Dec *d)
{
    return !d->ibit && ((d->lop >= L_FSEQ && d->lop <= L_FSOR && d->lop != L_FSSET) ||
                        (d->lop >= L_FMEQ && d->lop <= L_FMOR));
}

/* a status read that sees the sticky bits (accumulated from every MAC
 * write since FSSET): with one anywhere, no MAC write may be skipped */
static int reads_sticky(const Dec *d)
{
    return !d->ibit && (d->lop == L_FSEQ || d->lop == L_FSOR || (d->lop == L_FSAND && (d->imm & 0xFC0)));
}

/* Can the MAC flag written by pair p ever be read? A read sees the newest
 * write that is visible (4 cycles old), so a write is dead once some later
 * write is at least 4 pairs (so at least 4 cycles) before every read it
 * could reach. Ends and indirect jumps count as reads (the next program,
 * or code that cannot be followed, may look). State: pairs since the first
 * later write, 4 = none yet. */
static int mac_live(uint32_t p, uint32_t n)
{
    static uint8_t seen[2048][5];
    static struct { int q, d; } st[2048 * 5];
    int sp = 0, s[2], k, ns;

    memset(seen, 0, sizeof(seen));
    ns = succs(p, n, s);
    for (k = 0; k < ns; k++) {
        if (s[k] < 0)
            return 1;
        st[sp].q = s[k];
        st[sp++].d = 4;
        seen[s[k]][4] = 1;
    }
    while (sp > 0) {
        int q = st[--sp].q, dd = st[sp].d;
        const Dec *d = decode(q);

        if (reads_mac(d))
            return 1;           /* dd < 4 here: not shadowed yet */
        if (dd == 4 && writes_mac(d))
            dd = 0;
        if (dd < 4 && ++dd >= 4)
            continue;           /* shadowed on this path */
        ns = succs(q, n, s);
        for (k = 0; k < ns; k++) {
            if (s[k] < 0)
                return 1;
            if (!seen[s[k]][dd]) {
                seen[s[k]][dd] = 1;
                st[sp].q = s[k];
                st[sp++].d = dd;
            }
        }
    }
    return 0;
}

/* vf registers a pair writes: the upper result and the lower destination */
static uint32_t vf_writes(const Dec *d)
{
    uint32_t m = 0;

    if (d->uop != U_NOP && d->uop != U_CLIP && d->uop != U_OPMULA && !d->to_acc && d->fd)
        m |= 1u << d->fd;
    if (!d->ibit && d->it)
        switch (d->lop) {
        case L_LQ: case L_MOVE: case L_MR32: case L_LQI: case L_LQD: case L_MFIR:
        case L_RNEXT: case L_RGET: case L_MFP:
            m |= 1u << d->it;
            break;
        default:
            break;
        }
    return m;
}

/* For each pair, pairs since each vf register was last written, at least
 * (capped at 4). A program starts with every register ready (vu1_exec), and
 * any pair may follow a JR/JALR delay slot. A read with 4 cannot stall. */
static void stall_free(uint32_t n, uint8_t (*in)[32])
{
    static uint8_t out[2048][32];
    uint8_t ind[32];
    uint32_t p;
    int changed = 1, r, k;

    memset(in, 4, 2048 * 32);
    while (changed) {
        changed = 0;
        for (p = 0; p < n; p++) {
            uint32_t w = vf_writes(decode(p));

            for (r = 0; r < 32; r++)
                out[p][r] = (w >> r) & 1 ? 1 : in[p][r] + 1 > 4 ? 4 : in[p][r] + 1;
        }
        memset(ind, 4, sizeof(ind));
        for (p = 0; p < n; p++) {
            int s[2], ns = succs(p, n, s);

            for (k = 0; k < ns; k++)
                if (s[k] == S_IND)
                    for (r = 0; r < 32; r++)
                        if (out[p][r] < ind[r])
                            ind[r] = out[p][r];
        }
        for (p = 0; p < n; p++) {
            int s[2], ns = succs(p, n, s);

            for (k = 0; k < ns; k++)
                if (s[k] >= 0)
                    for (r = 0; r < 32; r++)
                        if (out[p][r] < in[s[k]][r]) {
                            in[s[k]][r] = out[p][r];
                            changed = 1;
                        }
            for (r = 0; r < 32; r++)
                if (ind[r] < in[p][r]) {
                    in[p][r] = ind[r];
                    changed = 1;
                }
        }
    }
}

static int sticky_anywhere;     /* some image reads the sticky status bits */

/* replays a microcode packet's MPGs into vu1_code; returns the image size */
static uint32_t load_blob(const char *name, const uint8_t *packet, uint32_t qwc)
{
    const uint32_t *w = (const uint32_t *)packet;
    uint32_t nwords = qwc * 4, i = 0, n = 0;

    memset(vu1_code, 0, sizeof(vu1_code));
    vif1_reset();
    while (i < nwords) {
        uint32_t code = w[i++], cmd = (code >> 24) & 0x7F;

        if (cmd == 0x4A) {
            uint32_t num = ((code >> 16) & 0xFF) ? ((code >> 16) & 0xFF) : 256, at = code & 0x7FF;

            if (at + num > 2048 || i + num * 2 > nwords) {
                fprintf(stderr, "vu1gen: %s: MPG out of range\n", name);
                exit(1);
            }
            memcpy(vu1_code + at * 8, w + i, num * 8);
            if (at + num > n)
                n = at + num;
            i += num * 2;
        } else {
            i += vif_data_words(code);
        }
    }
    vu1_code_changed(0, 2048);
    return n;
}

static void gen_blob(int idx, const char *name, const uint8_t *packet, uint32_t qwc)
{
    uint32_t n = load_blob(name, packet, qwc), p;

    printf("/* %s: %u pairs from PacketData%sMicroCode */\n", name, n, name);
    {
        /* No microcode bytes in the program: the image is rebuilt at start-up
         * from the packet (filled from the user's disc, see link_glue.py) using
         * this MPG layout, and checked against the hash. */
        const uint32_t *w = (const uint32_t *)packet;
        uint32_t nwords = qwc * 4, i = 0;
        unsigned long long h = 0xcbf29ce484222325ull;

        printf("static uint64_t aot_img_%d[%u];\n", idx, n);
        printf("static const uint32_t aot_mpg_%d[] = {", idx);
        while (i < nwords) {
            uint32_t code = w[i++], cmd = (code >> 24) & 0x7F;

            if (cmd == 0x4A) {
                uint32_t num = ((code >> 16) & 0xFF) ? ((code >> 16) & 0xFF) : 256;
                printf(" %u, %u, %u,", i, code & 0x7FF, num);
                i += num * 2;
            } else {
                i += vif_data_words(code);
            }
        }
        printf(" 0xffffffffu };\n");
        for (p = 0; p < n * 8; p++)
            h = (h ^ vu1_code[p]) * 0x100000001b3ull;
        printf("#define AOT_IMG_FNV_%d 0x%016llxull\n\n", idx, h);
    }
    printf("static int aot_fn_%d(uint32_t start, int *end_after_io, long *guard_io)\n{\n", idx);
    printf("    static void *const tbl[%u] = {", n);
    for (p = 0; p < n; p++)
        printf("%s&&P%u", p == 0 ? "\n        " : p % 8 ? ", " : ",\n        ", p);
    printf("\n    };\n    int end_after = *end_after_io;\n    long guard = *guard_io;\n    int bpend = branch_pending, btgt = branch_target;\n\n");
    printf("#define AOT_JUMP(t) do { uint32_t t_ = (t); if (t_ < %uu && guard < VU1_GUARD) goto *tbl[t_]; vu.pc = t_; goto out; } while (0)\n", n);
    printf("    goto *tbl[start];\n");
    /* A branch in a delay slot makes its target run as that branch's delay
     * slot, which the static sequencing below cannot see: such images keep
     * the generic per-pair sequencing everywhere. */
    {
        int generic = 0;

        static uint8_t in[2048][32];
        int ndead = 0, nmac = 0, nsafe = 0, nreads = 0;

        for (p = 1; p < n; p++)
            if (is_branch(decode(p - 1)) && is_branch(decode(p)))
                generic = 1;
        if (generic)
            fprintf(stderr, "vu1gen: %s: branch in a delay slot, generic sequencing\n", name);
        else
            stall_free(n, in);
        for (p = 0; p < n; p++) {
            Dec dv = *decode(p);
            const Dec *d = &dv;

            /* flag writes nothing can see, and reads that cannot stall
             * (the static sequencing above is what both analyses assume) */
            if (!generic) {
                if (writes_mac(d)) {
                    nmac++;
                    if (!sticky_anywhere && !mac_live(p, n)) {
                        dv.setmac = 0;
                        ndead++;
                    }
                }
                if (in[p][d->fs] >= 4) dv.ns |= NS_UFS;
                if (in[p][d->ft] >= 4) dv.ns |= NS_UFT;
                if (in[p][d->is] >= 4) dv.ns |= NS_LIS;
                if (in[p][d->it] >= 4) dv.ns |= NS_LIT;
                nsafe += __builtin_popcount(dv.ns);
                nreads += 4;
            }
            int slot = generic || (p > 0 && is_branch(decode(p - 1)));
            const Dec *b = p > 0 ? decode(p - 1) : NULL;

            printf("P%u: {\n    static const Dec d = ", p);
            emit_dec(d);
            printf(";\n");
            if (slot)
                printf("    int take = bpend, target = btgt;\n    bpend = 0;\n");
            printf("    pair_body(&d, %u, &bpend, &btgt);\n", p);
            printf("    vu.cycle++; guard++;\n");
            if (d->ebit) {
                /* the next pair to run is the last: the interpreter runs it */
                if (slot)
                    printf("    vu.pc = take ? (uint32_t)target : %uu;\n", (p + 1) & 0x7FF);
                else
                    printf("    vu.pc = %uu;\n", (p + 1) & 0x7FF);
                printf("    end_after = 0;\n    goto out;\n}\n");
                continue;
            }
            if (slot) {
                if (!generic && b && b->lop != L_JR && b->lop != L_JALR && (uint32_t)b->imm < n)
                    printf("    if (take) { if (guard < VU1_GUARD) goto P%d; vu.pc = %du; goto out; }\n", (int)b->imm, (int)b->imm);
                else
                    printf("    if (take) AOT_JUMP(target);\n");
            }
            if (p + 1 == n)
                printf("    AOT_JUMP(%u);\n", (p + 1) & 0x7FF);
            printf("}\n");
        }
        fprintf(stderr, "vu1gen: %s: %d of %d MAC writes dead, %d of %d register reads stall-free\n",
                name, ndead, nmac, nsafe, nreads);
    }
    printf("#undef AOT_JUMP\n");
    printf("out:\n    branch_pending = bpend;\n    branch_target = btgt;\n    *end_after_io = end_after;\n    *guard_io = guard;\n    return 0;\n");
    printf("done:\n    *end_after_io = end_after;\n    *guard_io = guard;\n    return 1;\n}\n\n");
}

int main(void)
{
    int idx = 0;

    printf("/* Generated by vu1gen (pc/src/pc_vu1.c, VU1_GEN): do not edit. */\n\n");
#define STICKY(nm) { uint32_t n_ = load_blob(#nm, PacketData##nm##MicroCode, *(uint32_t *)PacketSize##nm##MicroCode), p_; \
                     for (p_ = 0; p_ < n_; p_++) if (reads_sticky(decode(p_))) sticky_anywhere = 1; }
    BLOBS(STICKY)
    if (sticky_anywhere)
        fprintf(stderr, "vu1gen: a status read sees the sticky bits: every MAC write kept\n");
#define GEN(n) gen_blob(idx++, #n, PacketData##n##MicroCode, *(uint32_t *)PacketSize##n##MicroCode);
    BLOBS(GEN)
    printf("#define AOT_NBLOBS %d\n", idx);
#define EXT(n) printf("extern unsigned char PacketData%sMicroCode[];\n", #n);
    BLOBS(EXT)
    printf("static const struct {\n    const uint64_t *img;\n    uint32_t n;\n"
           "    int (*fn)(uint32_t, int *, long *);\n    const uint8_t *packet;\n    uint32_t packet_bytes;\n"
           "    const char *name;\n} aot_blobs[AOT_NBLOBS] = {\n");
    idx = 0;
#define TAB(n) printf("    { aot_img_%d, sizeof(aot_img_%d) / 8, aot_fn_%d, PacketData%sMicroCode, %u, \"%s\" },\n", \
                      idx, idx, idx, #n, *(uint32_t *)PacketSize##n##MicroCode * 16, #n); idx++;
    BLOBS(TAB)
    printf("};\n");
    printf("static const uint32_t *const aot_mpg[AOT_NBLOBS] = {");
    for (int k = 0; k < idx; k++)
        printf(" aot_mpg_%d,", k);
    printf(" };\nstatic const unsigned long long aot_img_fnv[AOT_NBLOBS] = {");
    for (int k = 0; k < idx; k++)
        printf(" AOT_IMG_FNV_%d,", k);
    printf(" };\n");
    return 0;
}
#endif
