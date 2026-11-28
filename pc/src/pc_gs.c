/*
 * PC port: software Graphics Synthesizer and GIF.
 *
 * The GS is emulated at the register level: 4 MiB of local memory with the
 * real swizzled page/block/column layouts (the game uploads every texture as
 * PSMCT32 and samples it as PSMT8/PSMT4, so the layout has to be exact), the
 * host<->local and local<->local transfers, CLUT loading and a rasterizer for
 * all primitive types with texture mapping (UV and STQ, nearest/bilinear,
 * every wrap mode), the texture functions, fog, alpha/destination/depth tests,
 * alpha blending, frame/z masks and scissoring.
 *
 * Rasterization runs on worker threads: the GIF/register front end (on the
 * device thread) turns every primitive into a command carrying a snapshot of
 * the state it needs, and each worker executes all commands in order but only
 * draws the rows of its own interleaved 16-line bands, so per-pixel ordering
 * is exactly sequential. The front end waits for the workers to drain before
 * anything that reads or writes local memory out of band: transfers, the
 * display readout, and drawing from (or loading a CLUT from) pages that were
 * rendered to since the last drain.
 *
 * Simplifications: no antialiasing, no dithering, no mipmapping (LOD 0
 * only), no texture cache emulation, no field-accurate interlace.
 */
#include <math.h>
#include <pthread.h>
#include <sched.h>
#include <unistd.h>
#include <linux/futex.h>
#include <sys/syscall.h>

#include "pc_platform.h"
#include "pc_gs.h"
#include "pc_fbimg.h"

uint32_t gs_mem[GS_MEM_WORDS] __attribute__((aligned(64)));
unsigned int gs_stat_prims, gs_stat_pixels, gs_stat_kicks;

/* ------------------------------------------------------------------ */
/* swizzle tables                                                       */

static const uint8_t blk32[4][8] = {
    { 0, 1, 4, 5, 16, 17, 20, 21 }, { 2, 3, 6, 7, 18, 19, 22, 23 },
    { 8, 9, 12, 13, 24, 25, 28, 29 }, { 10, 11, 14, 15, 26, 27, 30, 31 },
};
static const uint8_t blkz32[4][8] = {
    { 24, 25, 28, 29, 8, 9, 12, 13 }, { 26, 27, 30, 31, 10, 11, 14, 15 },
    { 16, 17, 20, 21, 0, 1, 4, 5 }, { 18, 19, 22, 23, 2, 3, 6, 7 },
};
static const uint8_t blk16[8][4] = {
    { 0, 2, 8, 10 }, { 1, 3, 9, 11 }, { 4, 6, 12, 14 }, { 5, 7, 13, 15 },
    { 16, 18, 24, 26 }, { 17, 19, 25, 27 }, { 20, 22, 28, 30 }, { 21, 23, 29, 31 },
};
static const uint8_t blk16s[8][4] = {
    { 0, 2, 16, 18 }, { 1, 3, 17, 19 }, { 8, 10, 24, 26 }, { 9, 11, 25, 27 },
    { 4, 6, 20, 22 }, { 5, 7, 21, 23 }, { 12, 14, 28, 30 }, { 13, 15, 29, 31 },
};
static const uint8_t blkz16[8][4] = {
    { 24, 26, 16, 18 }, { 25, 27, 17, 19 }, { 28, 30, 20, 22 }, { 29, 31, 21, 23 },
    { 8, 10, 0, 2 }, { 9, 11, 1, 3 }, { 12, 14, 4, 6 }, { 13, 15, 5, 7 },
};
static const uint8_t blkz16s[8][4] = {
    { 24, 26, 8, 10 }, { 25, 27, 9, 11 }, { 16, 18, 0, 2 }, { 17, 19, 1, 3 },
    { 28, 30, 12, 14 }, { 29, 31, 13, 15 }, { 20, 22, 4, 6 }, { 21, 23, 5, 7 },
};
#define blk8 blk32
#define blk4 blk16

static uint8_t col32[8][8];
static uint8_t col16[8][16];
static uint8_t col8[16][16];
static uint16_t col4[16][32];

static void gs_build_tables(void)
{
    static const uint8_t c32[8] = { 0, 1, 4, 5, 8, 9, 12, 13 };
    static const uint8_t c16[16] = { 0, 2, 8, 10, 16, 18, 24, 26, 1, 3, 9, 11, 17, 19, 25, 27 };
    static const uint8_t c8[16] = { 0, 4, 16, 20, 32, 36, 48, 52, 2, 6, 18, 22, 34, 38, 50, 54 };
    static const uint8_t c4[32] = { 0, 8, 32, 40, 64, 72, 96, 104, 2, 10, 34, 42, 66, 74, 98, 106,
                                    4, 12, 36, 44, 68, 76, 100, 108, 6, 14, 38, 46, 70, 78, 102, 110 };
    int x, y;

    for (y = 0; y < 8; y++)
        for (x = 0; x < 8; x++)
            col32[y][x] = c32[x] + (y & 1) * 2 + (y >> 1) * 16;
    for (y = 0; y < 8; y++)
        for (x = 0; x < 16; x++)
            col16[y][x] = c16[x] + (y & 1) * 4 + (y >> 1) * 32;
    for (y = 0; y < 16; y++) {
        int col = y >> 2, rr = y & 3;

        for (x = 0; x < 16; x++) {
            int xi = (col & 1) ? (x ^ 4) : x;
            int v = (rr & 2) ? c8[xi ^ 4] + 1 : c8[xi];

            col8[y][x] = v + (rr & 1) * 8 + col * 64;
        }
        for (x = 0; x < 32; x++) {
            int xi = (col & 1) ? (x ^ 4) : x;
            int v = (rr & 2) ? c4[xi ^ 4] + 1 : c4[xi];

            col4[y][x] = v + (rr & 1) * 16 + col * 128;
        }
    }
}

/* ------------------------------------------------------------------ */
/* local memory addressing                                              */

enum {
    PSMCT32 = 0x00, PSMCT24 = 0x01, PSMCT16 = 0x02, PSMCT16S = 0x0A,
    PSMT8 = 0x13, PSMT4 = 0x14, PSMT8H = 0x1B, PSMT4HL = 0x24, PSMT4HH = 0x2C,
    PSMZ32 = 0x30, PSMZ24 = 0x31, PSMZ16 = 0x32, PSMZ16S = 0x3A,
};

#define MEMMASK (GS_MEM_WORDS - 1)
#define INL static inline __attribute__((always_inline))

INL int ifloor(float f) { int i = (int)f; return i - (f < (float)i); }
INL int iceil(float f) { int i = (int)f; return i + (f > (float)i); }


INL uint32_t addr32(uint32_t bp, uint32_t bw, int x, int y, const uint8_t (*bt)[8])
{
    uint32_t page = (uint32_t)(y >> 5) * bw + (uint32_t)(x >> 6);

    return ((bp + page * 32 + bt[(y >> 3) & 3][(x >> 3) & 7]) * 64 + col32[y & 7][x & 7]) & MEMMASK;
}

/* returns a halfword index */
INL uint32_t addr16(uint32_t bp, uint32_t bw, int x, int y, const uint8_t (*bt)[4])
{
    uint32_t page = (uint32_t)(y >> 6) * bw + (uint32_t)(x >> 6);

    return ((bp + page * 32 + bt[(y >> 3) & 7][(x >> 4) & 3]) * 128 + col16[y & 7][x & 15]) & (MEMMASK * 2 + 1);
}

/* returns a byte index */
INL uint32_t addr8(uint32_t bp, uint32_t bw, int x, int y)
{
    uint32_t pw = bw >> 1 ? bw >> 1 : 1;
    uint32_t page = (uint32_t)(y >> 6) * pw + (uint32_t)(x >> 7);

    return ((bp + page * 32 + blk8[(y >> 4) & 3][(x >> 4) & 7]) * 256 + col8[y & 15][x & 15]) & (MEMMASK * 4 + 3);
}

/* returns a nibble index */
INL uint32_t addr4(uint32_t bp, uint32_t bw, int x, int y)
{
    uint32_t pw = bw >> 1 ? bw >> 1 : 1;
    uint32_t page = (uint32_t)(y >> 7) * pw + (uint32_t)(x >> 7);

    return ((bp + page * 32 + blk4[(y >> 4) & 7][(x >> 5) & 3]) * 512 + col4[y & 15][x & 31]) & (MEMMASK * 8 + 7);
}

/* Word / nibble addresses for code outside the GS (pc_buttons.c patches the
 * font image through them). */
uint32_t gs_addr32_ct(uint32_t bp, uint32_t bw, int x, int y) { return addr32(bp, bw, x, y, blk32); }
uint32_t gs_addr4_t4(uint32_t bp, uint32_t bw, int x, int y) { return addr4(bp, bw, x, y); }

static inline uint16_t *mem16(void) { return (uint16_t *)gs_mem; }
static inline uint8_t *mem8(void) { return (uint8_t *)gs_mem; }

/* Raw pixel value in the format's own width. */
INL uint32_t read_raw(uint32_t bp, uint32_t bw, uint32_t psm, int x, int y)
{
    switch (psm) {
    case PSMCT32: case PSMCT24: return gs_mem[addr32(bp, bw, x, y, blk32)];
    case PSMZ32: case PSMZ24: return gs_mem[addr32(bp, bw, x, y, blkz32)];
    case PSMCT16: return mem16()[addr16(bp, bw, x, y, blk16)];
    case PSMCT16S: return mem16()[addr16(bp, bw, x, y, blk16s)];
    case PSMZ16: return mem16()[addr16(bp, bw, x, y, blkz16)];
    case PSMZ16S: return mem16()[addr16(bp, bw, x, y, blkz16s)];
    case PSMT8: return mem8()[addr8(bp, bw, x, y)];
    case PSMT4: {
        uint32_t n = addr4(bp, bw, x, y);
        return (mem8()[n >> 1] >> ((n & 1) * 4)) & 15;
    }
    case PSMT8H: return gs_mem[addr32(bp, bw, x, y, blk32)] >> 24;
    case PSMT4HL: return (gs_mem[addr32(bp, bw, x, y, blk32)] >> 24) & 15;
    case PSMT4HH: return gs_mem[addr32(bp, bw, x, y, blk32)] >> 28;
    }
    return 0;
}

INL void write_raw(uint32_t bp, uint32_t bw, uint32_t psm, int x, int y, uint32_t v)
{
    uint32_t a;

    switch (psm) {
    case PSMCT32: gs_mem[addr32(bp, bw, x, y, blk32)] = v; break;
    case PSMZ32: gs_mem[addr32(bp, bw, x, y, blkz32)] = v; break;
    case PSMCT24: a = addr32(bp, bw, x, y, blk32); gs_mem[a] = (gs_mem[a] & 0xFF000000u) | (v & 0xFFFFFF); break;
    case PSMZ24: a = addr32(bp, bw, x, y, blkz32); gs_mem[a] = (gs_mem[a] & 0xFF000000u) | (v & 0xFFFFFF); break;
    case PSMCT16: mem16()[addr16(bp, bw, x, y, blk16)] = (uint16_t)v; break;
    case PSMCT16S: mem16()[addr16(bp, bw, x, y, blk16s)] = (uint16_t)v; break;
    case PSMZ16: mem16()[addr16(bp, bw, x, y, blkz16)] = (uint16_t)v; break;
    case PSMZ16S: mem16()[addr16(bp, bw, x, y, blkz16s)] = (uint16_t)v; break;
    case PSMT8: mem8()[addr8(bp, bw, x, y)] = (uint8_t)v; break;
    case PSMT4: {
        uint32_t n = addr4(bp, bw, x, y);
        uint8_t *b = &mem8()[n >> 1];
        *b = (n & 1) ? (uint8_t)((*b & 0x0F) | (v << 4)) : (uint8_t)((*b & 0xF0) | (v & 15));
        break;
    }
    case PSMT8H: a = addr32(bp, bw, x, y, blk32); gs_mem[a] = (gs_mem[a] & 0x00FFFFFFu) | (v << 24); break;
    case PSMT4HL: a = addr32(bp, bw, x, y, blk32); gs_mem[a] = (gs_mem[a] & 0xF0FFFFFFu) | ((v & 15) << 24); break;
    case PSMT4HH: a = addr32(bp, bw, x, y, blk32); gs_mem[a] = (gs_mem[a] & 0x0FFFFFFFu) | ((v & 15) << 28); break;
    }
}

INL uint32_t c16to32(uint32_t c, int alpha_full)
{
    uint32_t r = (c & 31) << 3, g = ((c >> 5) & 31) << 3, b = ((c >> 10) & 31) << 3;

    return r | g << 8 | b << 16 | ((c & 0x8000) ? (alpha_full ? 0xFFu : 0x80u) : 0) << 24;
}

INL uint32_t c32to16(uint32_t c)
{
    return ((c >> 3) & 31) | (((c >> 11) & 31) << 5) | (((c >> 19) & 31) << 10) | ((c >> 16) & 0x8000);
}

uint32_t gs_read_pixel32(uint32_t bp, uint32_t bw, uint32_t psm, int x, int y)
{
    uint32_t v = read_raw(bp, bw, psm, x, y);

    if (psm == PSMCT16 || psm == PSMCT16S)
        return c16to32(v, 0);
    return v;
}

/* ------------------------------------------------------------------ */
/* registers                                                            */

typedef struct {
    uint64_t tex0, clamp, tex1, xyoffset, scissor, alpha, test, fba, frame, zbuf;
} GsCtx;

static GsCtx ctx[2];
static uint64_t r_prim, r_prmode, r_prmodecont = 1, r_texclut, r_texa, r_fogcol, r_colclamp = 1, r_pabe, r_dthe;
static uint64_t r_bitbltbuf, r_trxpos, r_trxreg, r_trxdir;
static uint32_t cur_r = 0x80, cur_g = 0x80, cur_b = 0x80, cur_a = 0x80, cur_f;
static float cur_q = 1.0f, cur_s, cur_t;
/* PACKED ST only latches its Q; the next PACKED RGBAQ moves it into RGBAQ.Q
 * (as on the GS and in PCSX2). The drop-shadow packets (act_3.c) leave junk
 * in their ST Q words and rely on this: applied at once, the framebuffer
 * lookup missed the shadow mask and every limb darkened again (streaks off
 * the player). Not in the recording state: replays start it at 1.0. */
static float st_q = 1.0f;
static uint32_t cur_u, cur_v;
static __thread uint32_t cbp0, cbp1;
static __thread uint32_t clut[512];       /* per worker: 32-bit entries */
static __thread int clut_is16;
static __thread int band_id, band_count = 1;
/* Which pixels this worker draws: its own 8-line bands (own_mode 0), its own
 * 8-column strips (1, self-feedback sprites only) or everything (2). */
static __thread int own_mode;
static int band_sh = 3;     /* band height 1 << band_sh lines (XENO_PC_GS_BAND_LINES) */
#define OWN_ROW(y) (own_mode || (((y) >> band_sh) % band_count) == band_id)
#define OWN_COL(x) (own_mode != 1 || (((x) >> 3) % band_count) == band_id)
/* Self-feedback sprite (samples the buffer it draws into, see fbk_prepare):
 * texels inside the drawn rectangle that sequential raster order has not
 * reached yet are read from the snapshot taken before the draw. */
static uint32_t gs_snap[GS_MEM_WORDS] __attribute__((aligned(64)));
static __thread int fbk_on, fbk_px, fbk_py;
static int fbk_x0, fbk_x1, fbk_y0, fbk_y1;

#define BITS(v, lo, n) ((uint32_t)(((v) >> (lo)) & ((1ull << (n)) - 1)))

typedef struct {
    float x, y;         /* window coordinates (pixels) */
    double z;
    float r, g, b, a, f;
    float s, t, q;
    float u, v;         /* FST texel coordinates */
} GsVertex;

static GsVertex vq[3];
static int ds_dirty = 1;     /* setup_draw_state's inputs changed */
static unsigned int ds_serial; /* bumped at every new decoded DrawState (the GPU GS caches per serial) */
static int vq_count, strip_parity;

typedef struct {
    int ctxt, tme, fge, abe, fst, iip;
    GsCtx *c;          /* = &cx on the worker */
    GsCtx cx;
    uint64_t texa, fogcol, texclut;
    int colclamp, pabe;
    uint32_t fbp, fbw, fpsm, fbmsk, zbp, zpsm, zmsk;
    int zte, ztst, ate, atst, aref, afail, date, datm;
    uint32_t a_a, a_b, a_c, a_d, a_fix;
    uint32_t tfx, tcc;
    /* texture state decoded once per primitive (setup_draw_state) */
    uint32_t tbp, tbw, tpsm, csa, ta0, ta1, aem;
    int tw, th, minu, maxu, minv, maxv, linear;
    uint32_t wms, wmt;
    float twf, thf;
    int scx0, scx1, scy0, scy1;
} DrawState;

static __thread const DrawState *dsp;
#define ds (*dsp)

/* ------------------------------------------------------------------ */
/* CLUT                                                                 */

static int psm_is_indexed(uint32_t psm)
{
    return psm == PSMT8 || psm == PSMT4 || psm == PSMT8H || psm == PSMT4HL || psm == PSMT4HH;
}

static void clut_load(uint64_t tex0)
{
    uint32_t psm = BITS(tex0, 20, 6), cbp = BITS(tex0, 37, 14), cpsm = BITS(tex0, 51, 4);
    uint32_t csm = BITS(tex0, 55, 1), csa = BITS(tex0, 56, 5), cld = BITS(tex0, 61, 3);
    int i, n8 = psm == PSMT8 || psm == PSMT8H;

    switch (cld) {
    case 0: return;
    case 1: break;
    case 2: cbp0 = cbp; break;
    case 3: cbp1 = cbp; break;
    case 4: if (cbp == cbp0) return; cbp0 = cbp; break;
    case 5: if (cbp == cbp1) return; cbp1 = cbp; break;
    default: return;
    }
    if (!psm_is_indexed(psm))
        return;
    clut_is16 = cpsm != PSMCT32 && cpsm != PSMCT24;
    for (i = 0; i < (n8 ? 256 : 16); i++) {
        int x, y;
        uint32_t c;

        if (csm == 0) {
            if (n8) {
                int j = (i & 0xE7) | ((i & 0x08) << 1) | ((i & 0x10) >> 1);
                x = j & 15;
                y = j >> 4;
            } else {
                x = i & 7;
                y = i >> 3;
            }
            c = read_raw(cbp, 1, cpsm == PSMCT32 || cpsm == PSMCT24 ? PSMCT32 : cpsm, x, y);
        } else {
            uint32_t cbw = BITS(ds.texclut, 0, 6), cou = BITS(ds.texclut, 6, 6) * 16, cov = BITS(ds.texclut, 12, 10);

            c = read_raw(cbp, cbw, cpsm == PSMCT32 ? PSMCT32 : cpsm, cou + i, cov);
        }
        if (n8)
            clut[i] = c;
        else
            clut[(csa * 16 + i) & 511] = c;
    }
}

/* ------------------------------------------------------------------ */
/* texture sampling                                                     */

INL uint32_t expand16(uint32_t c)
{
    uint32_t rgb = c16to32(c, 0) & 0xFFFFFF;

    if (c & 0x8000)
        return rgb | ds.ta1 << 24;
    return rgb | ((ds.aem && rgb == 0) ? 0 : ds.ta0) << 24;
}

/* fbk_prepare only lets PSMCT32/24 textures with the frame buffer's own base
 * and width through: texel coordinates are pixel coordinates. */
INL uint32_t fbk_texel(uint32_t tbp, uint32_t tbw, int x, int y)
{
    uint32_t a = addr32(tbp, tbw, x, y, blk32);

    if (x >= fbk_x0 && x <= fbk_x1 && y >= fbk_y0 && y <= fbk_y1 && (y > fbk_py || (y == fbk_py && x >= fbk_px)))
        return gs_snap[a];
    return gs_mem[a];
}

INL uint32_t texel(int x, int y)
{
    uint32_t tbp = ds.tbp, tbw = ds.tbw, psm = ds.tpsm, csa = ds.csa, v;

    switch (psm) {
    case PSMCT32: case PSMZ32:
        if (fbk_on)
            return fbk_texel(tbp, tbw, x, y);
        return read_raw(tbp, tbw, psm, x, y);
    case PSMCT24: case PSMZ24: {
        uint32_t ta0 = ds.ta0, aem = ds.aem;
        v = (fbk_on ? fbk_texel(tbp, tbw, x, y) : read_raw(tbp, tbw, psm, x, y)) & 0xFFFFFF;
        return v | ((aem && v == 0) ? 0 : ta0) << 24;
    }
    case PSMCT16: case PSMCT16S: case PSMZ16: case PSMZ16S:
        return expand16(read_raw(tbp, tbw, psm, x, y));
    case PSMT8: case PSMT8H:
        v = clut[read_raw(tbp, tbw, psm, x, y)];
        return clut_is16 ? expand16(v) : v;
    case PSMT4: case PSMT4HL: case PSMT4HH:
        v = clut[(csa * 16 + read_raw(tbp, tbw, psm, x, y)) & 511];
        return clut_is16 ? expand16(v) : v;
    }
    return 0;
}

INL int wrap(int c, int size, uint32_t mode, int minv, int maxv)
{
    switch (mode) {
    case 0: return c & (size - 1);                          /* REPEAT */
    case 1: return c < 0 ? 0 : c >= size ? size - 1 : c;    /* CLAMP */
    case 2: return c < minv ? minv : c > maxv ? maxv : c;   /* REGION_CLAMP */
    default: return (c & minv) | maxv;                      /* REGION_REPEAT: (c & MSK) | FIX */
    }
}

/* One texture axis: the texel(s) a coordinate samples and the bilinear weight
 * of the second one (sample() is tex_axis twice, then sample_at). */
INL void tex_axis(float u, int size, uint32_t wm, int minv, int maxv, int linear, int *ca, int *cb, int *w)
{
    if (!linear) {
        *ca = *cb = wrap(ifloor(u), size, wm, minv, maxv);
        *w = 0;
    } else {
        float fu = u - 0.5f;
        int x0 = ifloor(fu);

        *w = (int)((fu - x0) * 256);
        *ca = wrap(x0, size, wm, minv, maxv);
        *cb = wrap(x0 + 1, size, wm, minv, maxv);
    }
}

INL uint32_t sample_at(int xa, int xb, int ax, int ya, int yb, int ay)
{
    if (!ds.linear) {
        return texel(xa, ya);
    } else {
        uint32_t t00 = texel(xa, ya), t10 = texel(xb, ya), t01 = texel(xa, yb), t11 = texel(xb, yb);
        uint32_t out = 0;
        int sh;

        for (sh = 0; sh < 32; sh += 8) {
            int a = (t00 >> sh) & 255, b = (t10 >> sh) & 255, cc = (t01 >> sh) & 255, d = (t11 >> sh) & 255;
            int top = a * (256 - ax) + b * ax, bot = cc * (256 - ax) + d * ax;
            out |= (uint32_t)(((top * (256 - ay) + bot * ay) >> 16) & 255) << sh;
        }
        return out;
    }
}

INL uint32_t sample(float u, float v)
{
    int xa, xb, ax, ya, yb, ay;

    tex_axis(u, ds.tw, ds.wms, ds.minu, ds.maxu, ds.linear, &xa, &xb, &ax);
    tex_axis(v, ds.th, ds.wmt, ds.minv, ds.maxv, ds.linear, &ya, &yb, &ay);
    return sample_at(xa, xb, ax, ya, yb, ay);
}

/* ------------------------------------------------------------------ */
/* pixel pipeline                                                       */


static void setup_draw_state(DrawState *d)
{
    uint64_t prim = r_prmodecont ? r_prim : r_prmode | (r_prim & 7);
    GsCtx *c;

    d->iip = BITS(prim, 3, 1);
    d->tme = BITS(prim, 4, 1);
    d->fge = BITS(prim, 5, 1);
    d->abe = BITS(prim, 6, 1);
    d->fst = BITS(prim, 8, 1);
    d->ctxt = BITS(prim, 9, 1);
    c = &ctx[d->ctxt];
    d->cx = *c;
    d->c = NULL;
    d->texa = r_texa;
    d->fogcol = r_fogcol;
    d->texclut = r_texclut;
    d->colclamp = (int)r_colclamp;
    d->pabe = (int)r_pabe;
    d->fbp = BITS(c->frame, 0, 9) * 32;
    d->fbw = BITS(c->frame, 16, 6);
    d->fpsm = BITS(c->frame, 24, 6);
    d->fbmsk = BITS(c->frame, 32, 32);
    d->zbp = BITS(c->zbuf, 0, 9) * 32;
    d->zpsm = BITS(c->zbuf, 24, 4) | 0x30;
    d->zmsk = BITS(c->zbuf, 32, 1);
    d->ate = BITS(c->test, 0, 1);
    d->atst = BITS(c->test, 1, 3);
    d->aref = BITS(c->test, 4, 8);
    d->afail = BITS(c->test, 12, 2);
    d->date = BITS(c->test, 14, 1);
    d->datm = BITS(c->test, 15, 1);
    d->zte = BITS(c->test, 16, 1);
    d->ztst = BITS(c->test, 17, 2);
    d->a_a = BITS(c->alpha, 0, 2);
    d->a_b = BITS(c->alpha, 2, 2);
    d->a_c = BITS(c->alpha, 4, 2);
    d->a_d = BITS(c->alpha, 6, 2);
    d->a_fix = BITS(c->alpha, 32, 8);
    d->tfx = BITS(c->tex0, 35, 2);
    d->tcc = BITS(c->tex0, 34, 1);
    d->scx0 = BITS(c->scissor, 0, 11);
    d->scx1 = BITS(c->scissor, 16, 11);
    d->scy0 = BITS(c->scissor, 32, 11);
    d->scy1 = BITS(c->scissor, 48, 11);
    d->tbp = BITS(c->tex0, 0, 14);
    d->tbw = BITS(c->tex0, 14, 6);
    d->tpsm = BITS(c->tex0, 20, 6);
    d->csa = BITS(c->tex0, 56, 5);
    d->tw = 1 << BITS(c->tex0, 26, 4);
    d->th = 1 << BITS(c->tex0, 30, 4);
    d->twf = (float)(1 << BITS(c->tex0, 26, 4));
    d->thf = (float)(1 << BITS(c->tex0, 30, 4));
    d->wms = BITS(c->clamp, 0, 2);
    d->wmt = BITS(c->clamp, 2, 2);
    d->minu = BITS(c->clamp, 4, 10);
    d->maxu = BITS(c->clamp, 14, 10);
    d->minv = BITS(c->clamp, 24, 10);
    d->maxv = BITS(c->clamp, 34, 10);
    d->linear = BITS(c->tex1, 5, 1);
    d->ta0 = BITS(r_texa, 0, 8);
    d->aem = BITS(r_texa, 15, 1);
    d->ta1 = BITS(r_texa, 32, 8);
}

INL int clamp255(int v) { return v < 0 ? 0 : v > 255 ? 255 : v; }

INL void draw_pixel(int x, int y, double z, int r, int g, int b, int a, int fog)
{
    uint32_t dst = 0, out, zv, zfull, fa = 0, za = 0;
    int fb_write = 1, z_write = !ds.zmsk;
    int f32 = ds.fpsm == PSMCT32 || ds.fpsm == PSMCT24, z32;
    int dr, dg, db, da;

    if (x < ds.scx0 || x > ds.scx1 || y < ds.scy0 || y > ds.scy1)
        return;
    /* depth */
    zfull = z <= 0 ? 0 : z >= 4294967295.0 ? 0xFFFFFFFFu : (uint32_t)z;
    /* The depth test compares the full fragment Z; only what is stored keeps
     * the buffer's width. xglRenderClear draws Z = 0x40000000 under GREATER
     * to clear the colour of the whole new frame, and the font draws its
     * glyphs at Z = 0xFFFFFFFF under GREATER every frame: both must pass over
     * any 24-bit depth (a masked compare made window text vanish the frame
     * after it was typed). */
    zv = zfull;
    if (ds.zpsm == PSMZ24)
        zv &= 0xFFFFFF;
    else if (ds.zpsm == PSMZ16 || ds.zpsm == PSMZ16S)
        zv &= 0xFFFF;
    z32 = ds.zpsm == PSMZ32 || ds.zpsm == PSMZ24;
    if (ds.zte) {
        uint32_t zd;

        if (z32)
            za = addr32(ds.zbp, ds.fbw, x, y, blkz32);
        switch (ds.ztst) {
        case 0: return;
        case 1: break;
        case 2: zd = (z32 ? gs_mem[za] : read_raw(ds.zbp, ds.fbw, ds.zpsm, x, y)) & (ds.zpsm == PSMZ24 ? 0xFFFFFF : 0xFFFFFFFF);
            if (zfull < zd) return;
            break;
        case 3: zd = (z32 ? gs_mem[za] : read_raw(ds.zbp, ds.fbw, ds.zpsm, x, y)) & (ds.zpsm == PSMZ24 ? 0xFFFFFF : 0xFFFFFFFF);
            if (zfull <= zd) return;
            break;
        }
    }
    /* alpha test */
    if (ds.ate) {
        int pass;

        switch (ds.atst) {
        case 0: pass = 0; break;
        case 1: pass = 1; break;
        case 2: pass = a < ds.aref; break;
        case 3: pass = a <= ds.aref; break;
        case 4: pass = a == ds.aref; break;
        case 5: pass = a >= ds.aref; break;
        case 6: pass = a > ds.aref; break;
        default: pass = a != ds.aref; break;
        }
        if (!pass) {
            switch (ds.afail) {
            case 0: return;
            case 1: z_write = 0; break;
            case 2: fb_write = 0; break;
            case 3: z_write = 0; break;     /* RGB only: alpha kept below */
            }
        }
    }
    if (f32) {
        fa = addr32(ds.fbp, ds.fbw, x, y, blk32);
        dst = gs_mem[fa];
    } else {
        dst = read_raw(ds.fbp, ds.fbw, ds.fpsm, x, y);
    }
    if (ds.fpsm == PSMCT16 || ds.fpsm == PSMCT16S)
        dst = c16to32(dst, 0);
    if (ds.date) {
        int dbit = (ds.fpsm == PSMCT16 || ds.fpsm == PSMCT16S) ? (dst >> 31) : (dst >> 31);
        if (dbit != ds.datm)
            return;
    }
    if (ds.fge) {
        int fr = BITS(ds.fogcol, 0, 8), fg = BITS(ds.fogcol, 8, 8), fbb = BITS(ds.fogcol, 16, 8);
        r = (fog * r + (255 - fog) * fr) >> 8;
        g = (fog * g + (255 - fog) * fg) >> 8;
        b = (fog * b + (255 - fog) * fbb) >> 8;
    }
    dr = dst & 255;
    dg = (dst >> 8) & 255;
    db = (dst >> 16) & 255;
    da = dst >> 24;
    if (ds.abe && !(ds.pabe && a < 128)) {
        int ca = ds.a_c == 0 ? a : ds.a_c == 1 ? da : (int)ds.a_fix;
        int sr[3] = { r, dr, 0 }, sg[3] = { g, dg, 0 }, sb[3] = { b, db, 0 };
        int ai = ds.a_a > 2 ? 2 : ds.a_a, bi = ds.a_b > 2 ? 2 : ds.a_b, di = ds.a_d > 2 ? 2 : ds.a_d;

        r = (((sr[ai] - sr[bi]) * ca) >> 7) + sr[di];
        g = (((sg[ai] - sg[bi]) * ca) >> 7) + sg[di];
        b = (((sb[ai] - sb[bi]) * ca) >> 7) + sb[di];
    }
    if (ds.colclamp) {
        r = clamp255(r);
        g = clamp255(g);
        b = clamp255(b);
    } else {
        r &= 255;
        g &= 255;
        b &= 255;
    }
    if (BITS(ds.c->fba, 0, 1))
        a |= 0x80;
    if (ds.ate && ds.afail == 3 && !(ds.atst == 1))
        a = da;     /* RGB_ONLY on failure keeps destination alpha */
    if (fb_write) {
        out = (uint32_t)r | (uint32_t)g << 8 | (uint32_t)b << 16 | (uint32_t)(a & 255) << 24;
        if (ds.fpsm == PSMCT16 || ds.fpsm == PSMCT16S) {
            uint32_t o16 = c32to16(out), d16 = c32to16(dst | ((dst >> 31) << 31));

            write_raw(ds.fbp, ds.fbw, ds.fpsm, x, y, (o16 & ~ds.fbmsk) | (read_raw(ds.fbp, ds.fbw, ds.fpsm, x, y) & ds.fbmsk & 0xFFFF));
            (void)d16;
        } else if (f32) {
            uint32_t raw = gs_mem[fa], v = (out & ~ds.fbmsk) | (raw & ds.fbmsk);

            gs_mem[fa] = ds.fpsm == PSMCT32 ? v : (raw & 0xFF000000u) | (v & 0xFFFFFF);
        } else {
            uint32_t raw = read_raw(ds.fbp, ds.fbw, ds.fpsm, x, y);

            write_raw(ds.fbp, ds.fbw, ds.fpsm, x, y, (out & ~ds.fbmsk) | (raw & ds.fbmsk));
        }
    }
    if (z_write && ds.zte) {
        if (z32)
            gs_mem[za] = ds.zpsm == PSMZ32 ? zv : (gs_mem[za] & 0xFF000000u) | (zv & 0xFFFFFF);
        else
            write_raw(ds.zbp, ds.fbw, ds.zpsm, x, y, zv);
    }
}

/* colour of a fragment: vertex colour, texture function */
/* colour of a fragment from its vertex colour and texel t (if texturing) */
INL void shade_tex(const GsVertex *v, uint32_t t, int *r, int *g, int *b, int *a)
{
    int vr = (int)v->r, vg = (int)v->g, vb = (int)v->b, va = (int)v->a;

    if (ds.tme) {
        int tr, tg, tb, ta;

        tr = t & 255;
        tg = (t >> 8) & 255;
        tb = (t >> 16) & 255;
        ta = t >> 24;
        switch (ds.tfx) {
        case 0:     /* MODULATE */
            vr = (vr * tr) >> 7;
            vg = (vg * tg) >> 7;
            vb = (vb * tb) >> 7;
            if (ds.tcc)
                va = (va * ta) >> 7;
            break;
        case 1:     /* DECAL */
            vr = tr; vg = tg; vb = tb;
            if (ds.tcc)
                va = ta;
            break;
        case 2:     /* HIGHLIGHT */
            vr = ((vr * tr) >> 7) + va;
            vg = ((vg * tg) >> 7) + va;
            vb = ((vb * tb) >> 7) + va;
            va = ds.tcc ? va + ta : va;
            break;
        default:    /* HIGHLIGHT2 */
            vr = ((vr * tr) >> 7) + va;
            vg = ((vg * tg) >> 7) + va;
            vb = ((vb * tb) >> 7) + va;
            if (ds.tcc)
                va = ta;
            break;
        }
    }
    *r = clamp255(vr);
    *g = clamp255(vg);
    *b = clamp255(vb);
    *a = clamp255(va);
}

INL void shade(const GsVertex *v, int *r, int *g, int *b, int *a)
{
    uint32_t t = 0;

    if (ds.tme) {
        float u, tv;

        if (ds.fst) {
            u = v->u;
            tv = v->v;
        } else {
            float q = v->q != 0.0f ? v->q : 1e-30f;

            u = v->s / q * ds.twf;
            tv = v->t / q * ds.thf;
        }
        t = sample(u, tv);
    }
    shade_tex(v, t, r, g, b, a);
}

/* Attributes at weights (1 - wb - wc, wb, wc), interpolated from the first
 * vertex: a + (b - a) * wb + (c - a) * wc. A value equal at all vertices
 * comes out exactly (weighted sums with float weights that do not add up to
 * exactly 1 turned a constant alpha of 1 into 0.99..., truncated to 0: the
 * message window's Z mask, drawn under ATST GREATER 0, got holes). */
#define LERP3(f, a, b, c, wb, wc) ((a)->f + ((b)->f - (a)->f) * (wb) + ((c)->f - (a)->f) * (wc))
static void lerp_vertex(GsVertex *o, const GsVertex *a, const GsVertex *b, const GsVertex *c, float wb, float wc)
{
    o->z = LERP3(z, a, b, c, wb, wc);
    o->r = LERP3(r, a, b, c, wb, wc);
    o->g = LERP3(g, a, b, c, wb, wc);
    o->b = LERP3(b, a, b, c, wb, wc);
    o->a = LERP3(a, a, b, c, wb, wc);
    o->f = LERP3(f, a, b, c, wb, wc);
    o->s = LERP3(s, a, b, c, wb, wc);
    o->t = LERP3(t, a, b, c, wb, wc);
    o->q = LERP3(q, a, b, c, wb, wc);
    o->u = LERP3(u, a, b, c, wb, wc);
    o->v = LERP3(v, a, b, c, wb, wc);
}

static void draw_triangle(const GsVertex *v0, const GsVertex *v1, const GsVertex *v2)
{
    float area = (v1->x - v0->x) * (v2->y - v0->y) - (v2->x - v0->x) * (v1->y - v0->y);
    int minx, maxx, miny, maxy, x, y;
    const GsVertex *flat = v2;
    /* only the attributes this state reads (the arithmetic of each one is
     * exactly lerp_vertex's) */
    int need_z = ds.zte, need_c = ds.iip, need_f = ds.fge;
    int need_uv = ds.tme && ds.fst, need_stq = ds.tme && !ds.fst;
    int tl0, tl1, tl2;
    float e0x, e0y, e1x, e1y, e2x, e2y;
    GsVertex f = *v0;       /* fields this state does not interpolate are never read */

    if (area == 0.0f)
        return;
    if (area < 0) {
        const GsVertex *t = v1;
        v1 = v2;
        v2 = t;
        area = -area;
    }
    minx = iceil(fminf(v0->x, fminf(v1->x, v2->x)));
    maxx = iceil(fmaxf(v0->x, fmaxf(v1->x, v2->x))) - 1;
    miny = iceil(fminf(v0->y, fminf(v1->y, v2->y)));
    maxy = iceil(fmaxf(v0->y, fmaxf(v1->y, v2->y))) - 1;
    if (minx < ds.scx0) minx = ds.scx0;
    if (maxx > ds.scx1) maxx = ds.scx1;
    if (miny < ds.scy0) miny = ds.scy0;
    if (maxy > ds.scy1) maxy = ds.scy1;
    if (minx > maxx || miny > maxy)
        return;
    /* top-left rule: pixels exactly on an edge are kept only on top/left edges.
     * With this winding (area > 0, y down) a left edge runs upwards and a top
     * edge runs left to right (it was right to left: every triangle with an
     * exactly horizontal edge lost its top row and drew its bottom row, e.g.
     * the top line of the message window's Z mask let 3D through). */
    tl0 = (v2->y < v1->y) || (v2->y == v1->y && v2->x > v1->x);
    tl1 = (v0->y < v2->y) || (v0->y == v2->y && v0->x > v2->x);
    tl2 = (v1->y < v0->y) || (v1->y == v0->y && v1->x > v0->x);
    e0x = v2->x - v1->x; e0y = v2->y - v1->y;
    e1x = v0->x - v2->x; e1y = v0->y - v2->y;
    e2x = v1->x - v0->x; e2y = v1->y - v0->y;
    for (y = miny; y <= maxy; y++) {
        float py = (float)y;
        float r0, r1, r2;

        if (!OWN_ROW(y))
            continue;
        r0 = e0x * (py - v1->y);
        r1 = e1x * (py - v2->y);
        r2 = e2x * (py - v0->y);
        for (x = minx; x <= maxx; x++) {
            float px = (float)x;
            float w0 = r0 - e0y * (px - v1->x);
            float w1 = r1 - e1y * (px - v2->x);
            float w2 = r2 - e2y * (px - v0->x);
            float wb, wc;
            int r, g, b, a;

            if (w0 < 0 || w1 < 0 || w2 < 0)
                continue;
            if ((w0 == 0 && !tl0) || (w1 == 0 && !tl1) || (w2 == 0 && !tl2))
                continue;
            wb = w1 / area;
            wc = w2 / area;
            f.z = need_z ? LERP3(z, v0, v1, v2, wb, wc) : 0;
            if (need_c) {
                f.r = LERP3(r, v0, v1, v2, wb, wc);
                f.g = LERP3(g, v0, v1, v2, wb, wc);
                f.b = LERP3(b, v0, v1, v2, wb, wc);
                f.a = LERP3(a, v0, v1, v2, wb, wc);
            } else {
                f.r = flat->r; f.g = flat->g; f.b = flat->b; f.a = flat->a;
            }
            f.f = need_f ? LERP3(f, v0, v1, v2, wb, wc) : 0;
            if (need_stq) {
                f.s = LERP3(s, v0, v1, v2, wb, wc);
                f.t = LERP3(t, v0, v1, v2, wb, wc);
                f.q = LERP3(q, v0, v1, v2, wb, wc);
            }
            if (need_uv) {
                f.u = LERP3(u, v0, v1, v2, wb, wc);
                f.v = LERP3(v, v0, v1, v2, wb, wc);
            }
            shade(&f, &r, &g, &b, &a);
            draw_pixel(x, y, f.z, r, g, b, a, (int)f.f);
        }
    }
}

static void draw_sprite(const GsVertex *a, const GsVertex *b)
{
    float x0 = fminf(a->x, b->x), x1 = fmaxf(a->x, b->x), y0 = fminf(a->y, b->y), y1 = fmaxf(a->y, b->y);
    int ix0 = iceil(x0), ix1 = iceil(x1) - 1, iy0 = iceil(y0), iy1 = iceil(y1) - 1;
    int x, y;
    float dx = b->x - a->x, dy = b->y - a->y;
    float q = b->q != 0.0f ? b->q : 1e-30f;
    /* u depends only on x and v only on y: the texels and weights of each
     * column are worked out once (same arithmetic as shade/sample per pixel) */
    int cxa[2048], cxb[2048], cax[2048];

    if (ix0 < ds.scx0) ix0 = ds.scx0;
    if (ix1 > ds.scx1) ix1 = ds.scx1;
    if (iy0 < ds.scy0) iy0 = ds.scy0;
    if (iy1 > ds.scy1) iy1 = ds.scy1;
    if (ix0 > ix1 || iy0 > iy1)
        return;
    if (ds.tme) {
        for (x = ix0; x <= ix1; x++) {
            float tx = dx != 0 ? ((float)x - a->x) / dx : 0, u;

            if (ds.fst)
                u = a->u + (b->u - a->u) * tx;
            else
                u = (a->s + (b->s - a->s) * tx) / q * ds.twf;
            tex_axis(u, ds.tw, ds.wms, ds.minu, ds.maxu, ds.linear, &cxa[x], &cxb[x], &cax[x]);
        }
    }
    for (y = iy0; y <= iy1; y++) {
        float ty = dy != 0 ? ((float)y - a->y) / dy : 0;
        int ya = 0, yb = 0, ay = 0;

        if (!OWN_ROW(y))
            continue;
        if (ds.tme) {
            float v;

            if (ds.fst)
                v = a->v + (b->v - a->v) * ty;
            else
                v = (a->t + (b->t - a->t) * ty) / q * ds.thf;
            tex_axis(v, ds.th, ds.wmt, ds.minv, ds.maxv, ds.linear, &ya, &yb, &ay);
        }
        for (x = ix0; x <= ix1; x++) {
            uint32_t t = 0;
            int r, g, bb, al;

            if (!OWN_COL(x))
                continue;
            fbk_px = x;
            fbk_py = y;
            if (ds.tme)
                t = sample_at(cxa[x], cxb[x], cax[x], ya, yb, ay);
            shade_tex(b, t, &r, &g, &bb, &al);
            draw_pixel(x, y, b->z, r, g, bb, al, (int)b->f);
        }
    }
}

static void draw_line(const GsVertex *a, const GsVertex *b)
{
    float dx = b->x - a->x, dy = b->y - a->y;
    int n = iceil(fmaxf(fabsf(dx), fabsf(dy))), i;

    if (n <= 0)
        n = 1;
    for (i = 0; i < n; i++) {
        float t = (float)i / n;
        GsVertex f;
        int r, g, bb, al;

        lerp_vertex(&f, a, b, b, t, 0);
        if (!ds.iip) {
            f.r = b->r; f.g = b->g; f.b = b->b; f.a = b->a;
        }
        if (!OWN_ROW(ifloor(a->y + dy * t)))
            continue;
        shade(&f, &r, &g, &bb, &al);
        draw_pixel(ifloor(a->x + dx * t), ifloor(a->y + dy * t), f.z, r, g, bb, al, (int)f.f);
    }
}

/* ------------------------------------------------------------------ */
/* transfers (executed in order by the rasterizer, see CMD_TRANSFER)    */

typedef struct {
    int x, y, npend;
    uint32_t bp, bw, psm, sx, sy, w, h;
    uint8_t pend[4];
} TrxState;

static void trx_put(TrxState *t, uint32_t v)
{
    if (t->y >= (int)t->h)
        return;
    write_raw(t->bp, t->bw, t->psm, (int)(t->sx + t->x) & 2047, (int)(t->sy + t->y) & 2047, v);
    if (++t->x >= (int)t->w) {
        t->x = 0;
        t->y++;
    }
}

/* PSMCT32/PSMZ32 upload: n pixels of the current row, 8-aligned groups of
 * pixels written as the four word pairs they occupy in their block. Same
 * stores as trx_put, in the same order within the row. */
static void trx_row32(TrxState *t, const uint8_t *p, int n)
{
    const uint8_t (*bt)[8] = t->psm == PSMZ32 ? blkz32 : blk32;
    int Y = (int)(t->sy + t->y) & 2047, X = (int)(t->sx + t->x), i = 0;
    const uint8_t *cr = col32[Y & 7];

    if (X + n > 2048) {     /* wraps around: pixel by pixel */
        for (; i < n; i++, p += 4) {
            uint32_t v;
            memcpy(&v, p, 4);
            gs_mem[addr32(t->bp, t->bw, (X + i) & 2047, Y, bt)] = v;
        }
        t->x += n;
        return;
    }
    for (; i < n && ((X + i) & 7); i++, p += 4) {
        uint32_t v;
        memcpy(&v, p, 4);
        gs_mem[addr32(t->bp, t->bw, X + i, Y, bt)] = v;
    }
    for (; i + 8 <= n; i += 8, p += 32) {
        int x = X + i;
        uint32_t page = (uint32_t)(Y >> 5) * t->bw + (uint32_t)(x >> 6);
        uint32_t *blk = &gs_mem[((t->bp + page * 32 + bt[(Y >> 3) & 3][(x >> 3) & 7]) * 64) & MEMMASK];

        memcpy(&blk[cr[0]], p, 8);
        memcpy(&blk[cr[2]], p + 8, 8);
        memcpy(&blk[cr[4]], p + 16, 8);
        memcpy(&blk[cr[6]], p + 24, 8);
    }
    for (; i < n; i++, p += 4) {
        uint32_t v;
        memcpy(&v, p, 4);
        gs_mem[addr32(t->bp, t->bw, X + i, Y, bt)] = v;
    }
    t->x += n;
}

static void trx_write(TrxState *t, const uint8_t *p, uint32_t bytes)
{
    uint32_t i;

    switch (t->psm) {
    case PSMCT32: case PSMZ32:
        if (t->w == 0) {    /* degenerate: every pixel starts a new row */
            for (i = 0; i + 4 <= bytes; i += 4)
                trx_put(t, p[i] | p[i + 1] << 8 | p[i + 2] << 16 | (uint32_t)p[i + 3] << 24);
            break;
        }
        while (bytes >= 4 && t->y < (int)t->h) {
            int n = (int)t->w - t->x;

            if ((uint32_t)n > bytes / 4)
                n = (int)(bytes / 4);
            trx_row32(t, p, n);
            p += n * 4;
            bytes -= n * 4;
            if (t->x >= (int)t->w) {
                t->x = 0;
                t->y++;
            }
        }
        break;
    case PSMCT24: case PSMZ24:
        for (i = 0; i < bytes; i++) {
            t->pend[t->npend++] = p[i];
            if (t->npend == 3) {
                trx_put(t, t->pend[0] | t->pend[1] << 8 | t->pend[2] << 16);
                t->npend = 0;
            }
        }
        break;
    case PSMCT16: case PSMCT16S: case PSMZ16: case PSMZ16S:
        for (i = 0; i + 2 <= bytes; i += 2)
            trx_put(t, p[i] | p[i + 1] << 8);
        break;
    case PSMT8: case PSMT8H:
        for (i = 0; i < bytes; i++)
            trx_put(t, p[i]);
        break;
    case PSMT4: case PSMT4HL: case PSMT4HH:
        for (i = 0; i < bytes; i++) {
            trx_put(t, p[i] & 15);
            trx_put(t, p[i] >> 4);
        }
        break;
    }
}

/* Widescreen: a full-width image uploaded straight into the frame buffer (the
 * title picture, movie frames) is 4:3 content: squeeze the rectangle just
 * written by 3/4 about its centre, black (alpha 0) at the sides. */
#define WS_SQUEEZE 0.75f
static void ws_squeeze_rect(const TrxState *t)
{
    static uint32_t row[2048];
    int w = (int)t->w, x, y, k;
    float cx = w * 0.5f;

    for (y = 0; y < (int)t->h; y++) {
        int yy = (int)(t->sy + y) & 2047;

        for (x = 0; x < w; x++)
            row[x] = read_raw(t->bp, t->bw, t->psm, (int)(t->sx + x) & 2047, yy);
        for (x = 0; x < w; x++) {
            float sxf = cx + ((float)x + 0.5f - cx) / WS_SQUEEZE - 0.5f;
            uint32_t out = 0;

            if (sxf > -0.5f && sxf < (float)w - 0.5f) {
                int x0 = sxf < 0 ? 0 : (int)sxf, x1 = x0 + 1 < w ? x0 + 1 : w - 1;
                float fr = sxf < 0 ? 0 : sxf - (float)x0;

                for (k = 0; k < 32; k += 8)
                    out |= (uint32_t)(((row[x0] >> k) & 255) * (1 - fr) + ((row[x1] >> k) & 255) * fr + 0.5f) << k;
            }
            write_raw(t->bp, t->bw, t->psm, (int)(t->sx + x) & 2047, yy, out);
        }
    }
}

/* A full-width image uploaded into the frame buffer has landed: swap in its
 * replacement picture (pc_fbimg.c) if there is one, else squeeze it in
 * widescreen. */
extern int pc_widescreen;
static void ws_finish_rect(const TrxState *t)
{
    size_t n = (size_t)t->w * t->h, i;
    uint32_t *px = malloc(n * 4), mask = t->psm == PSMCT24 ? 0xFFFFFFu : 0xFFFFFFFFu;
    const PcFbImg *im;
    int x, y;

    if (!pc_fbimg_any() && !getenv("XENO_PC_SCREEN_DUMP")) {
        free(px);
        if (pc_widescreen)
            ws_squeeze_rect(t);
        return;
    }
    for (y = 0, i = 0; y < (int)t->h; y++)
        for (x = 0; x < (int)t->w; x++, i++)
            px[i] = read_raw(t->bp, t->bw, t->psm, (int)(t->sx + x) & 2047, (int)(t->sy + y) & 2047) & mask;
    im = pc_fbimg_lookup(px, (int)t->w, (int)t->h, pc_widescreen);
    free(px);
    if (im) {
        for (y = 0, i = 0; y < (int)t->h; y++)
            for (x = 0; x < (int)t->w; x++, i++)
                write_raw(t->bp, t->bw, t->psm, (int)(t->sx + x) & 2047, (int)(t->sy + y) & 2047, im->lo[i]);
    } else if (pc_widescreen) {
        ws_squeeze_rect(t);
    }
}

static void local_copy(uint64_t bitbltbuf, uint64_t trxpos, uint64_t trxreg)
{
    uint32_t sbp = BITS(bitbltbuf, 0, 14), sbw = BITS(bitbltbuf, 16, 6), spsm = BITS(bitbltbuf, 24, 6);
    uint32_t dbp = BITS(bitbltbuf, 32, 14), dbw = BITS(bitbltbuf, 48, 6), dpsm = BITS(bitbltbuf, 56, 6);
    uint32_t ssx = BITS(trxpos, 0, 11), ssy = BITS(trxpos, 16, 11);
    uint32_t dsx = BITS(trxpos, 32, 11), dsy = BITS(trxpos, 48, 11);
    uint32_t w = BITS(trxreg, 0, 12), h = BITS(trxreg, 32, 12), x, y;
    static uint32_t tmp[2048 * 2048 / 4];

    if ((uint64_t)w * h > sizeof(tmp) / 4)
        return;
    for (y = 0; y < h; y++)
        for (x = 0; x < w; x++)
            tmp[y * w + x] = read_raw(sbp, sbw, spsm, (int)(ssx + x) & 2047, (int)(ssy + y) & 2047);
    for (y = 0; y < h; y++)
        for (x = 0; x < w; x++)
            write_raw(dbp, dbw, dpsm, (int)(dsx + x) & 2047, (int)(dsy + y) & 2047, tmp[y * w + x]);
}

/* ------------------------------------------------------------------ */
/* command queue and workers                                            */

enum { CMD_DRAW = 1, CMD_CLUT = 2, CMD_TRANSFER = 3, CMD_COPY = 4, CMD_UPLOAD = 5, CMD_FEEDBACK = 6, CMD_READOUT = 7 };

typedef struct {
    int kind, type;
    int ymin, ymax;
    unsigned int dep;   /* if not 0: every worker must have finished the commands before index dep - 1 + 1 */
    uint64_t tex0;      /* CMD_CLUT */
    uint64_t a, b, c;   /* CMD_TRANSFER: arena offset, bytes; CMD_COPY: BITBLTBUF/TRXPOS/TRXREG */
    TrxState trx;
    DrawState st;
    GsVertex v[3];
} GsCmd;

/* GS on the GPU (pc_gs_gl.inc, included at the end of this file): the front
 * end calls these when gs_gl is set; gs_sw_off skips the software GS. */
extern int gs_gl, gs_sw_off;
static void gsgl_trx_begin(const TrxState *st, int ws);
static void gsgl_trx_data(const uint8_t *p, uint32_t bytes);
static void gsgl_copy(uint64_t bitbltbuf, uint64_t trxpos, uint64_t trxreg);
static int gsgl_clut(uint64_t tex0, uint64_t texclut);
static void gsgl_clut_expect(const uint32_t *clut512);
static void gsgl_note_draw(uint32_t p0, uint32_t p1);
static void gsgl_draw(const GsCmd *cmd);
static int gsgl_thread_start(void);
void gsgl_read_rect32(uint32_t bp, uint32_t bw, uint32_t psm, int x0, int y0, int w, int h, uint32_t *out);
void gsgl_read_mem(uint32_t *out);
int gsgl_poll_readback(int wait);
void gsgl_read_async(uint32_t bp, uint32_t bw, uint32_t psm, int x0, int y0, int w, int h, int k, unsigned int seq);
static void page_rows(uint32_t bp, uint32_t bw, uint32_t psm, int y0, int y1, uint32_t *p0, uint32_t *p1);

#define RING 8192
static GsCmd ring[RING];
static volatile unsigned int ring_w;
/* per-worker progress, one cache line each (workers publish in batches) */
static struct { volatile unsigned int v; char pad[60]; } ring_r_pad[32] __attribute__((aligned(64)));
#define ring_r(i) ring_r_pad[i].v
static int nworkers;
static volatile int sleepers;

static void futex_wait(volatile unsigned int *addr, unsigned int val)
{
    syscall(SYS_futex, addr, FUTEX_WAIT_PRIVATE, val, NULL, NULL, 0);
}

static void futex_wake_all(volatile unsigned int *addr)
{
    syscall(SYS_futex, addr, FUTEX_WAKE_PRIVATE, 0x7fffffff, NULL, NULL, 0);
}
/* transfer data waiting for the workers (a ring; wraps only after a drain) */
#define ARENA_SIZE (64u << 20)
static uint8_t *arena;
static uint64_t arena_w, arena_tail;    /* 8 KiB pages rendered to since the last drain */
int gs_trace_draws;

/* ---- widescreen (XENO_PC_WIDESCREEN=1) ----
 * The game keeps rendering into its 4:3 frame buffer; the camera widens the
 * horizontal field of view by 4/3 (xgl_camera.c), so the 3D arrives squeezed
 * (anamorphic) and the display stretches the buffer to 16:9.  2D drawn
 * straight to the frame buffer (VIF1 DIRECT and GIF DMA, not VU1 XGKICK) is
 * squeezed here by 3/4 about the centre, so after the stretch it keeps its 4:3
 * proportions, pillarboxed; so is a full-width image uploaded into the frame
 * buffer (ws_squeeze_rect).  Not squeezed: depth-tested primitives (3D drawn
 * through DIRECT, e.g. EE-projected effects), anything drawn into another buffer
 * (render-to-texture), untextured primitives spanning (nearly) the whole
 * width (fades, clears) and primitives that sample a frame buffer
 * (post-processing strips, screen copies). */
int pc_widescreen;
static int cur_path;                    /* GIF path of the data being parsed */
static uint32_t ws_fb_page[2];          /* the two display buffers (FBP, 2048-word pages) */
static uint32_t ws_fbw;                 /* their width in 64-pixel units */
static uint32_t ws_fbh;                 /* and height in lines */

/* Display side (pc_video.c): the buffer being shown, once per vsync. */
void gs_ws_note_display(uint32_t fbp_pages, uint32_t fbw, uint32_t height)
{
    ws_fbh = height;
    if (fbp_pages != ws_fb_page[0]) {
        ws_fb_page[1] = ws_fb_page[0];
        ws_fb_page[0] = fbp_pages;
    }
    ws_fbw = fbw;
}

static int ws_is_frame_buffer(uint32_t page)
{
    return page == ws_fb_page[0] || page == ws_fb_page[1];
}

/* A copy of a whole frame buffer made with a local->local transfer (the shop
 * opening effect copies the screen to block 10752 and draws it back full
 * screen): already 16:9 like the frame buffer, so not squeezed when sampled.
 * Forgotten when an upload overwrites its start. */
static uint32_t ws_snap_bp, ws_snap_blocks;

/* Squeezed 2D moved this many pixels right (the field radar: its corner of
 * the 16:9 screen), set by a marker in the stream (gs_write_reg, 0x7F). */
static int ws_shift;

static void ws_note_copy(uint64_t bitbltbuf, uint64_t trxreg)
{
    uint32_t sbp = BITS(bitbltbuf, 0, 14), dbp = BITS(bitbltbuf, 32, 14), w = BITS(trxreg, 0, 12);

    if (ws_fbw && sbp % 32 == 0 && ws_is_frame_buffer(sbp / 32) && BITS(bitbltbuf, 16, 6) == ws_fbw &&
        w >= ws_fbw * 64 * 9 / 10 && !ws_is_frame_buffer(dbp / 32)) {
        ws_snap_bp = dbp;
        ws_snap_blocks = ws_fbw * 64 * BITS(trxreg, 32, 12) * 4 / 256;
    }
}

static void ws_note_upload(uint32_t dbp)
{
    if (ws_snap_blocks && dbp >= ws_snap_bp && dbp < ws_snap_bp + ws_snap_blocks)
        ws_snap_blocks = 0;
}

static int ws_transfer_is_4x3(const TrxState *t)
{
    return ws_fbw && t->bw == ws_fbw && (t->psm == PSMCT32 || t->psm == PSMCT24) &&
           t->bp % 32 == 0 && ws_is_frame_buffer(t->bp / 32) && t->w >= ws_fbw * 64 * 9 / 10;
}

/* 2D primitive drawn into the displayed frame: squeeze it horizontally. */
static int ws_squeeze_prim(GsCmd *cmd, int n)
{
    const DrawState *st = &cmd->st;
    float w, cx, x0, x1, sq, ys0, ys1, hs;
    int k, keep_scissor = 0;

    if (cur_path == 1 || !ws_fbw || st->fbw != ws_fbw || !ws_is_frame_buffer(st->fbp / 32))
        return 0;
    if (st->zte && st->ztst >= 2) {     /* depth-tested against the scene: 3D (EE-projected effects) */
        /* ... unless every vertex sits at the top of the Z range: dialogue
         * and menu windows and their glyphs are drawn at Z = 0xFFFFFF /
         * 0xFFFFFE (24-bit) under GREATER, 2D over everything (the text ran
         * off its squeezed box); the camp menu's windows, panels and help
         * text at 0xF000F0..0xF000FF, flat. So: all at >= 0xFFFF00, or all
         * at one Z >= 0xF00000 (the nearest 3D seen in the recordings is
         * below 0xE00000). Or flat and on the screen's half-pixel grid at
         * any depth: the Tech Attacks / Skills character card is drawn at
         * Z ~32526, inside the 3D range, but its corners are at n + 0.5
         * (glyphs at y n + 7/16), while projected 3D lands anywhere on the
         * 1/16 grid (no 3D seen on the grid in the recordings; full-screen
         * depth-of-field layers use x .5 / y .4375, hence glyphs only when
         * narrow). */
        int flat = 1, grid = 1, top = 1;
        float gx0 = cmd->v[0].x, gx1 = gx0;

        for (k = 0; k < n; k++) {
            float fx = cmd->v[k].x - floorf(cmd->v[k].x), fy = cmd->v[k].y - floorf(cmd->v[k].y);

            if (cmd->v[k].z != cmd->v[0].z)
                flat = 0;
            if (cmd->v[k].x < gx0) gx0 = cmd->v[k].x;
            if (cmd->v[k].x > gx1) gx1 = cmd->v[k].x;
            if (fx != 0.5f || (fy != 0.5f && fy != 0.4375f))
                grid = 0;
            if (fy == 0.4375f && cmd->type != 6)
                grid = 0;
        }
        if (grid && gx1 - gx0 >= 64.0f)     /* y .4375 only for glyph-sized sprites */
            for (k = 0; k < n; k++)
                if (cmd->v[k].y - floorf(cmd->v[k].y) != 0.5f)
                    grid = 0;
        for (k = 0; k < n; k++)
            if (cmd->v[k].z < (flat ? 15728640.0 : 16776960.0))    /* 0xF00000 : 0xFFFF00 */
                top = 0;
        if (!top && !(flat && grid))
            return 0;
    } else {
        /* Not depth-tested but at a scene depth: projected on the EE and so
         * already squeezed by the Hor+ camera (the field save point's
         * hologram icon, a billboard drawn without a Z test). The game's 2D
         * uses Z = 0 or >= 0xF00000 (every recording checked). */
        for (k = 0; k < n; k++)
            if (cmd->v[k].z > 0 && cmd->v[k].z < 15728640.0)
                return 0;
    }
    if (st->tme) {
        uint32_t tbp = BITS(st->cx.tex0, 0, 14), fb_blocks = ws_fbw * 64 * ws_fbh * 4 / 256;
        uint32_t b0 = ws_fb_page[0] * 32, b1 = ws_fb_page[1] * 32;

        if ((tbp >= b0 && tbp < b0 + fb_blocks) || (tbp >= b1 && tbp < b1 + fb_blocks) ||
            (ws_snap_blocks && tbp >= ws_snap_bp && tbp < ws_snap_bp + ws_snap_blocks))
            return 0;
    }
    w = (float)(ws_fbw * 64);
    x0 = x1 = cmd->v[0].x;
    {
        float y0 = cmd->v[0].y, y1 = y0, hgt = (float)(ws_fbh ? ws_fbh : 448);

        for (k = 1; k < n; k++) {
            if (cmd->v[k].x < x0) x0 = cmd->v[k].x;
            if (cmd->v[k].x > x1) x1 = cmd->v[k].x;
            if (cmd->v[k].y < y0) y0 = cmd->v[k].y;
            if (cmd->v[k].y > y1) y1 = cmd->v[k].y;
        }
        ys0 = y0;
        ys1 = y1;
        hs = hgt;
        /* Fades and clears cover the whole 16:9: untextured, (nearly) the
         * full width, and the full height or reaching the top or bottom
         * edge (letterbox bars). Not a full-width band in the middle: the
         * menus' help box background (it spilled into the side areas).
         * A textured draw counts as untextured when the texture cannot show:
         * MODULATE with a zero vertex colour (the menus clear the frame with
         * such a full-screen sprite; squeezed, the sides kept the field when
         * a menu closed). */
        int plain = !st->tme;

        if (st->tme && st->tfx == 0) {
            plain = 1;
            for (k = 0; k < n; k++)
                if (cmd->v[k].r != 0 || cmd->v[k].g != 0 || cmd->v[k].b != 0 || (st->tcc && cmd->v[k].a != 0))
                    plain = 0;
        }
        if (plain && x1 - x0 >= w * 0.9f) {
            /* edge bars only when opaque: the translucent help box sliding
             * off the bottom of a closing menu touches the edge too */
            int opaque = !st->abe;

            if (!opaque) {
                opaque = 1;
                for (k = 0; k < n; k++)
                    if (cmd->v[k].a < 128)
                        opaque = 0;
            }
            if (y1 - y0 >= hgt * 0.9f || (opaque && (y0 <= 1.0f || y1 >= hgt - 1.0f)))
                return 0;
        }
    }
    cx = w * 0.5f;
    /* Screen-filling effect layers: the battle's tints and glows (big
     * translucent textured sprites at the top of the Z range, growing or
     * shrinking about the centre) covered the whole 4:3 screen but, squeezed
     * and clipped at the squeezed scissor, only its 4:3 middle -- a coloured
     * box. One that reaches past both edges of the screen is squeezed less
     * the bigger it is: 3/4 at the screen's width (where it starts to cover
     * the screen), easing to none at 4/3 of it, so its squeezed width
     * 3/4 w + 7/4 (W - w) grows smoothly and covers the whole 16:9 from
     * W = 8/7 w on; and it keeps the game's scissor. Also past the top and
     * bottom: not the menus' translucent help band (wider than the screen). */
    sq = WS_SQUEEZE;
    if (st->tme && st->abe && x0 < 0.0f && x1 > w && ys0 <= 0.0f && ys1 >= hs) {
        float wp = x1 - x0, sw = WS_SQUEEZE * w + (wp - w) * 1.75f;

        sq = sw / wp;
        if (sq > 1.0f)
            sq = 1.0f;
        if (sq < WS_SQUEEZE)
            sq = WS_SQUEEZE;
        keep_scissor = 1;
    }
    for (k = 0; k < n; k++)
        cmd->v[k].x = cx + (cmd->v[k].x - cx) * sq;
    /* The scissor too: 2D parked just off the 4:3 screen (x < 0: the save
     * and battle-results panels slide out to there) would otherwise land in
     * the side areas, which show the widened 3D. */
    if (!keep_scissor) {
        int s0 = (int)ceilf(cx + ((float)st->scx0 - cx) * WS_SQUEEZE);
        int s1 = (int)floorf(cx + ((float)st->scx1 + 1 - cx) * WS_SQUEEZE) - 1;

        if (ws_shift) {
            for (k = 0; k < n; k++)
                cmd->v[k].x += (float)ws_shift;
            s0 += ws_shift;
            s1 += ws_shift;
            if (s1 > (int)w - 1)
                s1 = (int)w - 1;
        }
        cmd->st.scx0 = s0 < 0 ? 0 : s0;
        cmd->st.scx1 = s1;
    }
    /* Text squeezed to 3/4 with nearest sampling drops whole texel columns
     * (illegible glyphs: the battle HUD, dialogue): sample squeezed UV 2D
     * bilinearly, clamped to its own texel rectangle (REGION_CLAMP) so that
     * a sprite does not pick up its atlas neighbours; not where the range
     * wraps. STQ primitives only at the top of the Z range (glyphs). */
    if (st->tme && st->fst) {
        float u0 = cmd->v[0].u, u1 = u0, t0 = cmd->v[0].v, t1 = t0;
        int a0, a1, b0, b1;

        for (k = 1; k < n; k++) {
            if (cmd->v[k].u < u0) u0 = cmd->v[k].u;
            if (cmd->v[k].u > u1) u1 = cmd->v[k].u;
            if (cmd->v[k].v < t0) t0 = cmd->v[k].v;
            if (cmd->v[k].v > t1) t1 = cmd->v[k].v;
        }
        /* far edge exclusive (the game's sprites use u1 = u + w + 1) */
        a0 = ifloor(u0); a1 = iceil(u1) - 1; b0 = ifloor(t0); b1 = iceil(t1) - 1;
        if (a1 < a0) a1 = a0;
        if (b1 < b0) b1 = b0;
        if (st->wms == 3 || st->wmt == 3 || a0 < 0 || b0 < 0 || a1 >= st->tw || b1 >= st->th)
            return 1;             /* REGION_REPEAT or a wrapping range: leave it */
        if (st->wms == 2) { if (a0 < st->minu) a0 = st->minu; if (a1 > st->maxu) a1 = st->maxu; }
        if (st->wmt == 2) { if (b0 < st->minv) b0 = st->minv; if (b1 > st->maxv) b1 = st->maxv; }
        if (a0 > a1 || b0 > b1)
            return 1;
        cmd->st.wms = cmd->st.wmt = 2;
        cmd->st.minu = a0; cmd->st.maxu = a1;
        cmd->st.minv = b0; cmd->st.maxv = b1;
        cmd->st.linear = 1;
    } else if (st->tme && st->zte && st->ztst >= 2) {
        cmd->st.linear = 1;
    }
    return 1;
}

/* The GPU GS caches its state per ds_serial and merges draws of one serial
 * without comparing the DrawState: a primitive whose state ws_squeeze_prim
 * changed (scissor, sampling) gets a new serial, and so does the one after it. */
static void ws_squeeze(GsCmd *cmd, int n)
{
    static int dirty;
    int changed = ws_squeeze_prim(cmd, n);

    if (changed || dirty)
        ds_serial++;
    dirty = changed;
}

/* ---- display readout in GIF order ----
 * (gs_capture_request, below) The workers copy the displayed rectangle, after
 * the draws before it, into one of RO_BUFS staging buffers, each worker its
 * own bands, and the last one to finish publishes it. */
#define RO_BUFS 4
#define RO_MAX (1024 * 1024)
static uint32_t *ro_buf[RO_BUFS];
static int ro_w[RO_BUFS], ro_h[RO_BUFS];
static volatile int ro_done[RO_BUFS];        /* workers finished with the copy in progress */
static volatile int ro_ready = -1, ro_inuse = -1, ro_busy[RO_BUFS];
static void ro_publish(int k, unsigned int seq);
static volatile unsigned int ro_seq[RO_BUFS], ro_next_seq;
unsigned int pc_stat_readout[2];            /* queued, dropped (no free buffer) */

static void readout_rows(const GsCmd *c)
{
    uint64_t a = c->a;
    uint32_t bp = (uint32_t)(a >> 8) & 0x3FFF, bw = (uint32_t)(a >> 22) & 63, psm = (uint32_t)(a >> 28) & 63;
    int x0 = (int)(a >> 34) & 2047, y0 = (int)(a >> 45) & 2047, w = (int)(c->b & 0xFFFF), h = (int)(c->b >> 16);
    int k = (int)c->c, y, x;
    uint32_t *out = ro_buf[k];

    for (y = 0; y < h; y++) {
        uint32_t *o = out + (size_t)y * w;

        if (!OWN_ROW(y0 + y))
            continue;
        if (psm == PSMCT32 || psm == PSMCT24) {
            for (x = 0; x < w; x++)
                o[x] = gs_mem[addr32(bp, bw, x0 + x, y0 + y, blk32)] | 0xFF000000u;
        } else {
            for (x = 0; x < w; x++)
                o[x] = gs_read_pixel32(bp, bw, psm, x0 + x, y0 + y) | 0xFF000000u;
        }
    }
    if (__atomic_add_fetch(&ro_done[k], 1, __ATOMIC_ACQ_REL) == (nworkers ? nworkers : 1))
        ro_publish(k, (unsigned int)c->type);
}

static void execute(const GsCmd *c)
{
    if (c->kind == CMD_TRANSFER) {
        TrxState t = c->trx;
        trx_write(&t, arena + (c->a % ARENA_SIZE), (uint32_t)c->b);
        if (c->c)
            ws_finish_rect(&c->trx);
        return;
    }
    if (c->kind == CMD_READOUT) {
        readout_rows(c);
        return;
    }
    if (c->kind == CMD_UPLOAD) {    /* every worker writes all of it: the same bytes */
        TrxState t = c->trx;
        trx_write(&t, arena + (c->a % ARENA_SIZE), (uint32_t)c->b);
        return;
    }
    if (c->kind == CMD_COPY) {
        local_copy(c->a, c->b, c->c);
        return;
    }
    if (c->kind == CMD_CLUT) {
        dsp = &c->st;
        clut_load(c->tex0);
        return;
    }
    dsp = &c->st;
    switch (c->type) {
    case 0: {
        int r, g, b, a;
        GsVertex v = c->v[0];

        if (!OWN_ROW(ifloor(v.y)))
            return;
        shade(&v, &r, &g, &b, &a);
        draw_pixel(ifloor(v.x), ifloor(v.y), v.z, r, g, b, a, (int)v.f);
        return;
    }
    case 1: draw_line(&c->v[0], &c->v[1]); return;
    case 3: draw_triangle(&c->v[0], &c->v[1], &c->v[2]); return;
    case 6: draw_sprite(&c->v[0], &c->v[1]); return;
    }
}

/* ---- self-feedback draws ----
 * A primitive that samples the pages it draws into (the full-screen glow
 * pass: the frame buffer copied onto itself, bilinear, offset by half a pixel)
 * reads, in sequential raster order, texels this same primitive has already
 * written (left of / above the pixel) and texels it has not reached yet.
 * Drawn in 8-line bands, the rows next to a band edge would read whatever the
 * neighbouring worker has done so far. So it is drawn behind a barrier, by
 * all workers in a decomposition that keeps every already-written texel it
 * reads on the reading pixel's own worker (earlier in that worker's order),
 * with the not-yet-reached texels coming from a snapshot taken before the
 * draw: the result is exactly the single-threaded one.
 *   0: 8-line bands (written texels are read only from the same band)
 *   1: 8-column strips (written texels are read only from the same strip)
 *   2: anything else: one worker draws it alone.
 * For a sprite u depends only on x and v only on y, so the texels each pixel
 * reads are the cross product of per-column and per-row sets, computed here
 * with exactly the rasterizer's arithmetic (draw_sprite, shade, sample). */
static volatile int fbk_mode;
static volatile unsigned int fbk_seq;
unsigned int pc_stat_feedback[3];

static void fbk_cols(float u, int size, uint32_t wm, int minv, int maxv, int linear, int *ca, int *cb)
{
    if (!linear) {
        *ca = wrap(ifloor(u), size, wm, minv, maxv);
        *cb = -1;
    } else {
        float fu = u - 0.5f;
        int x0 = ifloor(fu), ax = (int)((fu - x0) * 256);

        *ca = wrap(x0, size, wm, minv, maxv);
        *cb = ax ? wrap(x0 + 1, size, wm, minv, maxv) : -1;     /* weight 0: its value never matters */
    }
}

static int fbk_analyze(const GsCmd *c)
{
    static int xa[2048], xb[2048], ya[2048], yb[2048];
    const DrawState *st = &c->st;
    const GsVertex *a = &c->v[0], *b = &c->v[1];
    uint64_t tex0 = st->cx.tex0, clamp = st->cx.clamp;
    uint32_t tbp = BITS(tex0, 0, 14), tbw = BITS(tex0, 14, 6), psm = BITS(tex0, 20, 6);
    int tw = 1 << BITS(tex0, 26, 4), th = 1 << BITS(tex0, 30, 4);
    uint32_t wms = BITS(clamp, 0, 2), wmt = BITS(clamp, 2, 2);
    int minu = BITS(clamp, 4, 10), maxu = BITS(clamp, 14, 10), minv = BITS(clamp, 24, 10), maxv = BITS(clamp, 34, 10);
    int linear = BITS(st->cx.tex1, 5, 1);
    float dx = b->x - a->x, dy = b->y - a->y;
    int ix0, ix1, iy0, iy1, x, y, k, rows_ok = 1, cols_ok = 1, above = 0, same_or_above = 0;

    if (c->type != 6 || tbp != st->fbp || tbw != st->fbw || (psm != PSMCT32 && psm != PSMCT24) ||
        (st->fpsm != PSMCT32 && st->fpsm != PSMCT24) || c->a)
        return 2;
    ix0 = iceil(fminf(a->x, b->x)); ix1 = iceil(fmaxf(a->x, b->x)) - 1;
    iy0 = iceil(fminf(a->y, b->y)); iy1 = iceil(fmaxf(a->y, b->y)) - 1;
    if (ix0 < st->scx0) ix0 = st->scx0;
    if (ix1 > st->scx1) ix1 = st->scx1;
    if (iy0 < st->scy0) iy0 = st->scy0;
    if (iy1 > st->scy1) iy1 = st->scy1;
    fbk_x0 = ix0; fbk_x1 = ix1; fbk_y0 = iy0; fbk_y1 = iy1;
    if (ix0 > ix1 || iy0 > iy1)
        return 0;
    if (ix1 > 2047 || iy1 > 2047 || ix0 < 0 || iy0 < 0)
        return 2;
    for (x = ix0; x <= ix1; x++) {      /* draw_sprite + shade */
        float tx = dx != 0 ? ((float)x - a->x) / dx : 0, u;

        if (st->fst) {
            u = a->u + (b->u - a->u) * tx;
        } else {
            float q = b->q != 0.0f ? b->q : 1e-30f, sv = a->s + (b->s - a->s) * tx;

            u = sv / q * (float)(1 << BITS(tex0, 26, 4));
        }
        fbk_cols(u, tw, wms, minu, maxu, linear, &xa[x], &xb[x]);
    }
    for (y = iy0; y <= iy1; y++) {
        float ty = dy != 0 ? ((float)y - a->y) / dy : 0, v;

        if (st->fst) {
            v = a->v + (b->v - a->v) * ty;
        } else {
            float q = b->q != 0.0f ? b->q : 1e-30f, tv = a->t + (b->t - a->t) * ty;

            v = tv / q * (float)(1 << BITS(tex0, 30, 4));
        }
        fbk_cols(v, th, wmt, minv, maxv, linear, &ya[y], &yb[y]);
        for (k = 0; k < 2; k++) {
            int t = k ? yb[y] : ya[y];

            if (t < iy0 || t > iy1)
                continue;   /* outside the rectangle: never written by this draw */
            if (t < y && (t >> band_sh) != (y >> band_sh))
                rows_ok = 0;
            if (t < y)
                above = 1;
            if (t <= y)
                same_or_above = 1;
        }
    }
    if (rows_ok)
        return 0;
    for (x = ix0; x <= ix1 && cols_ok; x++) {
        for (k = 0; k < 2; k++) {
            int t = k ? xb[x] : xa[x];

            if (t < ix0 || t > ix1 || (t >> 3) == (x >> 3))
                continue;
            if ((t < x && same_or_above) || (t > x && above))
                cols_ok = 0;
        }
    }
    return cols_ok ? 1 : 2;
}

/* Worker 0, everyone else waiting: decide and snapshot the drawn pages. */
static int fbk_prepare(const GsCmd *c)
{
    int mode = fbk_analyze(c);

    pc_stat_feedback[mode]++;
    if (mode != 2 && fbk_x0 <= fbk_x1 && fbk_y0 <= fbk_y1) {
        uint32_t p0 = c->st.fbp / 32 + (uint32_t)(fbk_y0 >> 5) * c->st.fbw;
        uint32_t p1 = c->st.fbp / 32 + (uint32_t)((fbk_y1 >> 5) + 1) * c->st.fbw;

        if (p1 > GS_MEM_WORDS / 2048)
            p1 = GS_MEM_WORDS / 2048;
        if (p0 < p1)
            memcpy(&gs_snap[p0 * 2048], &gs_mem[p0 * 2048], (size_t)(p1 - p0) * 2048 * 4);
    }
    return mode;
}

/* Spin-wait step: pause, and after a while give the core away (the
 * rasterizer must not collapse when the machine has fewer free cores than
 * threads: a spinning worker would keep the one it waits for off its core). */
static __thread unsigned int spins_tls;
#define spins spins_tls
static inline void relax(unsigned int *n)
{
    if (++*n < 256)
        __builtin_ia32_pause();
    else
        sched_yield();
}

static int all_done(unsigned int r)
{
    int k;

    for (k = 0; k < nworkers; k++)
        if ((int)(__atomic_load_n(&ring_r(k), __ATOMIC_RELAXED) - r) < 0)
            return 0;
    return 1;
}

static void wait_all(unsigned int r)
{
    int k;

    spins = 0;
    for (k = 0; k < nworkers; k++)
        while ((int)(__atomic_load_n(&ring_r(k), __ATOMIC_ACQUIRE) - r) < 0)
            relax(&spins);
}

/* Per worker, in TSC cycles: waiting idle for commands, on dependencies, at
 * barriers (transfers drawn by worker 0, self-feedback draws), and the number
 * of dependency waits (XENO_PC_GSSTAT; only measured while waiting). */
struct gs_wstat gs_wstat[32] __attribute__((aligned(64)));

static void *worker_main(void *arg)
{
    int id = (int)(intptr_t)arg;
    unsigned int r = 0;
    int idle = 0;
    unsigned long long t_idle = 0;
    struct gs_wstat *ws = &gs_wstat[id];

    band_id = id;
    band_count = nworkers;
    for (;;) {
        unsigned int w = __atomic_load_n(&ring_w, __ATOMIC_ACQUIRE);

        if (r == w) {
            if (!idle)
                t_idle = __builtin_ia32_rdtsc();
            if (++idle < 200) {      /* then sleep: spinning takes cores from the device thread */
                __builtin_ia32_pause();
            } else {
                __atomic_add_fetch(&sleepers, 1, __ATOMIC_SEQ_CST);
                if (__atomic_load_n(&ring_w, __ATOMIC_SEQ_CST) == w)
                    futex_wait(&ring_w, w);
                __atomic_sub_fetch(&sleepers, 1, __ATOMIC_SEQ_CST);
                ws->idle += __builtin_ia32_rdtsc() - t_idle;
                idle = 0;
            }
            continue;
        }
        if (idle)
            ws->idle += __builtin_ia32_rdtsc() - t_idle;
        idle = 0;
        while (r != w) {
            const GsCmd *c = &ring[r % RING];
            int y0 = c->ymin, y1 = c->ymax, own = c->kind != CMD_DRAW;

            if (!own) {     /* quick reject: does any of my bands intersect [y0, y1]? */
                int y;
                for (y = y0 & -(1 << band_sh); y <= y1 && !own; y += 1 << band_sh)
                    own = OWN_ROW(y);
            }
            if (c->kind == CMD_TRANSFER || c->kind == CMD_COPY) {
                /* barrier: everyone has drawn everything before it; worker 0 writes */
                unsigned long long t0 = __builtin_ia32_rdtsc();

                spins = 0;
                __atomic_store_n(&ring_r(id), r, __ATOMIC_RELEASE);
                if (id == 0) {
                    int k;
                    for (k = 1; k < nworkers; k++)
                        while (__atomic_load_n(&ring_r(k), __ATOMIC_ACQUIRE) != r)
                            relax(&spins);
                    execute(c);
                } else {
                    while ((int)(__atomic_load_n(&ring_r(0), __ATOMIC_ACQUIRE) - r) <= 0)
                        relax(&spins);
                }
                ws->barrier += __builtin_ia32_rdtsc() - t0;
            } else if (c->kind == CMD_FEEDBACK) {
                int mode;
                unsigned long long t0 = __builtin_ia32_rdtsc();

                __atomic_store_n(&ring_r(id), r, __ATOMIC_RELEASE);
                wait_all(r);
                spins = 0;
                if (id == 0) {
                    fbk_mode = fbk_prepare(c);
                    __atomic_store_n(&fbk_seq, r + 1, __ATOMIC_RELEASE);
                } else {
                    while (__atomic_load_n(&fbk_seq, __ATOMIC_ACQUIRE) != r + 1)
                        relax(&spins);
                }
                mode = fbk_mode;
                if (mode != 2 || id == 0) {
                    own_mode = mode;
                    fbk_on = mode != 2;
                    execute(c);
                    own_mode = 0;
                    fbk_on = 0;
                }
                if (mode != 0) {    /* it drew outside its own bands: everyone finishes it first */
                    __atomic_store_n(&ring_r(id), r + 1, __ATOMIC_RELEASE);
                    wait_all(r + 1);
                }
                ws->feedback += __builtin_ia32_rdtsc() - t0;
            } else if (own) {
                if (c->dep && !all_done(c->dep)) {
                    /* reads what other workers draw, or overwrites what they still read */
                    unsigned long long t0 = __builtin_ia32_rdtsc();

                    __atomic_store_n(&ring_r(id), r, __ATOMIC_RELEASE);
                    wait_all(c->dep);
                    ws->dep += __builtin_ia32_rdtsc() - t0;
                    ws->ndep++;
                }
                execute(c);
            }
            r++;
            if ((r & 31) == 0 || r == w)
                __atomic_store_n(&ring_r(id), r, __ATOMIC_RELEASE);
        }
    }
    return NULL;
}

static unsigned int ring_min_r(void)
{
    unsigned int m = ring_w;
    int i;

    for (i = 0; i < nworkers; i++) {
        unsigned int r = __atomic_load_n(&ring_r(i), __ATOMIC_ACQUIRE);
        if ((int)(r - m) < 0)
            m = r;
    }
    return m;
}

/* Waits until every worker has executed every command. */
unsigned int pc_stat_flush[3];
unsigned long long pc_tsc_flush;

static void wake_workers(void);

static void gs_flush_workers(void)
{
    unsigned long long t0 = __builtin_ia32_rdtsc();

    spins = 0;
    if (nworkers) {
        wake_workers();
        while (ring_min_r() != ring_w)
            relax(&spins);
    }
    arena_tail = arena_w;
    pc_tsc_flush += __builtin_ia32_rdtsc() - t0;
}

unsigned long long pc_tsc_ringfull, pc_tsc_gqfull;

static void dep_scrub(void);

static GsCmd *cmd_alloc(void)
{
    if (ring_w - ring_min_r() >= RING - 1) {
        unsigned long long t0 = __builtin_ia32_rdtsc();

        spins = 0;
        wake_workers();
        while (ring_w - ring_min_r() >= RING - 1)
            relax(&spins);
        pc_tsc_ringfull += __builtin_ia32_rdtsc() - t0;
    }
    return &ring[ring_w % RING];
}

/* Sleeping workers are woken every 32 commands, and whenever the front end
 * is about to wait or idle (a futex wake per command was a syscall per
 * primitive on the GIF thread). */
static unsigned int woke_w;

static void wake_workers(void)
{
    woke_w = ring_w;
    if (__atomic_load_n(&sleepers, __ATOMIC_SEQ_CST))
        futex_wake_all(&ring_w);
}

static void cmd_submit(GsCmd *c)
{
    if (gs_sw_off)
        return;
    if (!nworkers) {
        band_id = 0;
        band_count = 1;
        execute(c);
        return;
    }
    __atomic_store_n(&ring_w, ring_w + 1, __ATOMIC_SEQ_CST);
    if (ring_w - woke_w >= 32)
        wake_workers();
    if ((ring_w & 0xFFFFF) == 0)
        dep_scrub();
}

/* ---- ordering between workers ----
 * Every worker runs the commands in order but draws only its own bands, so a
 * command touching only its own pixels needs nothing more. It needs the other
 * workers when it reads pages they write (render-to-texture, a CLUT from a
 * target), overwrites pages they may still be reading (a texture upload into
 * a slot just drawn from), or writes pages with a different pixel layout (base,
 * width, format: another pixel->worker mapping). For those, the front end
 * keeps per 8 KiB page the last command writing it (and its layout) and the
 * last command reading it, and gives the command a dependency: before it, the
 * worker waits until every worker has finished that earlier command.
 * Host->local uploads (CMD_UPLOAD; the scene streams ~60 textures per frame,
 * drawn from right after) are written whole by every worker, the same bytes:
 * a worker past the upload has the texture itself, so drawing from it needs
 * no wait. Only overwriting does: the upload waits for the earlier readers and
 * writers of its pages (pg_u keeps it for the writers after it). */
#define NPAGES (GS_MEM_WORDS / 2048)
static unsigned int pg_w[NPAGES], pg_r[NPAGES], pg_key[NPAGES], pg_u[NPAGES];
/* texture reads of consecutive draws from the same pages are kept open here
 * and written into pg_r when the pages change (a texture spans up to 128) */
static uint32_t rd_p0 = ~0u, rd_p1;   /* empty */
static unsigned int rd_last;
/* the newest write among the open read pages, valid until one is written */
static unsigned int rd_wmax;
static int rd_wmax_ok;

/* Later of two dependencies for the command at index i; one that every worker
 * has necessarily finished (more than a ring behind) is dropped. */
static inline unsigned int dep_join(unsigned int d, unsigned int v, unsigned int i)
{
    if (!v || v == i + 1 || (int)(i - v) >= RING - 1)     /* none, itself, long finished */
        return d;
    return !d || (int)(v - d) > 0 ? v : d;
}

/* Pages holding rows y0..y1 of a buffer (all of them if it wraps). */
static void page_rows(uint32_t bp, uint32_t bw, uint32_t psm, int y0, int y1, uint32_t *p0, uint32_t *p1)
{
    int ph = 32;
    uint32_t ppr = bw ? bw : 1;

    switch (psm) {
    case PSMCT16: case PSMCT16S: case PSMZ16: case PSMZ16S: ph = 64; break;
    case PSMT8: ph = 64; ppr = bw >> 1 ? bw >> 1 : 1; break;
    case PSMT4: ph = 128; ppr = bw >> 1 ? bw >> 1 : 1; break;
    }
    if (y0 < 0)
        y0 = 0;
    *p0 = bp / 32 + (uint32_t)(y0 / ph) * ppr;
    *p1 = bp / 32 + (uint32_t)(y1 / ph + 1) * ppr - 1 + (bp % 32 != 0);
    if (*p1 >= NPAGES || y1 > 2047) {
        *p0 = 0;
        *p1 = NPAGES - 1;
    }
}

/* page_rows for a rectangle x0..x1 wide: the last row ends at the page
 * holding its right edge, not at the end of the buffer row. A narrow
 * transfer near the top of local memory (the field minimap, 128x112 at bp
 * 0x3cc0 bw 8) then stays inside it instead of counting as all of memory,
 * which made the GPU GS drop every target each frame (1x display). */
static void page_rect(uint32_t bp, uint32_t bw, uint32_t psm, int x0, int y0, int x1, int y1, uint32_t *p0, uint32_t *p1)
{
    int ph = 32, pw = 64;
    uint32_t ppr = bw ? bw : 1, last;

    switch (psm) {
    case PSMCT16: case PSMCT16S: case PSMZ16: case PSMZ16S: ph = 64; break;
    case PSMT8: ph = 64; pw = 128; ppr = bw >> 1 ? bw >> 1 : 1; break;
    case PSMT4: ph = 128; pw = 128; ppr = bw >> 1 ? bw >> 1 : 1; break;
    }
    if (x0 < 0 || x1 < x0 || (uint32_t)(x1 / pw) >= ppr || y0 < 0 || y1 < y0 || y1 > 2047) {
        page_rows(bp, bw, psm, y0, y1, p0, p1);
        return;
    }
    *p0 = bp / 32 + (uint32_t)(y0 / ph) * ppr + (uint32_t)(x0 / pw);
    last = bp / 32 + (uint32_t)(y1 / ph) * ppr + (uint32_t)(x1 / pw) + (bp % 32 != 0);
    if (last >= NPAGES) {
        page_rows(bp, bw, psm, y0, y1, p0, p1);
        return;
    }
    *p1 = last;
}

/* Pixel layout of a buffer: same key = same pixel at the same address. */
static uint32_t layout_key(uint32_t bp, uint32_t bw, uint32_t psm)
{
    uint32_t cls;

    switch (psm) {
    case PSMCT32: case PSMCT24: case PSMT8H: case PSMT4HL: case PSMT4HH: cls = 1; break;
    case PSMZ32: case PSMZ24: cls = 2; break;
    case PSMCT16: cls = 3; break;
    case PSMCT16S: cls = 4; break;
    case PSMZ16: cls = 5; break;
    case PSMZ16S: cls = 6; break;
    case PSMT8: cls = 7; break;
    default: cls = 8; break;
    }
    return bp | bw << 14 | cls << 20;
}

/* Forgets entries every worker has finished (more than a ring behind), so
 * that none is old enough for the 32-bit index to wrap onto it (called every
 * 2^20 commands). */
static void dep_scrub(void)
{
    unsigned int i = ring_w;
    uint32_t p;

#define STALE(v) ((v) && (int)(i - (v)) >= RING)
    for (p = 0; p < NPAGES; p++) {
        if (STALE(pg_w[p])) pg_w[p] = 0;
        if (STALE(pg_r[p])) pg_r[p] = 0;
        if (STALE(pg_u[p])) pg_u[p] = 0;
    }
    if (STALE(rd_wmax)) rd_wmax = 0;
    if (STALE(rd_last)) {
        rd_p0 = ~0u;
        rd_p1 = 0;
        rd_last = 0;
    }
#undef STALE
}

static void rd_commit(void)
{
    uint32_t p;

    for (p = rd_p0; p <= rd_p1; p++)
        if (!pg_r[p] || (int)(rd_last - pg_r[p]) > 0)
            pg_r[p] = rd_last;
    rd_p0 = ~0u;
    rd_p1 = 0;
}

/* Command i reads pages p0..p1 (as a texture: kept open; a CLUT: directly). */
static unsigned int dep_read(unsigned int d, uint32_t p0, uint32_t p1, unsigned int i, int open)
{
    uint32_t p;

    if (open && p0 == rd_p0 && p1 == rd_p1 && rd_wmax_ok) {
        rd_last = i + 1;
        return dep_join(d, rd_wmax, i);
    }
    if (open) {
        rd_commit();
        rd_p0 = p0;
        rd_p1 = p1;
        rd_last = i + 1;
        rd_wmax = 0;
        for (p = p0; p <= p1; p++)
            rd_wmax = dep_join(rd_wmax, pg_w[p], i);
        rd_wmax_ok = 1;
        return dep_join(d, rd_wmax, i);
    }
    for (p = p0; p <= p1; p++) {
        d = dep_join(d, pg_w[p], i);
        if (!pg_r[p] || (int)(i + 1 - pg_r[p]) > 0)
            pg_r[p] = i + 1;
    }
    return d;
}

/* Command i writes pages p0..p1: a draw in its bands with layout key, or an
 * upload by every worker (key 0). */
static unsigned int dep_write(unsigned int d, uint32_t p0, uint32_t p1, uint32_t key, unsigned int i)
{
    uint32_t p;

    if (p0 <= rd_p1 && rd_p0 <= p1) {
        d = dep_join(d, rd_last, i);
        if (key)
            rd_wmax_ok = 0;
    }
    for (p = p0; p <= p1; p++) {
        d = dep_join(d, pg_r[p], i);
        d = dep_join(d, pg_u[p], i);
        if (!key) {
            d = dep_join(d, pg_w[p], i);
            pg_u[p] = i + 1;
            continue;
        }
        if (pg_key[p] != key)
            d = dep_join(d, pg_w[p], i);
        pg_w[p] = i + 1;
        pg_key[p] = key;
    }
    return d;
}

/* Do the pages this draw writes (frame, and Z if written) meet pages [tp0, tp1]? */
static int draw_overlaps(const GsCmd *cmd, uint32_t tp0, uint32_t tp1)
{
    uint32_t f0, f1, z0, z1;

    page_rows(cmd->st.fbp, cmd->st.fbw, cmd->st.fpsm, cmd->ymin, cmd->ymax, &f0, &f1);
    page_rows(cmd->st.zbp, cmd->st.fbw, cmd->st.zpsm, cmd->ymin, cmd->ymax, &z0, &z1);

    if (cmd->st.zte && !cmd->st.zmsk && z0 <= tp1 && tp0 <= z1)
        return 2;
    return f0 <= tp1 && tp0 <= f1;
}

static uint32_t psm_bits(uint32_t psm)
{
    switch (psm) {
    case PSMCT16: case PSMCT16S: case PSMZ16: case PSMZ16S: return 16;
    case PSMT8: return 8;
    case PSMT4: return 4;
    default: return 32;
    }
}

static void submit_draw(int type, const GsVertex *a, const GsVertex *b, const GsVertex *c)
{
    GsCmd *cmd = cmd_alloc();
    float y0 = a->y, y1 = a->y;
    int n = type == 0 ? 1 : (type == 1 || type == 6) ? 2 : 3, k;
    const GsVertex *vs[3] = { a, b, c };

    {   /* debugging: XENO_PC_DEBUG_NOFADE drops full-screen untextured blended sprites */
        static int nofade = -1;
        if (nofade < 0)
            nofade = getenv("XENO_PC_DEBUG_NOFADE") != NULL;
        if (nofade && type == 6 && fabsf(b->x - a->x) >= 500 && fabsf(b->y - a->y) >= 440 &&
            !BITS(r_prmodecont ? r_prim : r_prmode, 4, 1) && BITS(r_prmodecont ? r_prim : r_prmode, 6, 1))
            return;
    }
    gs_stat_prims++;    /* counted here: per-pixel counters in the workers would share a cache line */
    cmd->kind = CMD_DRAW;
    cmd->type = type;
    {   /* decoded again only after a register it depends on was written */
        static DrawState cached;

        if (ds_dirty) {
            setup_draw_state(&cached);
            ds_dirty = 0;
            ds_serial++;
        }
        cmd->st = cached;
    }
    cmd->st.c = &cmd->st.cx;
    for (k = 0; k < n; k++) {
        cmd->v[k] = *vs[k];
        if (vs[k]->y < y0) y0 = vs[k]->y;
        if (vs[k]->y > y1) y1 = vs[k]->y;
    }
    if (pc_widescreen)
        ws_squeeze(cmd, n);
    cmd->ymin = ifloor(y0);
    cmd->ymax = iceil(y1);
    if (cmd->ymin < cmd->st.scy0) cmd->ymin = cmd->st.scy0;
    if (cmd->ymax > cmd->st.scy1) cmd->ymax = cmd->st.scy1;
    if (cmd->ymin > cmd->ymax)
        return;     /* nothing visible: not submitted */
    if (gs_trace_draws > 0) {
        gs_trace_draws--;
        pc_log("draw p%d t%d ctx%d fbp %u fbw %u psm %x msk %08x | z %d/%d zbp %u zmsk %d | tme %d tfx %d abe %d (%u%u%u%u fix %u) ate %d atst %d aref %d afail %d date %d/%d fba %d tcc %d | "
               "v0 (%.1f,%.1f z%.0f) rgba %.0f %.0f %.0f %.0f | v1 (%.1f,%.1f) | sc %d..%d,%d..%d tex0 %016llx",
               cur_path, type, cmd->st.ctxt, cmd->st.fbp, cmd->st.fbw, cmd->st.fpsm, cmd->st.fbmsk, cmd->st.zte, cmd->st.ztst, cmd->st.zbp, cmd->st.zmsk,
               cmd->st.tme, cmd->st.tfx, cmd->st.abe, cmd->st.a_a, cmd->st.a_b, cmd->st.a_c, cmd->st.a_d, cmd->st.a_fix,
               cmd->st.ate, cmd->st.atst, cmd->st.aref, cmd->st.afail, cmd->st.date, cmd->st.datm,
               (int)BITS(cmd->st.c->fba, 0, 1), (int)BITS(cmd->st.cx.tex0, 34, 1),
               a->x, a->y, a->z, a->r, a->g, a->b, a->a, n > 1 ? b->x : 0, n > 1 ? b->y : 0,
               cmd->st.scx0, cmd->st.scx1, cmd->st.scy0, cmd->st.scy1, (unsigned long long)cmd->st.cx.tex0);
    }
    if (gs_gl == 2) {   /* GL draws nothing yet (stage 1a): the comparison skips these pages */
        uint32_t p0, p1;

        page_rows(cmd->st.fbp, cmd->st.fbw, cmd->st.fpsm, cmd->ymin, cmd->ymax, &p0, &p1);
        gsgl_note_draw(p0, p1);
        if (cmd->st.zte && !cmd->st.zmsk) {
            page_rows(cmd->st.zbp, cmd->st.fbw, cmd->st.zpsm, cmd->ymin, cmd->ymax, &p0, &p1);
            gsgl_note_draw(p0, p1);
        }
    }
    if (gs_gl)
        gsgl_draw(cmd);
    cmd->dep = 0;
    if (nworkers) {
        unsigned int i = ring_w, d = 0;
        uint32_t p0, p1;

        if (cmd->st.tme) {
            uint64_t t0 = cmd->st.cx.tex0;
            uint32_t tw = 1u << BITS(t0, 26, 4), th = 1u << BITS(t0, 30, 4), tbw = BITS(t0, 14, 6) * 64;
            uint32_t bytes = (tw > tbw ? tw : tbw) * th * psm_bits(BITS(t0, 20, 6)) / 8;
            uint32_t tp0 = BITS(t0, 0, 14) / 32, tp1 = (BITS(t0, 0, 14) * 256 + bytes) / 8192 + 1;
            int ov;

            if (tp1 >= NPAGES)
                tp1 = NPAGES - 1;
            if ((ov = draw_overlaps(cmd, tp0, tp1)) != 0) {
                /* samples what it draws into: see fbk_prepare (it is its own barrier) */
                cmd->kind = CMD_FEEDBACK;
                cmd->a = ov == 2;   /* Z written into the texture: drawn alone */
            }
            d = dep_read(d, tp0, tp1, i, 1);
            if (d)
                pc_stat_flush[1]++;
        }
        page_rows(cmd->st.fbp, cmd->st.fbw, cmd->st.fpsm, cmd->ymin, cmd->ymax, &p0, &p1);
        d = dep_write(d, p0, p1, layout_key(cmd->st.fbp, cmd->st.fbw, cmd->st.fpsm), i);
        if (cmd->st.zte && !cmd->st.zmsk) {
            page_rows(cmd->st.zbp, cmd->st.fbw, cmd->st.zpsm, cmd->ymin, cmd->ymax, &p0, &p1);
            d = dep_write(d, p0, p1, layout_key(cmd->st.zbp, cmd->st.fbw, cmd->st.zpsm), i);
        }
        cmd->dep = d;
    }
    cmd_submit(cmd);
}

static void submit_clut(uint64_t tex0)
{
    GsCmd *cmd;
    uint32_t cld = BITS(tex0, 61, 3);

    if (cld == 0 || !psm_is_indexed(BITS(tex0, 20, 6)))
        return;
    if (gs_gl) {
        int made = gsgl_clut(tex0, r_texclut);

        if (gs_sw_off)
            return;
        if (made && gs_gl == 2 && !nworkers) {  /* comparison: run it here, then hand over the result */
            cmd = cmd_alloc();
            cmd->dep = 0;
            cmd->kind = CMD_CLUT;
            cmd->tex0 = tex0;
            cmd->st.texclut = r_texclut;
            cmd->ymin = 0;
            cmd->ymax = 2047;
            cmd_submit(cmd);
            gsgl_clut_expect(clut);
            return;
        }
    }
    cmd = cmd_alloc();
    cmd->dep = 0;
    if (nworkers) {
        uint32_t cbp = BITS(tex0, 37, 14), p1 = (cbp * 256 + 1024) / 8192 + 1;

        cmd->dep = dep_read(0, cbp / 32, p1 < NPAGES ? p1 : NPAGES - 1, ring_w, 0);
        if (cmd->dep)
            pc_stat_flush[2]++;
    }
    cmd->kind = CMD_CLUT;
    cmd->tex0 = tex0;
    cmd->st.texclut = r_texclut;
    cmd->ymin = 0;
    cmd->ymax = 2047;
    cmd_submit(cmd);
}


/* producer side of host->local transfers */
static struct {
    int active, direct;
    TrxState st;
    uint64_t off;
    uint32_t got, expected;
    int ws;                             /* widescreen: squeeze once written */
} ptrx;

static void trx_emit(void)
{
    GsCmd *cmd;

    if (ptrx.active && !ptrx.direct && ptrx.got) {
        const TrxState *t = &ptrx.st;

        cmd = cmd_alloc();
        cmd->kind = CMD_TRANSFER;
        cmd->dep = 0;
        cmd->trx = ptrx.st;
        cmd->a = ptrx.off;
        cmd->b = ptrx.got;
        cmd->c = (uint64_t)ptrx.ws;
        cmd->ymin = 0;
        cmd->ymax = 2047;
        if (!ptrx.ws && t->h) {
            /* written whole by every worker, ordered by dependencies */
            uint32_t p0, p1;

            page_rows(t->bp, t->bw, t->psm, (int)t->sy, (int)(t->sy + t->h - 1), &p0, &p1);
            cmd->kind = CMD_UPLOAD;
            cmd->dep = dep_write(0, p0, p1, 0, ring_w);
        }
        cmd_submit(cmd);
    }
    ptrx.active = 0;
}

static uint32_t psm_bits_trx(uint32_t psm)
{
    switch (psm) {
    case PSMCT24: case PSMZ24: return 24;
    case PSMCT16: case PSMCT16S: case PSMZ16: case PSMZ16S: return 16;
    case PSMT8: case PSMT8H: return 8;
    case PSMT4: case PSMT4HL: case PSMT4HH: return 4;
    default: return 32;
    }
}

static void trx_start(void)
{
    uint32_t dir = BITS(r_trxdir, 0, 2);

    if (gs_trace_draws > 0)
        pc_log("xfer dir %u src bp %u bw %u psm %x (%u,%u) -> dst bp %u bw %u psm %x (%u,%u) size %ux%u",
               dir, (unsigned)BITS(r_bitbltbuf, 0, 14), (unsigned)BITS(r_bitbltbuf, 16, 6), (unsigned)BITS(r_bitbltbuf, 24, 6),
               (unsigned)BITS(r_trxpos, 0, 11), (unsigned)BITS(r_trxpos, 16, 11),
               (unsigned)BITS(r_bitbltbuf, 32, 14), (unsigned)BITS(r_bitbltbuf, 48, 6), (unsigned)BITS(r_bitbltbuf, 56, 6),
               (unsigned)BITS(r_trxpos, 32, 11), (unsigned)BITS(r_trxpos, 48, 11),
               (unsigned)BITS(r_trxreg, 0, 12), (unsigned)BITS(r_trxreg, 32, 12));
    trx_emit();
    if (pc_widescreen) {
        if (dir == 0)
            ws_note_upload((uint32_t)BITS(r_bitbltbuf, 32, 14));
        else if (dir == 2)
            ws_note_copy(r_bitbltbuf, r_trxreg);
    }
    if (dir == 0) {         /* host -> local */
        memset(&ptrx.st, 0, sizeof(ptrx.st));
        ptrx.st.bp = BITS(r_bitbltbuf, 32, 14);
        ptrx.st.bw = BITS(r_bitbltbuf, 48, 6);
        ptrx.st.psm = BITS(r_bitbltbuf, 56, 6);
        ptrx.st.sx = BITS(r_trxpos, 32, 11);
        ptrx.st.sy = BITS(r_trxpos, 48, 11);
        ptrx.st.w = BITS(r_trxreg, 0, 12);
        ptrx.st.h = BITS(r_trxreg, 32, 12);
        ptrx.expected = (uint32_t)(((uint64_t)ptrx.st.w * ptrx.st.h * psm_bits_trx(ptrx.st.psm) + 7) / 8);
        ptrx.got = 0;
        ptrx.active = 1;
        /* full-frame pictures: squeezed in widescreen, or swapped (pc_fbimg.c) */
        ptrx.ws = ws_transfer_is_4x3(&ptrx.st) && (pc_widescreen || pc_fbimg_any());
        if (gs_gl)
            gsgl_trx_begin(&ptrx.st, ptrx.ws);
        ptrx.direct = !nworkers || !arena || ptrx.expected > ARENA_SIZE / 4;
        if (ptrx.direct) {
            pc_stat_flush[0]++;
            gs_flush_workers();
            return;
        }
        {
            uint64_t pos = arena_w % ARENA_SIZE;

            if (pos + ptrx.expected > ARENA_SIZE)
                arena_w += ARENA_SIZE - pos;    /* keep each transfer contiguous */
            if (arena_w + ptrx.expected - arena_tail > ARENA_SIZE) {
                pc_stat_flush[0]++;
                gs_flush_workers();
            }
            ptrx.off = arena_w;
            arena_w += ptrx.expected;
        }
    } else if (dir == 2) {  /* local -> local, in order on the workers */
        GsCmd *cmd;

        if (gs_gl)
            gsgl_copy(r_bitbltbuf, r_trxpos, r_trxreg);
        if (gs_sw_off)
            return;
        cmd = cmd_alloc();

        cmd->kind = CMD_COPY;
        cmd->a = r_bitbltbuf;
        cmd->b = r_trxpos;
        cmd->c = r_trxreg;
        cmd->ymin = 0;
        cmd->ymax = 2047;
        cmd_submit(cmd);
    }
}

static void trx_data(const uint8_t *p, uint32_t bytes)
{
    uint32_t n;

    if (!ptrx.active)
        return;
    if (gs_gl) {
        gsgl_trx_data(p, bytes);
        if (gs_sw_off) {
            ptrx.got += bytes;
            if (ptrx.got >= ptrx.expected)
                ptrx.active = 0;
            return;
        }
    }
    if (ptrx.direct) {
        trx_write(&ptrx.st, p, bytes);
        ptrx.got += bytes;
        if (ptrx.ws && ptrx.got >= ptrx.expected) {
            ws_finish_rect(&ptrx.st);
            ptrx.ws = 0;
        }
        return;
    }
    n = ptrx.expected - ptrx.got;
    if (n > bytes)
        n = bytes;
    memcpy(arena + (ptrx.off % ARENA_SIZE) + ptrx.got, p, n);
    ptrx.got += n;
    if (ptrx.got >= ptrx.expected)
        trx_emit();
}

/* vertex kick */
static void vertex_kick(uint32_t x, uint32_t y, uint32_t z, uint32_t f, int draw)
{
    GsCtx *c;
    GsVertex v;
    uint32_t type = r_prim & 7;
    int ctxt = BITS(r_prmodecont ? r_prim : r_prmode, 9, 1);

    c = &ctx[ctxt];
    v.x = ((int)x - (int)BITS(c->xyoffset, 0, 16)) / 16.0f;
    v.y = ((int)y - (int)BITS(c->xyoffset, 32, 16)) / 16.0f;
    v.z = (double)z;
    v.f = (float)f;
    v.r = (float)cur_r; v.g = (float)cur_g; v.b = (float)cur_b; v.a = (float)cur_a;
    v.s = cur_s; v.t = cur_t; v.q = cur_q;
    v.u = cur_u / 16.0f; v.v = cur_v / 16.0f;

    gs_stat_kicks++;
    switch (type) {
    case 0:     /* point */
        if (draw)
            submit_draw(0, &v, NULL, NULL);
        return;
    case 1:     /* line */
        vq[vq_count++] = v;
        if (vq_count == 2) {
            if (draw) submit_draw(1, &vq[0], &vq[1], NULL);
            vq_count = 0;
        }
        return;
    case 2:     /* line strip */
        vq[vq_count++] = v;
        if (vq_count == 2) {
            if (draw) submit_draw(1, &vq[0], &vq[1], NULL);
            vq[0] = vq[1];
            vq_count = 1;
        }
        return;
    case 3:     /* triangle */
        vq[vq_count++] = v;
        if (vq_count == 3) {
            if (draw) submit_draw(3, &vq[0], &vq[1], &vq[2]);
            vq_count = 0;
        }
        return;
    case 4:     /* triangle strip */
        vq[vq_count++] = v;
        if (vq_count == 3) {
            if (draw) submit_draw(3, &vq[0], &vq[1], &vq[2]);
            vq[0] = vq[1];
            vq[1] = vq[2];
            vq_count = 2;
        }
        return;
    case 5:     /* triangle fan */
        vq[vq_count++] = v;
        if (vq_count == 3) {
            if (draw) submit_draw(3, &vq[0], &vq[1], &vq[2]);
            vq[1] = vq[2];
            vq_count = 2;
        }
        return;
    case 6:     /* sprite */
        vq[vq_count++] = v;
        if (vq_count == 2) {
            if (draw) submit_draw(6, &vq[0], &vq[1], NULL);
            vq_count = 0;
        }
        return;
    default:
        vq_count = 0;
        return;
    }
}

/* ------------------------------------------------------------------ */
/* register writes                                                      */

void gs_write_reg(uint32_t reg, uint64_t v)
{
    /* everything but the vertex attributes and transfer data feeds DrawState */
    if (reg > 0x05 && reg != 0x0C && reg != 0x0D && reg != 0x54)
        ds_dirty = 1;
    else if (reg == 0x00)
        ds_dirty = 1;
    switch (reg) {
    case 0x00:      /* PRIM */
        r_prim = v & 0x7FF;
        vq_count = 0;
        strip_parity = 0;
        break;
    case 0x01:      /* RGBAQ */
        cur_r = BITS(v, 0, 8); cur_g = BITS(v, 8, 8); cur_b = BITS(v, 16, 8); cur_a = BITS(v, 24, 8);
        { uint32_t q = (uint32_t)(v >> 32); memcpy(&cur_q, &q, 4); }
        break;
    case 0x02: {    /* ST */
        uint32_t s = (uint32_t)v, t = (uint32_t)(v >> 32);
        memcpy(&cur_s, &s, 4);
        memcpy(&cur_t, &t, 4);
        break;
    }
    case 0x03: cur_u = BITS(v, 0, 14); cur_v = BITS(v, 16, 14); break;
    case 0x04: vertex_kick(BITS(v, 0, 16), BITS(v, 16, 16), BITS(v, 32, 24), BITS(v, 56, 8), 1); break;
    case 0x05: vertex_kick(BITS(v, 0, 16), BITS(v, 16, 16), BITS(v, 32, 32), cur_f, 1); break;
    case 0x0C: vertex_kick(BITS(v, 0, 16), BITS(v, 16, 16), BITS(v, 32, 24), BITS(v, 56, 8), 0); break;
    case 0x0D: vertex_kick(BITS(v, 0, 16), BITS(v, 16, 16), BITS(v, 32, 32), cur_f, 0); break;
    case 0x06: case 0x07: ctx[reg - 6].tex0 = v; submit_clut(v); break;
    case 0x08: case 0x09: ctx[reg - 8].clamp = v; break;
    case 0x0A: cur_f = BITS(v, 56, 8); break;
    case 0x14: case 0x15: ctx[reg - 0x14].tex1 = v; break;
    case 0x16: case 0x17: {     /* TEX2: PSM and CLUT fields of TEX0 */
        uint64_t m = (0x3Full << 20) | (0x7FFFFFFFFull << 37) ;
        GsCtx *c = &ctx[reg - 0x16];
        c->tex0 = (c->tex0 & ~m) | (v & m);
        submit_clut(c->tex0);
        break;
    }
    case 0x18: case 0x19: ctx[reg - 0x18].xyoffset = v; break;
    case 0x1A: r_prmodecont = v & 1; break;
    case 0x1B: r_prmode = v & 0x7F8; break;
    case 0x1C: r_texclut = v; break;
    case 0x3B: r_texa = v; break;
    case 0x3D: r_fogcol = v; break;
    case 0x40: case 0x41: ctx[reg - 0x40].scissor = v; break;
    case 0x42: case 0x43: ctx[reg - 0x42].alpha = v; break;
    case 0x45: r_dthe = v; break;
    case 0x46: r_colclamp = v & 1; break;
    case 0x47: case 0x48: ctx[reg - 0x47].test = v; break;
    case 0x49: r_pabe = v & 1; break;
    case 0x4A: case 0x4B: ctx[reg - 0x4A].fba = v; break;
    case 0x4C: case 0x4D:
        ctx[reg - 0x4C].frame = v;
        if (gs_trace_draws > 0)
            pc_log("FRAME_%d = fbp %u (path %d)", reg - 0x4C + 1, (unsigned)(v & 0x1FF) * 32, cur_path);
        break;
    case 0x4E: case 0x4F: ctx[reg - 0x4E].zbuf = v; break;
    case 0x50: r_bitbltbuf = v; break;
    case 0x51: r_trxpos = v; break;
    case 0x52: r_trxreg = v; break;
    case 0x53: r_trxdir = v; trx_start(); break;
    case 0x54: trx_data((const uint8_t *)&v, 8); break;
    case 0x7F:      /* NOP; the PC build's widescreen marker (game.c, the field radar) */
        if (BITS(v, 32, 32) == 0x58574D4Bu)
            ws_shift = (int)BITS(v, 0, 16);
        break;
    case 0x61:      /* FINISH */
        *(volatile uint64_t *)(uintptr_t)0x12001000u |= 2;
        break;
    default: break;
    }
}

/* ------------------------------------------------------------------ */
/* GIF                                                                  */

typedef struct {
    int active;
    uint32_t nloop, flg, nreg, reg, eop;
    uint64_t regs;
} GifPath;

static GifPath gif[4];

static void gif_packed(const uint64_t *q, uint32_t r)
{
    uint64_t lo = q[0], hi = q[1];

    switch (r) {
    case 0x0: gs_write_reg(0x00, lo); break;
    case 0x1:
        cur_r = lo & 255; cur_g = (lo >> 32) & 255; cur_b = hi & 255; cur_a = (hi >> 32) & 255;
        cur_q = st_q;
        break;      /* Q comes from the last ST */
    case 0x2: {
        uint32_t s = (uint32_t)lo, t = (uint32_t)(lo >> 32), qq = (uint32_t)hi;
        memcpy(&cur_s, &s, 4);
        memcpy(&cur_t, &t, 4);
        memcpy(&st_q, &qq, 4);
        break;
    }
    case 0x3: cur_u = lo & 0x3FFF; cur_v = (lo >> 32) & 0x3FFF; break;
    case 0x4: {
        uint32_t x = lo & 0xFFFF, y = (lo >> 32) & 0xFFFF, z = (hi >> 4) & 0xFFFFFF, f = (hi >> 36) & 0xFF;
        vertex_kick(x, y, z, f, !((hi >> 47) & 1));
        break;
    }
    case 0x5: {
        uint32_t x = lo & 0xFFFF, y = (lo >> 32) & 0xFFFF, z = (uint32_t)hi;
        vertex_kick(x, y, z, cur_f, !((hi >> 47) & 1));
        break;
    }
    case 0xA: cur_f = (hi >> 36) & 0xFF; break;
    case 0xE: gs_write_reg(hi & 0xFF, lo); break;
    case 0xF: break;
    default: gs_write_reg(r, lo); break;      /* TEX0/CLAMP/XYZF3/XYZ3 written as their register */
    }
}

static void gif_transfer_now(int path, const void *data, uint32_t count)
{
    const uint64_t *q = data;
    GifPath *g = &gif[path & 3];
    uint32_t i = 0;

    cur_path = path;
    if (gs_trace_draws > 0 && path == 3)
        pc_log("gif path3: %u qwords, state active %d nloop %u flg %d | first %016llx %016llx",
               count, g->active, g->nloop, g->flg, (unsigned long long)q[0], (unsigned long long)q[1]);

    while (i < count) {
        if (!g->active || g->nloop == 0) {
            uint64_t lo = q[i * 2], hi = q[i * 2 + 1];

            i++;
            g->nloop = lo & 0x7FFF;
            g->eop = (lo >> 15) & 1;
            g->flg = (lo >> 58) & 3;
            g->nreg = (lo >> 60) & 15;
            if (!g->nreg)
                g->nreg = 16;
            g->regs = hi;
            g->reg = 0;
            g->active = g->nloop != 0;
            if ((lo >> 46) & 1)
                gs_write_reg(0x00, (lo >> 47) & 0x7FF);
            continue;
        }
        switch (g->flg) {
        case 0:     /* PACKED */
            gif_packed(&q[i * 2], (g->regs >> (g->reg * 4)) & 15);
            i++;
            if (++g->reg >= g->nreg) {
                g->reg = 0;
                g->nloop--;
            }
            break;
        case 1: {   /* REGLIST: two registers per quadword */
            int half;

            for (half = 0; half < 2 && g->nloop; half++) {
                uint32_t r = (g->regs >> (g->reg * 4)) & 15;

                if (r != 0xE && r != 0xF)
                    gs_write_reg(r == 0x1 ? 0x01 : r, q[i * 2 + half]);
                if (++g->reg >= g->nreg) {
                    g->reg = 0;
                    g->nloop--;
                }
            }
            i++;
            break;
        }
        default: {  /* IMAGE */
            uint32_t n = count - i < g->nloop ? count - i : g->nloop;

            trx_data((const uint8_t *)&q[i * 2], n * 16);
            i += n;
            g->nloop -= n;
            break;
        }
        }
        if (g->nloop == 0)
            g->active = 0;
    }
    if (path == 3 && g->active && g->flg != 2 && pc_trace) {
        static int reported;

        if (reported++ < 8)
            pc_log("gif path3: transfer of %u qwords ends inside a packet (nloop %u left, flg %d, first tag %016llx)",
                   count, g->nloop, g->flg, (unsigned long long)q[0]);
    }
}

/* ---- display capture ----
 * The window shows each displayed buffer as it was when the game flipped to
 * it. The request travels in the GIF queue, so the snapshot is taken exactly
 * after the frame's last primitive and before anything drawn later: the GIF
 * thread turns it into a CMD_READOUT, which the workers copy (each its own
 * bands) once the draws into those pages are done (a dependency, no drain),
 * into a free buffer of the readout pool (see readout_rows); the newest
 * finished one is published. The window picks it up and never waits. */
static pthread_mutex_t cap_lock = PTHREAD_MUTEX_INITIALIZER;
static int gif_threaded;
static unsigned int ro_ready_seq;
static int ro_fresh;

/* A finished copy (any thread): newer than the one published? then it is. */
static void ro_publish(int k, unsigned int seq)
{
    pthread_mutex_lock(&cap_lock);
    if (ro_ready < 0 || (int)(seq - ro_ready_seq) > 0) {
        ro_ready = k;
        ro_ready_seq = seq;
        ro_seq[k] = seq;
        ro_fresh = 1;
    }
    ro_busy[k] = 0;
    pthread_mutex_unlock(&cap_lock);
}

/* A buffer neither published, shown nor being copied into (-1: none). */
static int ro_take_free(void)
{
    int k, got = -1;

    if (!ro_buf[0])
        for (k = 0; k < RO_BUFS; k++)
            ro_buf[k] = calloc(RO_MAX, 4);
    pthread_mutex_lock(&cap_lock);
    for (k = 0; k < RO_BUFS; k++)
        if (k != ro_ready && k != ro_inuse && !ro_busy[k]) {
            ro_busy[k] = 1;
            got = k;
            break;
        }
    pthread_mutex_unlock(&cap_lock);
    return got;
}

/* GIF thread (or the device thread without one: drained, copied here). */
static void gs_capture_now(uint64_t pmode, uint64_t dispfb, uint64_t display)
{
    uint32_t fbp = (uint32_t)(dispfb & 0x1FF) * 32, fbw = (uint32_t)((dispfb >> 9) & 0x3F);
    uint32_t psm = (uint32_t)((dispfb >> 15) & 0x1F);
    int dbx = (int)((dispfb >> 32) & 0x7FF), dby = (int)((dispfb >> 43) & 0x7FF);
    int magh = (int)((display >> 23) & 0xF) + 1, magv = (int)((display >> 27) & 3) + 1;
    int dw = (int)((display >> 32) & 0xFFF) + 1, dh = (int)((display >> 44) & 0x7FF) + 1;
    int w = dw / magh, h = dh / magv, k = ro_take_free();
    unsigned int seq = ++ro_next_seq;
    GsCmd *cmd;

    if (k < 0) {
        pc_stat_readout[1]++;
        return;
    }
    pc_stat_readout[0]++;
    if (!(pmode & 3) || fbw == 0 || w <= 0 || h <= 0) {
        ro_w[k] = 640;
        ro_h[k] = 448;
        memset(ro_buf[k], 0, 640 * 448 * 4);
        ro_publish(k, seq);
        return;
    }
    if (w > 1024) w = 1024;
    if (h > 1024) h = 1024;
    ro_w[k] = w;
    ro_h[k] = h;
    if (gs_gl == 1 && gif_threaded) {   /* the GPU GS: read the shown rectangle back (published when the GPU is done) */
        if (getenv("XENO_PC_GL_SYNC_READ")) {
            gsgl_read_rect32(fbp, fbw, psm, dbx, dby, w, h, ro_buf[k]);
            ro_publish(k, seq);
        } else {
            gsgl_read_async(fbp, fbw, psm, dbx, dby, w, h, k, seq);
        }
        return;
    }
    if (!nworkers || !gif_threaded) {
        if (gif_threaded)
            gs_flush_workers();     /* on the GIF thread: everything before is drawn (gs_flush would wait for itself) */
        else
            gs_flush();
        gs_read_rect32(fbp, fbw, psm, dbx, dby, w, h, ro_buf[k]);
        ro_publish(k, seq);
        return;
    }
    ro_done[k] = 0;
    cmd = cmd_alloc();
    cmd->kind = CMD_READOUT;
    cmd->type = (int)seq;
    cmd->a = (uint64_t)(fbp & 0x3FFF) << 8 | (uint64_t)(fbw & 63) << 22 | (uint64_t)(psm & 63) << 28 |
             (uint64_t)(dbx & 2047) << 34 | (uint64_t)(dby & 2047) << 45;
    cmd->b = (uint64_t)w | (uint64_t)h << 16;
    cmd->c = (uint64_t)k;
    cmd->ymin = 0;
    cmd->ymax = 2047;
    {
        uint32_t p0, p1;

        page_rows(fbp, fbw, psm, dby, dby + h - 1, &p0, &p1);
        cmd->dep = dep_read(0, p0, p1, ring_w, 0);
    }
    cmd_submit(cmd);
}

/* Window thread: the newest snapshot, if one arrived since the last call
 * (it stays valid until the next call). */
int gs_capture_take(const uint32_t **pixels, int *w, int *h)
{
    int k;

    pthread_mutex_lock(&cap_lock);
    if (!ro_fresh) {
        pthread_mutex_unlock(&cap_lock);
        return 0;
    }
    k = ro_ready;
    ro_inuse = k;
    ro_fresh = 0;
    pthread_mutex_unlock(&cap_lock);
    *pixels = ro_buf[k];
    *w = ro_w[k];
    *h = ro_h[k];
    return 1;
}

/* ---- GIF thread: the device thread queues GIF data, this thread parses it,
 * assembles primitives and feeds the rasterizer workers. ---- */
#define GQ_QWORDS (1u << 20)               /* 16 MiB ring of quadwords */
#define GQ_RESET 4                         /* header path value: reset every GIF path */
#define GQ_CAPTURE 5                       /* header path value: snapshot the displayed buffer */
#define GQ_MEMSYNC 6                       /* header path value: GL local memory -> gs_mem (recording) */
static uint64_t (*gq)[2];
static volatile unsigned int gq_w, gq_r;    /* in quadwords */
static volatile int gq_sleeping;
static int gif_threaded;

static void gq_put(const void *q, uint32_t count, int path)
{
    const uint64_t *src = q;
    uint32_t done = 0;

    while (done < count) {
        uint32_t n = count - done, w, room;

        if (n > 4096)
            n = 4096;
        /* header quadword: path and count */
        if (GQ_QWORDS - (gq_w - __atomic_load_n(&gq_r, __ATOMIC_ACQUIRE)) < n + 1) {
            unsigned long long t0 = __builtin_ia32_rdtsc();

            while ((room = GQ_QWORDS - (gq_w - __atomic_load_n(&gq_r, __ATOMIC_ACQUIRE))) < n + 1)
                __builtin_ia32_pause();
            pc_tsc_gqfull += __builtin_ia32_rdtsc() - t0;
        }
        w = gq_w;
        gq[w % GQ_QWORDS][0] = (uint64_t)path;
        gq[w % GQ_QWORDS][1] = n;
        w++;
        {   /* at most two runs (the ring wraps) */
            uint32_t pos = w % GQ_QWORDS, first = GQ_QWORDS - pos < n ? GQ_QWORDS - pos : n;

            memcpy(gq[pos], src + (size_t)done * 2, (size_t)first * 16);
            if (first < n)
                memcpy(gq[0], src + (size_t)(done + first) * 2, (size_t)(n - first) * 16);
            w += n;
        }
        __atomic_store_n(&gq_w, w, __ATOMIC_SEQ_CST);
        if (__atomic_load_n(&gq_sleeping, __ATOMIC_SEQ_CST))
            futex_wake_all(&gq_w);
        done += n;
    }
}

static void *gif_thread_main(void *arg)
{
    int idle = 0;

    (void)arg;
    for (;;) {
        unsigned int r = gq_r, w = __atomic_load_n(&gq_w, __ATOMIC_ACQUIRE);

        if (gs_gl && r != w)
            gsgl_thread_start();    /* XENO_PC_RENDERER=gl: the GL context moves here */

        if (r == w) {
            if (!idle && woke_w != ring_w)
                wake_workers();
            if (gs_gl == 1 && (idle & 255) == 0)
                gsgl_poll_readback(0);      /* a shown frame the GPU has finished */
            if (gs_gl == 1 && idle >= 3000)
                gsgl_poll_readback(1);      /* about to sleep: wait for it */
            if (++idle < 3000) {
                __builtin_ia32_pause();
            } else {
                __atomic_store_n(&gq_sleeping, 1, __ATOMIC_SEQ_CST);
                if (__atomic_load_n(&gq_w, __ATOMIC_SEQ_CST) == w)
                    futex_wait(&gq_w, w);
                __atomic_store_n(&gq_sleeping, 0, __ATOMIC_SEQ_CST);
                idle = 0;
            }
            continue;
        }
        idle = 0;
        while (r != w) {
            int path = (int)gq[r % GQ_QWORDS][0];
            uint32_t n = (uint32_t)gq[r % GQ_QWORDS][1], k;

            r++;
            if (path == GQ_RESET) {
                memset(gif, 0, sizeof(gif));
                __atomic_store_n(&gq_r, r, __ATOMIC_RELEASE);
                continue;
            }
            if (path == GQ_MEMSYNC) {
                r += n;
                if (gs_gl == 1)
                    gsgl_read_mem((uint32_t *)gs_mem);
                __atomic_store_n(&gq_r, r, __ATOMIC_RELEASE);
                continue;
            }
            if (path == GQ_CAPTURE) {
                uint64_t pmode = gq[r % GQ_QWORDS][0], dispfb = gq[r % GQ_QWORDS][1];
                uint64_t display = gq[(r + 1) % GQ_QWORDS][0];

                r += n;
                gs_capture_now(pmode, dispfb, display);
                __atomic_store_n(&gq_r, r, __ATOMIC_RELEASE);
                continue;
            }
            /* contiguous runs are parsed in place; the ring wrap splits them */
            for (k = 0; k < n;) {
                uint32_t pos = r % GQ_QWORDS, run = n - k;

                if (pos + run > GQ_QWORDS)
                    run = GQ_QWORDS - pos;
                gif_transfer_now(path, gq[pos], run);
                r += run;
                k += run;
            }
            __atomic_store_n(&gq_r, r, __ATOMIC_RELEASE);
        }
    }
    return NULL;
}

static FILE *rec_file;
static void rec_put(uint32_t kind, uint32_t a, const void *data, uint32_t qwords);
enum { REC_GIF = 1, REC_RESET = 2, REC_PRESENT = 3, REC_END = 4 };

/* GIF reset (sceGsResetGraph, GIF_CTRL.RST): every path drops a half-done
 * packet. Device thread only, in order with the GIF data. */
void gif_reset_paths(void)
{
    if (rec_file)
        rec_put(REC_RESET, 0, NULL, 0);
    if (gif_threaded) {
        uint32_t w;

        while (GQ_QWORDS - (gq_w - __atomic_load_n(&gq_r, __ATOMIC_ACQUIRE)) < 1)
            __builtin_ia32_pause();
        w = gq_w;
        gq[w % GQ_QWORDS][0] = GQ_RESET;
        gq[w % GQ_QWORDS][1] = 0;
        __atomic_store_n(&gq_w, w + 1, __ATOMIC_SEQ_CST);
        if (__atomic_load_n(&gq_sleeping, __ATOMIC_SEQ_CST))
            futex_wake_all(&gq_w);
    } else {
        memset(gif, 0, sizeof(gif));
    }
}

/* Device thread, in order with the GIF data: snapshot the displayed buffer
 * once everything queued so far is drawn. */
void gs_capture_request(uint64_t pmode, uint64_t dispfb, uint64_t display)
{
    if (gif_threaded) {
        uint32_t w;

        while (GQ_QWORDS - (gq_w - __atomic_load_n(&gq_r, __ATOMIC_ACQUIRE)) < 3)
            __builtin_ia32_pause();
        w = gq_w;
        gq[w % GQ_QWORDS][0] = GQ_CAPTURE;
        gq[w % GQ_QWORDS][1] = 2;
        gq[(w + 1) % GQ_QWORDS][0] = pmode;
        gq[(w + 1) % GQ_QWORDS][1] = dispfb;
        gq[(w + 2) % GQ_QWORDS][0] = display;
        gq[(w + 2) % GQ_QWORDS][1] = 0;
        __atomic_store_n(&gq_w, w + 3, __ATOMIC_SEQ_CST);
        if (__atomic_load_n(&gq_sleeping, __ATOMIC_SEQ_CST))
            futex_wake_all(&gq_w);
    } else {
        gs_capture_now(pmode, dispfb, display);
    }
}

/* ---- GIF stream recording (XENO_PC_GIF_RECORD=<file>) ----
 * From presented frame XENO_PC_GIF_RECORD_FRAME (default 1) for
 * XENO_PC_GIF_RECORD_FRAMES frames (default 300; with XENO_PC_GIF_RECORD_MOVIE=<n>
 * the start frame counts from the end of the n-th movie): a snapshot of local memory
 * and the GS/GIF registers, then every GIF transfer, path reset and present.
 * pc/tools/gsreplay.c plays it back through this file's GS alone, to check
 * that rasterizer changes are bit-exact and to time the GS without the game. */
static unsigned int rec_left, rec_movie;
unsigned int pc_movies_closed;

/* Device thread: everything queued is done and gs_mem is current (with the
 * GL renderer local memory lives on the GPU: the GIF thread copies it back). */
static void rec_sync(void)
{
    gs_flush();
    if (gs_gl == 1 && gif_threaded) {
        uint32_t w;

        while (GQ_QWORDS - (gq_w - __atomic_load_n(&gq_r, __ATOMIC_ACQUIRE)) < 1)
            __builtin_ia32_pause();
        w = gq_w;
        gq[w % GQ_QWORDS][0] = GQ_MEMSYNC;
        gq[w % GQ_QWORDS][1] = 0;
        __atomic_store_n(&gq_w, w + 1, __ATOMIC_SEQ_CST);
        if (__atomic_load_n(&gq_sleeping, __ATOMIC_SEQ_CST))
            futex_wake_all(&gq_w);
        gs_flush();
    }
}

/* Device thread: brings gs_mem up to date with everything drawn so far, for
 * sceGsExecStoreImage (GS local -> host, the save-screen snapshot). */
void gs_sync_local_mem(void)
{
    rec_sync();
    if (gs_gl == 1 && !gif_threaded)
        gsgl_read_mem((uint32_t *)gs_mem);
}

static void rec_state(FILE *f, int save)
{
#define REC_IO(p, n) ((void)(save ? fwrite((p), 1, (n), f) : fread((p), 1, (n), f)))
#define REC_V(v) REC_IO(&(v), sizeof(v))
    REC_IO(gs_mem, sizeof(gs_mem));
    REC_V(ctx); REC_V(r_prim); REC_V(r_prmode); REC_V(r_prmodecont); REC_V(r_texclut); REC_V(r_texa);
    REC_V(r_fogcol); REC_V(r_colclamp); REC_V(r_pabe); REC_V(r_dthe);
    REC_V(r_bitbltbuf); REC_V(r_trxpos); REC_V(r_trxreg); REC_V(r_trxdir);
    REC_V(cur_r); REC_V(cur_g); REC_V(cur_b); REC_V(cur_a); REC_V(cur_f);
    REC_V(cur_q); REC_V(cur_s); REC_V(cur_t); REC_V(cur_u); REC_V(cur_v);
    REC_V(vq); REC_V(vq_count); REC_V(strip_parity); REC_V(gif);
#undef REC_V
#undef REC_IO
}

static void rec_put(uint32_t kind, uint32_t a, const void *data, uint32_t qwords)
{
    uint32_t h[3] = { kind, a, qwords };

    fwrite(h, 4, 3, rec_file);
    if (qwords)
        fwrite(data, 16, qwords, rec_file);
}

/* XENO_PC_CONTROL "record NAME [frames]" (pc_video.c, device thread): start
 * recording at the next presented frame. */
static char rec_ctl_path[1024];
static unsigned int rec_ctl_frames;
static int rec_ctl_pending;

void gs_record_start(const char *path, unsigned int frames)
{
    snprintf(rec_ctl_path, sizeof(rec_ctl_path), "%s", path);
    rec_ctl_frames = frames ? frames : 300;
    rec_ctl_pending = 1;
}

/* Display side, once per presented frame (device thread). */
void gs_record_frame(unsigned int frame_no)
{
    static int init;
    static unsigned int from;

    if (!init) {
        const char *e = getenv("XENO_PC_GIF_RECORD");
        init = 1;
        if (!e || !*e)
            return;
        from = getenv("XENO_PC_GIF_RECORD_FRAME") ? (unsigned)atoi(getenv("XENO_PC_GIF_RECORD_FRAME")) : 1;
        rec_movie = getenv("XENO_PC_GIF_RECORD_MOVIE") ? (unsigned)atoi(getenv("XENO_PC_GIF_RECORD_MOVIE")) : 0;
        rec_left = getenv("XENO_PC_GIF_RECORD_FRAMES") ? (unsigned)atoi(getenv("XENO_PC_GIF_RECORD_FRAMES")) : 300;
        if (frame_no > from && !rec_movie)
            from = frame_no;
    }
    if (rec_ctl_pending && !rec_file) {
        rec_ctl_pending = 0;
        rec_file = fopen(rec_ctl_path, "wb");
        if (!rec_file) {
            pc_log("gif record: cannot write %s", rec_ctl_path);
            return;
        }
        rec_left = rec_ctl_frames;
        rec_sync();
        rec_put(0x47535231u, frame_no, NULL, 0);    /* "1RSG" */
        rec_state(rec_file, 1);
        pc_log("gif record: %s from frame %u, %u frames", rec_ctl_path, frame_no, rec_left);
        return;
    }
    if (rec_movie) {    /* XENO_PC_GIF_RECORD_MOVIE=<n>: the frame number counts from the n-th movie's end */
        if (pc_movies_closed < rec_movie)
            return;
        from += frame_no;
        rec_movie = 0;
    }
    if (rec_file) {
        rec_put(REC_PRESENT, frame_no, NULL, 0);
        if (--rec_left == 0) {
            rec_put(REC_END, 0, NULL, 0);
            fclose(rec_file);
            rec_file = NULL;
            pc_log("gif record: done at frame %u", frame_no);
        }
    } else if (rec_left && frame_no == from) {
        rec_file = fopen(getenv("XENO_PC_GIF_RECORD"), "wb");
        if (!rec_file)
            return;
        rec_sync();
        rec_put(0x47535231u, frame_no, NULL, 0);    /* "1RSG" */
        rec_state(rec_file, 1);
        pc_log("gif record: from frame %u, %u frames", frame_no, rec_left);
    }
}

void gif_transfer(int path, const void *data, uint32_t count)
{
    if (rec_file)
        rec_put(REC_GIF, (uint32_t)path, data, count);
    if (gif_threaded)
        gq_put(data, count, path);
    else
        gif_transfer_now(path, data, count);
}

/* Reads a w x h rectangle of a frame buffer as RGBA (alpha forced opaque). */
void gs_read_rect32(uint32_t bp, uint32_t bw, uint32_t psm, int x0, int y0, int w, int h, uint32_t *out)
{
    int x, y;

    if (psm == PSMCT32 || psm == PSMCT24) {
        for (y = 0; y < h; y++) {
            uint32_t *o = out + (size_t)y * w;
            int yy = y0 + y;

            for (x = 0; x < w; x++)
                o[x] = gs_mem[addr32(bp, bw, x0 + x, yy, blk32)] | 0xFF000000u;
        }
        return;
    }
    for (y = 0; y < h; y++)
        for (x = 0; x < w; x++)
            out[(size_t)y * w + x] = gs_read_pixel32(bp, bw, psm, x0 + x, y0 + y) | 0xFF000000u;
}

/* Frame buffer base (in 2048-word pages) the drawing context 1 renders to. */
uint32_t gs_draw_fbp(void)
{
    return BITS(ctx[0].frame, 0, 9);
}

/* Frame completion without blocking (device thread, window present): mark
 * the GIF queue when a new buffer is displayed; the frame is done once the GIF
 * thread parsed past the mark and the workers drained what was submitted by
 * then (gs_ring_mark once the GIF mark is reached). */
unsigned int gs_gif_mark(void) { return gif_threaded ? __atomic_load_n(&gq_w, __ATOMIC_ACQUIRE) : 0; }
int gs_gif_reached(unsigned int mark)
{
    return !gif_threaded || (int)(__atomic_load_n(&gq_r, __ATOMIC_ACQUIRE) - mark) >= 0;
}
unsigned int gs_ring_mark(void) { return ring_w; }
int gs_ring_reached(unsigned int mark) { return !nworkers || (int)(ring_min_r() - mark) >= 0; }

/* Waits until the GIF thread has parsed everything and the workers have
 * drawn it (device thread: the display readout). */
void gs_flush(void)
{
    if (gif_threaded)
        while (__atomic_load_n(&gq_r, __ATOMIC_ACQUIRE) != gq_w)
            __builtin_ia32_pause();
    gs_flush_workers();
}

void gif_xgkick(const uint8_t *vu_mem, uint32_t addr)
{
    uint32_t start = addr, total = 0;
    static uint64_t pkt[1024 * 2 + 2];

    /* walk tags until EOP; the packet wraps around the 16 KiB data memory */
    for (;;) {
        const uint64_t *t = (const uint64_t *)(vu_mem + (addr & 0x3FF) * 16);
        uint64_t lo = t[0];
        uint32_t nloop = lo & 0x7FFF, flg = (lo >> 58) & 3, nreg = (lo >> 60) & 15, n, k;
        int eop = (lo >> 15) & 1;

        if (!nreg)
            nreg = 16;
        n = flg == 0 ? nloop * nreg : flg == 1 ? (nloop * nreg + 1) / 2 : nloop;
        if (total + n + 1 > 1024) {
            static int warned;
            if (warned++ < 5)
                pc_log("XGKICK at %u: no EOP within the 16 KiB VU1 memory, stopped", start);
                { extern void pc_vif_dump(const char *); pc_vif_dump("XGKICK without EOP"); }
            break;
        }
        for (k = 0; k <= n; k++, addr++)
            memcpy(&pkt[(total + k) * 2], vu_mem + (addr & 0x3FF) * 16, 16);
        total += n + 1;
        if (eop)
            break;
    }
    if (total)
        gif_transfer(1, pkt, total);
}

__attribute__((constructor)) static void gs_init(void)
{
    gs_build_tables();
    {
        const char *e = getenv("XENO_PC_GS_THREADS");
        long n;

        if (e) {
            n = atol(e);
        } else {
            /* half the CPUs this process may run on (taskset counts): the
             * device thread (VU1), the GIF thread, the EE, IOP and audio
             * need the rest; on 8 threads 4 workers beat 6 in the KOS-MOS
             * scene (24 vs 22 game fps) */
            cpu_set_t set;

            n = sysconf(_SC_NPROCESSORS_ONLN);
            if (sched_getaffinity(0, sizeof(set), &set) == 0)
                n = CPU_COUNT(&set);
            n /= 2;
        }
        int i;

        if (n > 14) n = 14;
        {   /* XENO_PC_RENDERER=gl: the GS on the GPU, on the GIF thread (no raster workers) */
            extern int gsgl_wanted(void);

            if (gsgl_wanted()) {
                gs_gl = 1;
                gs_sw_off = 1;
                n = 0;
            }
        }
        if (getenv("XENO_PC_GS_BAND_LINES")) {
            int l = atoi(getenv("XENO_PC_GS_BAND_LINES"));
            for (band_sh = 0; band_sh < 6 && (2 << band_sh) <= l; band_sh++)
                ;
        }
        if (n < 0) n = 0;
        nworkers = (int)n;
        if (nworkers)
            arena = malloc(ARENA_SIZE);
        if ((nworkers || gs_gl) && !getenv("XENO_PC_NO_GIF_THREAD")) {
            pthread_t gt;
            gq = malloc(sizeof(*gq) * GQ_QWORDS);
            if (gq && pthread_create(&gt, NULL, gif_thread_main, NULL) == 0) {
                pthread_detach(gt);
                gif_threaded = 1;
            }
        }
        for (i = 0; i < nworkers; i++) {
            pthread_t t;
            if (pthread_create(&t, NULL, worker_main, (void *)(intptr_t)i) != 0) {
                nworkers = i;
                break;
            }
            pthread_detach(t);
        }
    }
    ctx[0].scissor = ctx[1].scissor = (2047ull << 16) | (2047ull << 48);
    {
        const char *e = getenv("XENO_PC_WIDESCREEN");
        pc_widescreen = e && *e && *e != '0';
    }
}

int gs_workers(void)
{
    return nworkers;
}

#include "pc_gs_gl.inc"
