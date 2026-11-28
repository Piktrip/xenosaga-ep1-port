/* HD texture replacement for the GPU GS (included by pc_gs_gl.inc).
 *
 * Loads PCSX2-format texture packs (the "replacements" folder of a PCSX2
 * game, e.g. SLUS-20469/replacements/) from $XENO_PC_TEXTURE_DIR (default
 * mods/textures; subfolders are searched) and draws a matching replacement
 * at its own resolution instead of the game's texture.
 *
 * Names and hashes follow PCSX2's GSTextureReplacements.cpp and
 * GSTextureCache.cpp (HashCacheKey::Create, HashTextureLevel,
 * SourceRegion::Create):
 *   <texhash>-<cluthash>[-r<region>]-<bits>.dds
 *   texhash  XXH3-64 of the texture: the GS memory blocks it covers as they
 *            are stored (whole blocks, no region, at least one block), or
 *            else the texture unswizzled to one byte per texel (palette
 *            indices, PSMT4 too), row by row, over its region
 *   cluthash XXH3-64 of the palette expanded to 32 bits (16-bit entries
 *            with TEXA), 16 or 256 entries
 *   region   old names: minX | maxX << 16 | minY << 32 | maxY << 48 (only
 *            the width and height count), new names: r<w>x<h>
 *   bits     PSM:6 TW:4 TH:4 (bit 14, the old TCC, is ignored)
 * Paletted textures (PSMT8, PSMT4) and 32-bit ones (PSMCT32, no palette
 * hash: <texhash>[-r<w>x<h>]-<bits>.dds) are looked up: replacements of
 * other formats are skipped. A 32-bit replacement holds the texels as the
 * game stores them (alpha 0x80 = opaque). XENO_PC_TEXTURE_DUMP=<dir> saves
 * each 32-bit texture drawn as <name>.png (raw alpha), named as a
 * replacement of it would be (hd_dump).
 *
 * The CPU keeps a mirror of local memory for this (gs_mem, unused by the GPU
 * GS otherwise), written by a mirror thread: host uploads, local copies of
 * uploaded data; blocks a GPU target draws into are marked as not
 * replaceable. Only with a pack loaded; without one nothing here runs.
 *
 * Lookups are cached per texture (base, width, format, size, CLAMP) and
 * checked against per-block write serials; a texture one upload wrote is
 * also known by that upload's hash, so content is hashed about once. Files are read on a loader thread; the GIF thread
 * uploads them once per frame (hdtex_frame) as compressed GL textures
 * sampled through bindless handles (GL_ARB_bindless_texture), least
 * recently used ones evicted above the budget (XENO_PC_TEXTURE_MB, 1024).
 */

#define XXH_INLINE_ALL
#include <xxhash.h>
#include <dirent.h>
#include <sys/stat.h>

#ifndef GL_COMPRESSED_RGBA_S3TC_DXT1_EXT
#define GL_COMPRESSED_RGBA_S3TC_DXT1_EXT 0x83F1
#define GL_COMPRESSED_RGBA_S3TC_DXT3_EXT 0x83F2
#define GL_COMPRESSED_RGBA_S3TC_DXT5_EXT 0x83F3
#endif
#ifndef GL_COMPRESSED_RGBA_BPTC_UNORM
#define GL_COMPRESSED_RGBA_BPTC_UNORM 0x8E8C
#endif
#ifndef GL_COMPRESSED_RED_RGTC1
#define GL_COMPRESSED_RED_RGTC1 0x8DBB
#define GL_COMPRESSED_RG_RGTC2 0x8DBD
#endif

typedef uint64_t (APIENTRY *PFN_hdGetTextureHandle)(GLuint);
typedef void (APIENTRY *PFN_hdHandleResident)(uint64_t);
typedef void (APIENTRY *PFN_hdCompressedTexImage2D)(GLenum, GLint, GLenum, GLsizei, GLsizei, GLint, GLsizei, const void *);
typedef void (APIENTRY *PFN_hdTexImage2D)(GLenum, GLint, GLint, GLsizei, GLsizei, GLint, GLenum, GLenum, const void *);
static PFN_hdGetTextureHandle hd_glGetTextureHandle;
static PFN_hdHandleResident hd_glMakeResident, hd_glMakeNonResident;
static PFN_hdCompressedTexImage2D hd_glCompressedTexImage2D;
static PFN_hdTexImage2D hd_glTexImage2D;

static int hd_on;                   /* a pack is loaded and bindless textures work */
int pc_font_soft_shadow;            /* soft-shadow replacements in use: xgl_font.c draws outlines as one shadow copy */
static int hd_bindless;             /* the draw shader has HDTEX */
/* the GPU GS alone (gs_mem is the software GS's in the gsreplay comparison) */
#define HD_ACTIVE (hd_on && gs_gl == 1)
/* lookups, hashes, hits, loads, evictions, palette misses, GPU-drawn, size not in the pack, uploads mirrored, skipped */
static unsigned long hd_stat[12];

/* ---- the pack ---- */

typedef struct {
    uint64_t th, ch;                /* texture / palette hash */
    uint32_t rw, rh, bits;          /* region size (0: none), PSM | TW << 6 | TH << 10 */
    uint32_t path;                  /* offset in hd_paths */
    uint32_t game;                  /* in a pc-port folder: hashed over the game's CLAMP region (hd_game_try) */
    uint32_t soft;                  /* in a soft-shadow folder: black draws of it sample blurred (hd_sample) */
} HdName;

static HdName *hd_names;
static uint32_t hd_nnames, hd_names_cap;
static int32_t *hd_ntab;            /* open addressing: index into hd_names, -1 empty */
static uint32_t hd_ntab_mask;
static char *hd_paths;
static size_t hd_paths_n, hd_paths_cap;
/* (bits, rw, rh) shapes in the pack: candidate regions not among them are not hashed */
static uint64_t *hd_shapes;
static uint32_t hd_shapes_mask;

static uint32_t hd_mix(uint64_t a, uint64_t b, uint32_t c)
{
    uint64_t h = a * 0x9E3779B97F4A7C15ull ^ ((b << 17 | b >> 47) + 0x632BE59BD9B4E019ull);

    h ^= (uint64_t)c * 0xC2B2AE3D27D4EB4Full;
    h ^= h >> 29;
    h *= 0xBF58476D1CE4E5B9ull;
    return (uint32_t)(h ^ (h >> 32));
}

static uint64_t hd_shape_key(uint32_t bits, uint32_t rw, uint32_t rh)
{
    return 1ull << 63 | (uint64_t)bits << 32 | (uint64_t)(rw & 0xFFFF) << 16 | (rh & 0xFFFF);
}

static int hd_shape_has(uint32_t bits, uint32_t rw, uint32_t rh)
{
    uint64_t k = hd_shape_key(bits, rw, rh);
    uint32_t i = hd_mix(k, 0, 0) & hd_shapes_mask;

    while (hd_shapes[i]) {
        if (hd_shapes[i] == k)
            return 1;
        i = (i + 1) & hd_shapes_mask;
    }
    return 0;
}

static int hd_find(uint64_t th, uint64_t ch, uint32_t rw, uint32_t rh, uint32_t bits)
{
    uint32_t i = hd_mix(th, ch, bits ^ rw << 14 ^ rh << 23) & hd_ntab_mask;

    while (hd_ntab[i] >= 0) {
        const HdName *n = &hd_names[hd_ntab[i]];

        if (n->th == th && n->ch == ch && n->rw == rw && n->rh == rh && n->bits == bits)
            return hd_ntab[i];
        i = (i + 1) & hd_ntab_mask;
    }
    return -1;
}

/* PCSX2's ParseReplacementName: texhash-cluthash-r<w>x<h>-bits, texhash-r<w>x<h>-bits,
 * the old region forms (r<64-bit region>), texhash-cluthash-bits, texhash-bits */
static int hd_parse(const char *fn, HdName *o)
{
    char ext[8];
    unsigned long long a, b, r;
    unsigned int w, h, bits;
    int n;

    memset(o, 0, sizeof(*o));
#define END(p) (sscanf(p, "%7s", ext) == 1 && !strcasecmp(ext, ".dds"))
    if (sscanf(fn, "%llx-%llx-r%ux%u-%8x%n", &a, &b, &w, &h, &bits, &n) == 5 && END(fn + n)) {
        o->th = a; o->ch = b; o->rw = w; o->rh = h;
    } else if (sscanf(fn, "%llx-r%ux%u-%8x%n", &a, &w, &h, &bits, &n) == 4 && END(fn + n)) {
        o->th = a; o->rw = w; o->rh = h;
    } else if (sscanf(fn, "%llx-%llx-r%llx-%8x%n", &a, &b, &r, &bits, &n) == 4 && END(fn + n)) {
        o->th = a; o->ch = b;
        o->rw = (uint32_t)(int16_t)((r >> 16) & 0xFFFF) - (uint32_t)(int16_t)(r & 0xFFFF);
        o->rh = (uint32_t)(int16_t)(r >> 48) - (uint32_t)(int16_t)((r >> 32) & 0xFFFF);
    } else if (sscanf(fn, "%llx-r%llx-%8x%n", &a, &r, &bits, &n) == 3 && END(fn + n)) {
        o->th = a;
        o->rw = (uint32_t)(int16_t)((r >> 16) & 0xFFFF) - (uint32_t)(int16_t)(r & 0xFFFF);
        o->rh = (uint32_t)(int16_t)(r >> 48) - (uint32_t)(int16_t)((r >> 32) & 0xFFFF);
    } else if (sscanf(fn, "%llx-%llx-%8x%n", &a, &b, &bits, &n) == 3 && END(fn + n)) {
        o->th = a; o->ch = b;
    } else if (sscanf(fn, "%llx-%8x%n", &a, &bits, &n) == 2 && END(fn + n)) {
        o->th = a;
    } else
        return 0;
#undef END
    o->bits = bits & 0x3FFF;    /* PSM TW TH; the TEXA bits only count for 16-bit formats */
    return (bits & 63) == PSMT8 || (bits & 63) == PSMT4 || ((bits & 63) == PSMCT32 && !o->ch);   /* the formats looked up */
}

static void hd_scan(const char *dir, int depth)
{
    DIR *d = opendir(dir);
    struct dirent *e;

    if (!d)
        return;
    while ((e = readdir(d)) != NULL) {
        char path[4096];
        HdName nm;
        size_t len;
        struct stat sb;

        if (e->d_name[0] == '.')
            continue;
        snprintf(path, sizeof(path), "%s/%s", dir, e->d_name);
        if (e->d_type == DT_DIR || (e->d_type == DT_UNKNOWN && !stat(path, &sb) && S_ISDIR(sb.st_mode))) {
            if (depth < 8)
                hd_scan(path, depth + 1);
            continue;
        }
        if (!hd_parse(e->d_name, &nm))
            continue;
        if (hd_nnames == hd_names_cap) {
            hd_names_cap = hd_names_cap ? hd_names_cap * 2 : 4096;
            hd_names = realloc(hd_names, sizeof(HdName) * hd_names_cap);
        }
        len = strlen(path) + 1;
        if (hd_paths_n + len > hd_paths_cap) {
            hd_paths_cap = (hd_paths_cap + len) * 2;
            hd_paths = realloc(hd_paths, hd_paths_cap);
        }
        memcpy(hd_paths + hd_paths_n, path, len);
        nm.path = (uint32_t)hd_paths_n;
        nm.game = strstr(path, "/pc-port/") != NULL;
        nm.soft = strstr(path, "/soft-shadow/") != NULL;
        hd_paths_n += len;
        hd_names[hd_nnames++] = nm;
    }
    closedir(d);
}

/* ---- the CPU mirror: block write serials ---- */

#define HD_GPU 0x80000000u          /* block last written by the GPU (a target, a copy of one) */
#define HD_NBLK (GS_MEM_WORDS / 64)
static uint32_t hd_blk[HD_NBLK];    /* serial of the last write, | HD_GPU */
static uint32_t hd_serial = 1;      /* bumped at every change of hd_blk */
static uint32_t hd_up = 1;          /* bumped at every mirrored write (upload, copy) */
static unsigned int hd_tmark[GL_MAXT];   /* hd_up when a target's blocks were last marked */
static TrxState hd_trx;
static int hd_trx_on;
/* recent writes (serial, block span): most checks find none over a texture */
#define HD_NLOG 1024
static struct { uint32_t serial, b0, b1; } hd_log[HD_NLOG];
static unsigned int hd_nlog;
/* recent uploads, for PCSX2's region guess (no region, CLAMP on both axes) */
#define HD_NTR 64
static struct { uint32_t bp, bw, psm, x1, y1; } hd_tr[HD_NTR];
static unsigned int hd_ntr;

static void hd_blk_size(uint32_t psm, int *bw, int *bh)
{
    switch (psm) {
    case PSMCT16: case PSMCT16S: case PSMZ16: case PSMZ16S: *bw = 16; *bh = 8; break;
    case PSMT8: *bw = 16; *bh = 16; break;
    case PSMT4: *bw = 32; *bh = 16; break;
    default: *bw = 8; *bh = 8; break;
    }
}

static uint32_t hd_blk_of(uint32_t bp, uint32_t bw, uint32_t psm, int x, int y)
{
    x &= 2047;
    y &= 2047;
    switch (psm) {
    case PSMCT16: return addr16(bp, bw, x, y, blk16) >> 7;
    case PSMCT16S: return addr16(bp, bw, x, y, blk16s) >> 7;
    case PSMZ16: return addr16(bp, bw, x, y, blkz16) >> 7;
    case PSMZ16S: return addr16(bp, bw, x, y, blkz16s) >> 7;
    case PSMT8: return addr8(bp, bw, x, y) >> 8;
    case PSMT4: return addr4(bp, bw, x, y) >> 9;
    case PSMZ32: case PSMZ24: return addr32(bp, bw, x, y, blkz32) >> 6;
    default: return addr32(bp, bw, x, y, blk32) >> 6;
    }
}

/* the blocks of a rectangle: set to v (v != 0), or checked (v == 0: returns
 * 1 if one is GPU-written or written after serial) */
static int hd_rect_blocks(uint32_t bp, uint32_t bw, uint32_t psm, int x0, int y0, int x1, int y1,
                          uint32_t v, uint32_t serial, uint32_t *b0, uint32_t *b1)
{
    int bx, by, x, y;
    uint32_t lo = ~0u, hi = 0;

    hd_blk_size(psm, &bx, &by);
    for (y = y0 & ~(by - 1); y < y1; y += by)
        for (x = x0 & ~(bx - 1); x < x1; x += bx) {
            uint32_t b = hd_blk_of(bp, bw, psm, x, y) % HD_NBLK;

            if (v)
                hd_blk[b] = v;
            else if ((hd_blk[b] & HD_GPU) || (hd_blk[b] & ~HD_GPU) > serial)
                return 1;
            if (b < lo) lo = b;
            if (b > hi) hi = b;
        }
    if (b0) { *b0 = lo; *b1 = hi; }
    return 0;
}

static void hd_clut_flush(void);

static void hd_log_add(uint32_t b0, uint32_t b1)
{
    unsigned int k = hd_nlog++ % HD_NLOG;

    hd_log[k].serial = hd_serial;
    hd_log[k].b0 = b0;
    hd_log[k].b1 = b1;
}

static void hd_write_rect(uint32_t bp, uint32_t bw, uint32_t psm, int x, int y, int w, int h, uint32_t gpu)
{
    uint32_t b0, b1;

    if (w <= 0 || h <= 0)
        return;
    hd_clut_flush();                /* queued CLUT loads read memory as it was */
    ++hd_serial;
    hd_up++;
    hd_rect_blocks(bp, bw, psm, x, y, x + w, y + h, hd_serial | gpu, 0, &b0, &b1);
    hd_log_add(b0, b1);
}

/* PSMT8 / PSMT4 uploads into the mirror a block row at a time (trx_write
 * goes pixel by pixel through write_raw). Same stores as trx_put. */
static void hd_row8(TrxState *t, const uint8_t *p, int n)
{
    int Y = (int)(t->sy + t->y) & 2047, X = (int)(t->sx + t->x), i = 0;
    uint32_t pw = t->bw >> 1 ? t->bw >> 1 : 1;
    const uint8_t *cr = col8[Y & 15];
    uint8_t *m = mem8();

    if (X + n > 2048) {
        for (; i < n; i++)
            m[addr8(t->bp, t->bw, (X + i) & 2047, Y)] = p[i];
        t->x += n;
        return;
    }
    for (; i < n && ((X + i) & 15); i++)
        m[addr8(t->bp, t->bw, X + i, Y)] = p[i];
    for (; i + 16 <= n; i += 16) {
        int x = X + i, k;
        uint32_t page = (uint32_t)(Y >> 6) * pw + (uint32_t)(x >> 7);
        uint8_t *b = m + (((t->bp + page * 32 + blk8[(Y >> 4) & 3][(x >> 4) & 7]) * 256) & (MEMMASK * 4 + 3));

        for (k = 0; k < 16; k++)
            b[cr[k]] = p[i + k];
    }
    for (; i < n; i++)
        m[addr8(t->bp, t->bw, X + i, Y)] = p[i];
    t->x += n;
}

static void hd_put4(uint8_t *m, uint32_t nib, uint32_t v)
{
    uint8_t *b = &m[nib >> 1];

    *b = (nib & 1) ? (uint8_t)((*b & 0x0F) | (v << 4)) : (uint8_t)((*b & 0xF0) | (v & 15));
}

/* n pixels, X even: two per source byte, low nibble first */
static void hd_row4(TrxState *t, const uint8_t *p, int n)
{
    int Y = (int)(t->sy + t->y) & 2047, X = (int)(t->sx + t->x), i = 0;
    uint32_t pw = t->bw >> 1 ? t->bw >> 1 : 1;
    const uint16_t *cr = col4[Y & 15];
    uint8_t *m = mem8();

#define PX(i) ((p[(i) >> 1] >> (((i) & 1) * 4)) & 15)
    if (X + n > 2048) {
        for (; i < n; i++)
            hd_put4(m, addr4(t->bp, t->bw, (X + i) & 2047, Y), PX(i));
        t->x += n;
        return;
    }
    for (; i < n && ((X + i) & 31); i++)
        hd_put4(m, addr4(t->bp, t->bw, X + i, Y), PX(i));
    for (; i + 32 <= n; i += 32) {
        int x = X + i, k;
        uint32_t page = (uint32_t)(Y >> 7) * pw + (uint32_t)(x >> 7);
        uint32_t base = ((t->bp + page * 32 + blk4[(Y >> 4) & 7][(x >> 5) & 3]) * 512) & (MEMMASK * 8 + 7);

        for (k = 0; k < 32; k++)
            hd_put4(m, base + cr[k], PX(i + k));
    }
    for (; i < n; i++)
        hd_put4(m, addr4(t->bp, t->bw, X + i, Y), PX(i));
#undef PX
    t->x += n;
}

static void hd_trx_write(TrxState *t, const uint8_t *p, uint32_t bytes)
{
    int ppb = t->psm == PSMT8 ? 1 : 2;

    if ((t->psm != PSMT8 && t->psm != PSMT4) || t->w == 0 || (t->psm == PSMT4 && ((t->w | t->x) & 1))) {
        trx_write(t, p, bytes);
        return;
    }
    while (bytes && t->y < (int)t->h) {
        int n = (int)t->w - t->x;

        if ((uint32_t)n > bytes * ppb)
            n = (int)(bytes * ppb);
        if (ppb == 1)
            hd_row8(t, p, n);
        else
            hd_row4(t, p, n);
        p += n / ppb;
        bytes -= (uint32_t)(n / ppb);
        if (t->x >= (int)t->w) {
            t->x = 0;
            t->y++;
        }
    }
}

/* ---- the mirror thread ----
 * The GIF thread puts each upload's bytes in a ring and goes on; the mirror
 * thread writes them (and local copies) into gs_mem in order. Whatever reads
 * gs_mem on the GIF thread calls hd_msync() first. Most never need to: a
 * texture whose blocks one upload wrote is known by that upload's bytes
 * (hd_sig), and results are cached by that. */
#define HD_RING (16u << 20)
#define HD_NMOP 4096
typedef struct {
    int kind;                       /* 1 upload, 2 local copy */
    TrxState t;
    uint32_t off, n;                /* bytes in the ring */
    uint64_t end;                   /* hd_rfree once done */
    uint64_t a, b, c;               /* local copy registers */
} HdMop;
static HdMop hd_mop[HD_NMOP];
static uint8_t *hd_ring;
static unsigned int hd_mw, hd_mr;   /* ops pushed / done */
static uint64_t hd_rw, hd_rfree;    /* ring bytes reserved / freed (monotonic) */
static pthread_t hd_mthread;
static pthread_mutex_t hd_mlock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t hd_mcond = PTHREAD_COND_INITIALIZER, hd_mdone = PTHREAD_COND_INITIALIZER;
static unsigned long hd_nsync;


static void *hd_mthread_main(void *arg)
{
    (void)arg;
    for (;;) {
        HdMop op;

        pthread_mutex_lock(&hd_mlock);
        while (hd_mr == hd_mw)
            pthread_cond_wait(&hd_mcond, &hd_mlock);
        op = hd_mop[hd_mr % HD_NMOP];
        pthread_mutex_unlock(&hd_mlock);
        if (op.kind == 1)
            hd_trx_write(&op.t, hd_ring + op.off, op.n);
        else
            local_copy(op.a, op.b, op.c);
        pthread_mutex_lock(&hd_mlock);
        hd_mr++;
        if (op.kind == 1)
            hd_rfree = op.end;
        pthread_cond_broadcast(&hd_mdone);
        pthread_mutex_unlock(&hd_mlock);
    }
    return NULL;
}

/* gs_mem holds every write pushed so far */
static void hd_msync(void)
{
    if (__atomic_load_n(&hd_mr, __ATOMIC_ACQUIRE) == hd_mw)
        return;
    hd_nsync++;
    pthread_mutex_lock(&hd_mlock);
    while (hd_mr != hd_mw)
        pthread_cond_wait(&hd_mdone, &hd_mlock);
    pthread_mutex_unlock(&hd_mlock);
}

static void hd_mpush(const HdMop *op)
{
    pthread_mutex_lock(&hd_mlock);
    while (hd_mw - hd_mr >= HD_NMOP)
        pthread_cond_wait(&hd_mdone, &hd_mlock);
    hd_mop[hd_mw % HD_NMOP] = *op;
    hd_mw++;
    pthread_cond_signal(&hd_mcond);
    pthread_mutex_unlock(&hd_mlock);
}

/* n contiguous ring bytes for an upload (waits for the thread to free them) */
static uint32_t hd_ring_reserve(uint32_t n)
{
    uint64_t pos = hd_rw % HD_RING;

    if (pos + n > HD_RING)
        hd_rw += HD_RING - pos;     /* keep it contiguous */
    pthread_mutex_lock(&hd_mlock);
    for (;;) {
        if (hd_mr == hd_mw)
            hd_rfree = hd_rw;       /* idle: nothing in the ring is still needed */
        if (hd_rw + n - hd_rfree <= HD_RING)
            break;
        pthread_cond_wait(&hd_mdone, &hd_mlock);
    }
    pthread_mutex_unlock(&hd_mlock);
    pos = hd_rw % HD_RING;
    return (uint32_t)pos;
}

/* recent uploads by serial: what wrote a block (hd_sig) */
#define HD_NUPL 4096
static struct { uint32_t serial; uint64_t hash; } hd_upl[HD_NUPL];

/* Uploads are collected and hashed; one identical to the last upload to the
 * same rectangle, over blocks nobody wrote since, changes nothing: no mirror
 * write, no invalidation. */
#define HD_TRXMAX (4u << 20)
#define HD_NSEEN 1024
static uint32_t hd_tgot, hd_texp, hd_toff;
static XXH3_state_t hd_tst;
static struct { uint32_t bp, bw, psm, sx, sy, w, h, serial; uint64_t hash; } hd_seen[HD_NSEEN];

static void hd_trx_finish(void)
{
    TrxState *t = &hd_trx;
    uint64_t h;
    uint32_t k;
    HdMop op;

    if (hd_trx_on != 1)
        return;
    hd_trx_on = 0;
    h = XXH3_64bits_digest(&hd_tst) ^ (hd_tgot == hd_texp ? 0 : 0x9E3779B97F4A7C15ull * (hd_tgot + 1));
    k = hd_mix((uint64_t)t->bp << 32 | t->bw << 16 | t->psm, (uint64_t)t->sx << 32 | t->sy << 16, t->w << 12 ^ t->h) % HD_NSEEN;
    if (hd_tgot == hd_texp && hd_seen[k].hash == h && hd_seen[k].bp == t->bp && hd_seen[k].bw == t->bw &&
        hd_seen[k].psm == t->psm && hd_seen[k].sx == t->sx && hd_seen[k].sy == t->sy && hd_seen[k].w == t->w &&
        hd_seen[k].h == t->h &&
        !hd_rect_blocks(t->bp, t->bw, t->psm, (int)t->sx, (int)t->sy, (int)(t->sx + t->w), (int)(t->sy + t->h), 0,
                        hd_seen[k].serial, NULL, NULL)) {
        hd_stat[9]++;
        return;                     /* the same data again (its ring bytes are not kept) */
    }
    hd_stat[8]++;
    hd_write_rect(t->bp, t->bw, t->psm, (int)t->sx, (int)t->sy, (int)t->w, (int)t->h, 0);
    hd_upl[hd_serial % HD_NUPL].serial = hd_serial;
    hd_upl[hd_serial % HD_NUPL].hash = h ^ ((uint64_t)t->bp << 40 | (uint64_t)t->bw << 32 | t->psm << 24) ^
                                       ((uint64_t)t->sx << 48 | (uint64_t)t->sy << 32 | t->w << 16 | t->h);
    memset(&op, 0, sizeof(op));
    op.kind = 1;
    op.t = *t;
    op.off = hd_toff;
    op.n = hd_tgot;
    hd_rw += hd_tgot;
    op.end = hd_rw;
    hd_mpush(&op);
    hd_seen[k].bp = t->bp; hd_seen[k].bw = t->bw; hd_seen[k].psm = t->psm;
    hd_seen[k].sx = t->sx; hd_seen[k].sy = t->sy; hd_seen[k].w = t->w; hd_seen[k].h = t->h;
    hd_seen[k].serial = hd_serial;
    hd_seen[k].hash = hd_tgot == hd_texp ? h : 0;
}

static void hdtex_trx_begin(const TrxState *st)
{
    if (!HD_ACTIVE)
        return;
    hd_trx_finish();                /* an unfinished one before it: what arrived */
    if (hd_trx_on == 2)
        hd_trx_on = 0;
    hd_trx = *st;
    hd_trx.x = hd_trx.y = hd_trx.npend = 0;
    hd_texp = (uint32_t)(((uint64_t)st->w * st->h * psm_bits_trx(st->psm) + 7) / 8);
    hd_tgot = 0;
    if (!hd_texp)
        return;
    if (hd_texp > HD_TRXMAX) {      /* bigger than local memory: written here as it comes */
        hd_msync();
        hd_stat[8]++;
        hd_write_rect(st->bp, st->bw, st->psm, (int)st->sx, (int)st->sy, (int)st->w, (int)st->h, 0);
        hd_trx_on = 2;
    } else {
        hd_toff = hd_ring_reserve(hd_texp);
        XXH3_64bits_reset(&hd_tst);
        hd_trx_on = 1;              /* every format: paletted textures are often uploaded as PSMCT32 */
    }
    {
        unsigned int k = hd_ntr++ % HD_NTR;

        hd_tr[k].bp = st->bp; hd_tr[k].bw = st->bw; hd_tr[k].psm = st->psm;
        hd_tr[k].x1 = st->sx + st->w; hd_tr[k].y1 = st->sy + st->h;
    }
}

static void hdtex_trx_data(const uint8_t *p, uint32_t bytes)
{
    uint32_t n;

    if (!HD_ACTIVE || !hd_trx_on)
        return;
    if (hd_trx_on == 2) {
        hd_trx_write(&hd_trx, p, bytes);
        if (hd_trx.y >= (int)hd_trx.h)
            hd_trx_on = 0;
        return;
    }
    n = hd_texp - hd_tgot;
    if (n > bytes)
        n = bytes;
    memcpy(hd_ring + hd_toff + hd_tgot, p, n);
    XXH3_64bits_update(&hd_tst, p, n);
    hd_tgot += n;
    if (hd_tgot >= hd_texp)
        hd_trx_finish();
}

static void hdtex_copy(uint64_t bitbltbuf, uint64_t trxpos, uint64_t trxreg)
{
    int w = (int)BITS(trxreg, 0, 12), h = (int)BITS(trxreg, 32, 12), gpu;

    if (!HD_ACTIVE || !w || !h)
        return;
    if (hd_trx_on == 1)
        hd_trx_finish();
    hd_clut_flush();
    /* source blocks GPU-written: so is the copy; else the mirror follows */
    gpu = hd_rect_blocks(BITS(bitbltbuf, 0, 14), BITS(bitbltbuf, 16, 6), BITS(bitbltbuf, 24, 6),
                         (int)BITS(trxpos, 0, 11), (int)BITS(trxpos, 16, 11),
                         (int)BITS(trxpos, 0, 11) + w, (int)BITS(trxpos, 16, 11) + h, 0, HD_GPU - 1, NULL, NULL);
    if (!gpu) {
        HdMop op;

        memset(&op, 0, sizeof(op));
        op.kind = 2;
        op.a = bitbltbuf;
        op.b = trxpos;
        op.c = trxreg;
        hd_mpush(&op);
    }
    hd_write_rect(BITS(bitbltbuf, 32, 14), BITS(bitbltbuf, 48, 6), BITS(bitbltbuf, 56, 6),
                  (int)BITS(trxpos, 32, 11), (int)BITS(trxpos, 48, 11), w, h, gpu ? HD_GPU : 0);
}

/* What one upload wrote over a rectangle: a hash of that upload (its bytes
 * and place) if every block of it was last written by the same upload, else
 * 0 (GPU-drawn, copied, several uploads, or forgotten). */
static uint64_t hd_sig(uint32_t bp, uint32_t bw, uint32_t psm, int x0, int y0, int x1, int y1)
{
    int bx, by, x, y;
    uint32_t s = 0;

    hd_blk_size(psm, &bx, &by);
    for (y = y0 & ~(by - 1); y < y1; y += by)
        for (x = x0 & ~(bx - 1); x < x1; x += bx) {
            uint32_t v = hd_blk[hd_blk_of(bp, bw, psm, x, y) % HD_NBLK];

            if ((v & HD_GPU) || !v || (s && v != s))
                return 0;
            s = v;
        }
    if (!s || hd_upl[s % HD_NUPL].serial != s)
        return 0;
    return hd_upl[s % HD_NUPL].hash;
}

/* a target is about to be drawn into */
static void hdtex_target(int i)
{
    uint32_t b, b0, b1;
    int changed = 0;

    if (!HD_ACTIVE || hd_tmark[i] == hd_up)
        return;
    hd_tmark[i] = hd_up;
    b0 = tg[i].p0 * 32;
    b1 = tg[i].p1 * 32 + 31;
    for (b = b0; b <= b1 && b < HD_NBLK; b++)
        if (!(hd_blk[b] & HD_GPU)) {
            hd_blk[b] = (hd_serial + 1) | HD_GPU;
            changed = 1;
        }
    if (changed) {
        hd_serial++;
        hd_log_add(b0, b1);
    }
}

/* The CLUT buffer as clut_load builds it, built only when a texture found
 * in the pack needs its palette: loads are queued (cld already decided by
 * gsgl_clut) and applied before local memory changes or a palette hash. A
 * PSMT8 load replaces the whole queue, a PSMT4 load the one with its CSA. */
static uint32_t hd_clut[512];
static int hd_clut16;
static unsigned int hd_clut_gen = 1;
static struct { uint64_t tex0, texclut; } hd_cq[40];
static int hd_ncq;

/* entry i of what a CLUT load writes (PSMT8: 256, PSMT4: 16) */
static uint32_t hd_load_entry(uint64_t tex0, uint64_t texclut, int i)
{
    uint32_t psm = BITS(tex0, 20, 6), cbp = BITS(tex0, 37, 14), cpsm = BITS(tex0, 51, 4);
    uint32_t rp = cpsm == PSMCT32 || cpsm == PSMCT24 ? PSMCT32 : cpsm;
    int x, y;

    if (BITS(tex0, 55, 1))
        return read_raw(cbp, BITS(texclut, 0, 6), rp, (int)(BITS(texclut, 6, 6) * 16 + i), (int)BITS(texclut, 12, 10));
    if (psm == PSMT8 || psm == PSMT8H) {
        int j = (i & 0xE7) | ((i & 0x08) << 1) | ((i & 0x10) >> 1);
        x = j & 15;
        y = j >> 4;
    } else {
        x = i & 7;
        y = i >> 3;
    }
    return read_raw(cbp, 1, rp, x, y);
}

static unsigned int hd_base_gen = 1;    /* bumped when hd_clut changes */

static void hd_clut_apply(uint64_t tex0, uint64_t texclut)
{
    uint32_t psm = BITS(tex0, 20, 6), csa = BITS(tex0, 56, 5);
    int i, n8 = psm == PSMT8 || psm == PSMT8H;

    for (i = 0; i < (n8 ? 256 : 16); i++) {
        if (n8)
            hd_clut[i] = hd_load_entry(tex0, texclut, i);
        else
            hd_clut[(csa * 16 + i) & 511] = hd_load_entry(tex0, texclut, i);
    }
    hd_base_gen++;
}

static void hd_msync(void);

static void hd_clut_flush(void)
{
    int k;

    if (hd_ncq)
        hd_msync();
    for (k = 0; k < hd_ncq; k++)
        hd_clut_apply(hd_cq[k].tex0, hd_cq[k].texclut);
    hd_ncq = 0;
}

static void hdtex_clut(uint64_t tex0, uint64_t texclut)
{
    uint32_t psm = BITS(tex0, 20, 6), cpsm = BITS(tex0, 51, 4), k;
    int n8 = psm == PSMT8 || psm == PSMT8H;

    if (!HD_ACTIVE)
        return;
    if (hd_trx_on == 1)
        hd_trx_finish();
    if (hd_ncq == 1 && n8 && hd_cq[0].tex0 == tex0 && hd_cq[0].texclut == texclut && hd_clut16 == (cpsm != PSMCT32 && cpsm != PSMCT24))
        return;                     /* the same load again: the same buffer */
    hd_clut_gen++;
    hd_clut16 = cpsm != PSMCT32 && cpsm != PSMCT24;
    if (n8)
        hd_ncq = 0;
    else
        for (k = 0; k < (uint32_t)hd_ncq; k++)
            if (!(BITS(hd_cq[k].tex0, 20, 6) == PSMT8 || BITS(hd_cq[k].tex0, 20, 6) == PSMT8H) &&
                BITS(hd_cq[k].tex0, 56, 5) == BITS(tex0, 56, 5)) {
                memmove(&hd_cq[k], &hd_cq[k + 1], sizeof(hd_cq[0]) * (hd_ncq - k - 1));
                hd_ncq--;
                break;
            }
    if (hd_ncq == (int)(sizeof(hd_cq) / sizeof(hd_cq[0])))
        hd_clut_flush();
    hd_cq[hd_ncq].tex0 = tex0;
    hd_cq[hd_ncq].texclut = texclut;
    hd_ncq++;
}

/* PCSX2's GSClut::Read32 output, hashed. The entries come from the newest
 * queued load that wrote them (no rebuild of the buffer), else the buffer. */
static uint32_t *hd_pal_out;        /* hd_clut_hash also copies the palette here (hd_dump) */
static uint64_t hd_clut_hash(const DrawState *st)
{
    static struct { uint64_t tex0, texclut, valid; uint32_t key; uint64_t hash; } memo[64];
    uint32_t pal[256], key, i, n8 = st->tpsm == PSMT8, n = n8 ? 256 : 16, csa = st->csa;
    uint64_t valid;
    uint64_t stex0 = 0, stexclut = 0;
    int k, src = -1;

    if (n8) {
        if (hd_ncq == 1 && (BITS(hd_cq[0].tex0, 20, 6) == PSMT8 || BITS(hd_cq[0].tex0, 20, 6) == PSMT8H) && (hd_clut16 || (csa & 15) == 0))
            src = 0;
        else
            hd_clut_flush();
    } else
        for (k = hd_ncq - 1; k >= 0; k--) {
            uint32_t lp = BITS(hd_cq[k].tex0, 20, 6);

            if ((lp == PSMT8 || lp == PSMT8H) ? csa < 16 : BITS(hd_cq[k].tex0, 56, 5) == csa) {
                src = k;
                break;
            }
        }
    key = csa | n8 << 5 | (hd_clut16 ? st->ta0 << 6 | st->ta1 << 14 | st->aem << 22 : 0) | (uint32_t)(src >= 0) << 23;
    if (src >= 0) {
        uint32_t cbp = BITS(hd_cq[src].tex0, 37, 14), cpsm = BITS(hd_cq[src].tex0, 51, 4), lp = BITS(hd_cq[src].tex0, 20, 6);
        uint32_t rp = cpsm == PSMCT32 || cpsm == PSMCT24 ? PSMCT32 : cpsm;
        int l8 = lp == PSMT8 || lp == PSMT8H;

        stex0 = hd_cq[src].tex0;
        stexclut = hd_cq[src].texclut;
        /* the load reads memory as it is now: known by the upload that wrote it, else by hd_up */
        if (BITS(stex0, 55, 1))
            valid = hd_sig(cbp, BITS(stexclut, 0, 6), rp, (int)(BITS(stexclut, 6, 6) * 16), (int)BITS(stexclut, 12, 10),
                           (int)(BITS(stexclut, 6, 6) * 16) + (l8 ? 256 : 16), (int)BITS(stexclut, 12, 10) + 1);
        else
            valid = hd_sig(cbp, 1, rp, 0, 0, l8 ? 16 : 8, l8 ? 16 : 2);
        if (!valid)
            valid = 1ull << 63 | hd_up;
    } else
        valid = 1ull << 62 | hd_base_gen;
    k = (int)(hd_mix(stex0, stexclut, key) & 63);
    if (memo[k].tex0 == stex0 && memo[k].texclut == stexclut && memo[k].key == key && memo[k].valid == valid &&
        !hd_pal_out)
        return memo[k].hash;
    hd_msync();
    for (i = 0; i < n; i++) {
        uint32_t c, e;

        if (n8)
            e = !hd_clut16 ? ((i & ~15u) + (csa & 15) * 16 > 240 ? 240 : (i & ~15u) + (csa & 15) * 16) + (i & 15)
                           : (csa * 16 + i) & 511;
        else
            e = !hd_clut16 ? ((csa & 15) * 16 + i) & 511 : (csa * 16 + i) & 511;
        if (src < 0)
            c = hd_clut[e];
        else if (BITS(stex0, 20, 6) == PSMT8 || BITS(stex0, 20, 6) == PSMT8H)
            c = e < 256 ? hd_load_entry(stex0, stexclut, (int)e) : hd_clut[e];
        else
            c = hd_load_entry(stex0, stexclut, (int)(i));
        if (hd_clut16) {
            c &= 0xFFFF;
            c = (c & 0x1F) << 3 | (c & 0x3E0) << 6 | (c & 0x7C00) << 9 |
                ((c & 0x8000) ? st->ta1 : (st->aem && c == 0) ? 0 : st->ta0) << 24;
        }
        pal[i] = c;
    }
    memo[k].tex0 = stex0;
    memo[k].texclut = stexclut;
    memo[k].key = key;
    memo[k].valid = valid;
    memo[k].hash = XXH3_64bits(pal, n * 4);
    if (hd_pal_out)
        memcpy(hd_pal_out, pal, n * 4);
    return memo[k].hash;
}

/* ---- hashing (HashTextureLevel) ---- */

typedef struct { int hasx, hasy, x0, x1, y0, y1; } HdRegion;

/* SourceRegion::Create */
/* The wrap modes and region: for 32-bit textures from the game's CLAMP
 * register (widescreen narrows the DrawState's to each squeezed sprite's
 * texels, ws_squeeze_prim: two words of the title menu's texture would share
 * a cache entry, and widescreen would hash other regions than 4:3). Paletted
 * ones keep the DrawState's: with it, widescreen matches fewer textures of
 * the SLUS-20469 pack than 4:3 does, and the ones it then skips (the camp
 * menu's portrait and digits) come out discoloured in 4:3. */
typedef struct { int wms, wmt, minu, maxu, minv, maxv; } HdClamp;
static int hd_game_region;          /* hd_clamp: the CLAMP register for every format (hd_game_try, hd_dump) */
static HdClamp hd_clamp(const DrawState *st)
{
    uint64_t c = st->cx.clamp;
    HdClamp r = { (int)BITS(c, 0, 2), (int)BITS(c, 2, 2), (int)BITS(c, 4, 10), (int)BITS(c, 14, 10),
                  (int)BITS(c, 24, 10), (int)BITS(c, 34, 10) };

    if (st->tpsm != PSMCT32 && !hd_game_region) {
        r.wms = st->wms; r.wmt = st->wmt;
        r.minu = st->minu; r.maxu = st->maxu; r.minv = st->minv; r.maxv = st->maxv;
    }
    return r;
}

static HdRegion hd_region(const DrawState *dst, int TW, int TH)
{
    HdRegion r = { 0, 0, 0, 0, 0, 0 };
    uint32_t tw = 1u << TW, th = 1u << TH;
    HdClamp cl = hd_clamp(dst), *st = &cl;

    if (st->wms == 2 && st->maxu >= st->minu) {
        uint32_t rw = (uint32_t)(st->maxu - st->minu + 1);
        if (rw < tw || (uint32_t)st->maxu >= tw) { r.hasx = 1; r.x0 = st->minu; r.x1 = st->maxu + 1; }
    } else if (st->wms == 3 && st->minu != 0) {
        uint32_t rw = (uint32_t)((st->minu | st->maxu) - st->maxu) + 1;
        if (rw < tw || (st->maxu != 0 && rw <= tw)) { r.hasx = 1; r.x0 = st->maxu; r.x1 = (st->minu | st->maxu) + 1; }
    }
    if (st->wmt == 2 && st->maxv >= st->minv) {
        uint32_t rh = (uint32_t)(st->maxv - st->minv + 1);
        if (rh < th || (uint32_t)st->maxv >= th) { r.hasy = 1; r.y0 = st->minv; r.y1 = st->maxv + 1; }
    } else if (st->wmt == 3 && st->minv != 0) {
        uint32_t rh = (uint32_t)((st->minv | st->maxv) - st->maxv) + 1;
        if (rh < th || (st->maxv != 0 && rh <= th)) { r.hasy = 1; r.y0 = st->maxv; r.y1 = (st->minv | st->maxv) + 1; }
    }
    return r;
}

static uint64_t hd_hash_level(uint32_t tbp, uint32_t tbw, uint32_t psm, int TW, int TH, const HdRegion *rg)
{
    int tw = rg->hasx ? rg->x1 - rg->x0 : 1 << TW, th = rg->hasy ? rg->y1 - rg->y0 : 1 << TH;
    int L = rg->hasx ? rg->x0 : 0, T = rg->hasy ? rg->y0 : 0;
    int bsx, bsy, ct32 = psm == PSMCT32;
    int maxx = rg->hasx ? rg->x1 : 0, miny = rg->hasy ? rg->y0 : 0;
    XXH3_state_t s;

    hd_blk_size(psm, &bsx, &bsy);
    XXH3_64bits_reset(&s);
    if (tw <= 0 || th <= 0)
        return XXH3_64bits_digest(&s);
    if (tw < bsx || th < bsy || maxx > 0 || miny > 0) {
        /* texels row by row: one byte each (palette indices), 4 for PSMCT32 */
        uint8_t row[2048 * 4];
        int x, y;

        if (tw > 2048)
            tw = 2048;
        for (y = T; y < T + th; y++) {
            for (x = 0; x < tw; x++) {
                uint32_t v = read_raw(tbp, tbw, psm, (L + x) & 2047, y & 2047);

                if (ct32)
                    memcpy(row + x * 4, &v, 4);
                else
                    row[x] = (uint8_t)v;
            }
            XXH3_64bits_update(&s, row, (size_t)tw * (ct32 ? 4 : 1));
        }
    } else {
        /* the blocks covering the rectangle, as stored */
        int R = rg->hasx ? rg->x1 : tw, B = rg->hasy ? rg->y1 : th, x, y;
        int bl = L & ~(bsx - 1), bt = T & ~(bsy - 1), br = (R + bsx - 1) & ~(bsx - 1), bb = (B + bsy - 1) & ~(bsy - 1);

        for (y = bt; y < bb; y += bsy)
            for (x = bl; x < br; x += bsx) {
                uint32_t blk = hd_blk_of(tbp, tbw, psm, x, y) % HD_NBLK;
                XXH3_64bits_update(&s, mem8() + (size_t)blk * 256, 256);
            }
    }
    return XXH3_64bits_digest(&s);
}

/* ---- replacement textures ---- */

typedef struct {
    int name;                       /* hd_names index */
    int state;                      /* 0 free, 1 queued, 2 loaded (data), 3 resident, 4 failed */
    GLuint tex;
    uint64_t handle;
    int w, h;
    size_t bytes;
    unsigned int used;              /* frame last drawn */
    /* loaded by the thread */
    uint8_t *data;
    GLenum fmt;                     /* compressed format, or GL_RGBA8 */
    int levels, block;              /* mip levels, bytes per 4x4 block (0: RGBA8) */
} HdSlot;

#define HD_MAXSLOT 8192
static HdSlot hd_slot[HD_MAXSLOT];
static int32_t *hd_slot_of;         /* per name: slot + 1 */
static int hd_nslot_used;
static size_t hd_vram, hd_budget;
static unsigned int hd_frame = 1, hd_gen = 1;
static pthread_t hd_thread;
static pthread_mutex_t hd_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t hd_cond = PTHREAD_COND_INITIALIZER;
static int hd_queue[HD_MAXSLOT];
static unsigned int hd_qr, hd_qw;   /* slots queued for the thread */
static volatile int hd_nloaded;     /* slots in state 2 */

/* DDS: the base level and its mips, kept compressed (BC1/2/3/4/5/7) or as RGBA8 */
static int hd_dds_load(HdSlot *sl, const char *path)
{
    FILE *f = fopen(path, "rb");
    uint8_t hdr[148];
    uint32_t w, h, mips, pflags, fourcc, bpp, rm, gm, bm, am, dxgi = 0;
    long size, off = 128;
    uint8_t *buf;
    int block = 0, l;
    GLenum fmt = 0;
    size_t need = 0;

    if (!f)
        return 0;
    fseek(f, 0, SEEK_END);
    size = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (size < 128 || fread(hdr, 1, size >= 148 ? 148 : 128, f) < 128 || memcmp(hdr, "DDS ", 4)) {
        fclose(f);
        return 0;
    }
#define U32(o) ((uint32_t)hdr[o] | (uint32_t)hdr[(o) + 1] << 8 | (uint32_t)hdr[(o) + 2] << 16 | (uint32_t)hdr[(o) + 3] << 24)
    h = U32(12); w = U32(16); mips = U32(28); pflags = U32(80); fourcc = U32(84);
    bpp = U32(88); rm = U32(92); gm = U32(96); bm = U32(100); am = U32(104);
    if (fourcc == 0x30315844u /* DX10 */ && size >= 148) {
        dxgi = U32(128);
        off = 148;
    }
#undef U32
    if (!mips)
        mips = 1;
    if ((pflags & 4) && !dxgi) {
        switch (fourcc) {
        case 0x31545844u: fmt = GL_COMPRESSED_RGBA_S3TC_DXT1_EXT; block = 8; break;   /* DXT1 */
        case 0x32545844u: case 0x33545844u: fmt = GL_COMPRESSED_RGBA_S3TC_DXT3_EXT; block = 16; break;
        case 0x34545844u: case 0x35545844u: fmt = GL_COMPRESSED_RGBA_S3TC_DXT5_EXT; block = 16; break;
        case 0x31495441u: case 0x55344342u: fmt = GL_COMPRESSED_RED_RGTC1; block = 8; break;  /* ATI1 BC4U */
        case 0x32495441u: case 0x55354342u: fmt = GL_COMPRESSED_RG_RGTC2; block = 16; break; /* ATI2 BC5U */
        }
    } else if (dxgi) {
        switch (dxgi) {
        case 70: case 71: case 72: fmt = GL_COMPRESSED_RGBA_S3TC_DXT1_EXT; block = 8; break;
        case 73: case 74: case 75: fmt = GL_COMPRESSED_RGBA_S3TC_DXT3_EXT; block = 16; break;
        case 76: case 77: case 78: fmt = GL_COMPRESSED_RGBA_S3TC_DXT5_EXT; block = 16; break;
        case 79: case 80: fmt = GL_COMPRESSED_RED_RGTC1; block = 8; break;
        case 82: case 83: fmt = GL_COMPRESSED_RG_RGTC2; block = 16; break;
        case 97: case 98: case 99: fmt = GL_COMPRESSED_RGBA_BPTC_UNORM; block = 16; break;
        case 27: case 28: case 29: fmt = GL_RGBA8; rm = 0xFF; gm = 0xFF00; bm = 0xFF0000; am = 0xFF000000u; bpp = 32; break;
        case 87: case 90: case 91: fmt = GL_RGBA8; rm = 0xFF0000; gm = 0xFF00; bm = 0xFF; am = 0xFF000000u; bpp = 32; break;
        case 88: fmt = GL_RGBA8; rm = 0xFF0000; gm = 0xFF00; bm = 0xFF; am = 0; bpp = 32; break;
        }
    } else if ((pflags & 0x40) && (bpp == 32 || bpp == 24)) {
        fmt = GL_RGBA8;             /* RGB(A) with masks */
        if (!(pflags & 1))
            am = 0;
    }
    if (!fmt || !w || !h || w > 16384 || h > 16384) {
        fclose(f);
        return -1;
    }
    for (l = 0; l < (int)mips; l++) {
        uint32_t lw = w >> l ? w >> l : 1, lh = h >> l ? h >> l : 1;
        need += block ? (size_t)((lw + 3) / 4) * ((lh + 3) / 4) * block : (size_t)lw * lh * (bpp / 8);
        if (need > (size_t)(size - off)) {
            need -= block ? (size_t)((lw + 3) / 4) * ((lh + 3) / 4) * block : (size_t)lw * lh * (bpp / 8);
            break;
        }
    }
    if (l == 0) {
        fclose(f);
        return -1;
    }
    mips = (uint32_t)l;
    buf = malloc(block ? need : need / (bpp / 8) * 4 + 16);
    fseek(f, off, SEEK_SET);
    if (!buf || fread(buf, 1, need, f) != need) {
        free(buf);
        fclose(f);
        return -1;
    }
    fclose(f);
    if (!block) {                   /* to RGBA8, in place from the end (24-bit grows) */
        size_t n = need / (bpp / 8), i;
        int sr = __builtin_ctz(rm ? rm : 1), sg = __builtin_ctz(gm ? gm : 1), sb = __builtin_ctz(bm ? bm : 1), sa = __builtin_ctz(am ? am : 1);

        for (i = n; i-- > 0;) {
            uint32_t v = 0;
            memcpy(&v, buf + i * (bpp / 8), bpp / 8);
            buf[i * 4 + 0] = (uint8_t)((v & rm) >> sr);
            buf[i * 4 + 1] = (uint8_t)((v & gm) >> sg);
            buf[i * 4 + 2] = (uint8_t)((v & bm) >> sb);
            buf[i * 4 + 3] = am ? (uint8_t)((v & am) >> sa) : 0x80;
        }
        need = n * 4;
    }
    sl->data = buf;
    sl->fmt = fmt;
    sl->block = block;
    sl->levels = (int)mips;
    sl->w = (int)w;
    sl->h = (int)h;
    sl->bytes = need;
    return 1;
}

static void *hd_thread_main(void *arg)
{
    (void)arg;
    for (;;) {
        int s, r, name;
        HdSlot tmp;

        pthread_mutex_lock(&hd_lock);
        while (hd_qr == hd_qw)
            pthread_cond_wait(&hd_cond, &hd_lock);
        s = hd_queue[hd_qr++ % HD_MAXSLOT];
        name = hd_slot[s].name;
        pthread_mutex_unlock(&hd_lock);
        memset(&tmp, 0, sizeof(tmp));
        r = hd_dds_load(&tmp, hd_paths + hd_names[name].path);
        pthread_mutex_lock(&hd_lock);
        if (r > 0) {
            hd_slot[s].data = tmp.data;
            hd_slot[s].fmt = tmp.fmt;
            hd_slot[s].block = tmp.block;
            hd_slot[s].levels = tmp.levels;
            hd_slot[s].w = tmp.w;
            hd_slot[s].h = tmp.h;
            hd_slot[s].bytes = tmp.bytes;
            hd_slot[s].state = 2;
        } else {
            hd_slot[s].state = 4;
            pc_log("hdtex: cannot load %s", hd_paths + hd_names[hd_slot[s].name].path);
        }
        hd_nloaded++;
        pthread_mutex_unlock(&hd_lock);
    }
    return NULL;
}

static void hd_request(int name)
{
    int s;

    if (hd_slot_of[name])
        return;
    if (hd_nslot_used >= HD_MAXSLOT)
        return;
    for (s = 0; s < HD_MAXSLOT && hd_slot[s].state != 0; s++)
        ;
    if (s == HD_MAXSLOT)
        return;
    pthread_mutex_lock(&hd_lock);
    memset(&hd_slot[s], 0, sizeof(hd_slot[s]));
    hd_slot[s].name = name;
    hd_slot[s].state = 1;
    hd_queue[hd_qw++ % HD_MAXSLOT] = s;
    pthread_cond_signal(&hd_cond);
    pthread_mutex_unlock(&hd_lock);
    hd_slot_of[name] = s + 1;
    hd_nslot_used++;
}

static void hd_slot_free(int s)
{
    HdSlot *sl = &hd_slot[s];

    if (sl->state == 3) {
        hd_glMakeNonResident(sl->handle);
        GL(glDeleteTextures)(1, &sl->tex);
        hd_vram -= sl->bytes;
    }
    free(sl->data);
    hd_slot_of[sl->name] = 0;
    memset(sl, 0, sizeof(*sl));
    hd_nslot_used--;
}

/* Debugging: XENO_PC_TEXTURE_SHOT=<dir> writes the shown buffer at the GL
 * scale (the target texture) every XENO_PC_TEXTURE_SHOT_EVERY frames (300). */
static void hd_shot(uint32_t bp, uint32_t bw, uint32_t psm, int x0, int y0, int w, int h)
{
    typedef void (APIENTRY *PFN_getteximage)(GLenum, GLint, GLenum, GLenum, void *);
    static PFN_getteximage gti;
    static const char *dir;
    static int every = -1;
    int i, x, y, S = gl_scale;
    uint8_t *buf;
    char fn[4200];
    FILE *f;

    if (every < 0) {
        dir = getenv("XENO_PC_TEXTURE_SHOT");
        every = getenv("XENO_PC_TEXTURE_SHOT_EVERY") ? atoi(getenv("XENO_PC_TEXTURE_SHOT_EVERY")) : 300;
        if (every <= 0)
            every = 300;
        gti = (PFN_getteximage)SDL_GL_GetProcAddress("glGetTexImage");
    }
    if (!dir || !gti || hd_frame % (unsigned)every)
        return;
    for (i = 0; i < GL_MAXT; i++)
        if (tg[i].used && !tg[i].depth && tg[i].bp == bp && tg[i].bw == bw && tg[i].psm == psm)
            break;
    if (i == GL_MAXT || x0 + w > tg[i].w || y0 + h > tg[i].h)
        return;
    gl_submit();
    buf = malloc((size_t)tg[i].w * S * tg[i].h * S * 4);
    if (!buf)
        return;
    GL(glBindTexture)(GL_TEXTURE_2D, tg[i].tex);
    gti(GL_TEXTURE_2D, 0, GL_RGBA, GL_UNSIGNED_BYTE, buf);
    GL(glBindTexture)(GL_TEXTURE_2D, 0);
    snprintf(fn, sizeof(fn), "%s/hd_%06u.ppm", dir, hd_frame);
    if ((f = fopen(fn, "wb")) != NULL) {
        fprintf(f, "P6\n%d %d\n255\n", w * S, h * S);
        for (y = y0 * S; y < (y0 + h) * S; y++)
            for (x = x0 * S; x < (x0 + w) * S; x++)
                fwrite(buf + ((size_t)y * tg[i].w * S + x) * 4, 1, 3, f);
        fclose(f);
    }
    free(buf);
}

/* GIF thread, once per frame (the shown buffer's readout): upload what the
 * thread loaded, evict above the budget */
static void hdtex_frame(uint32_t bp, uint32_t bw, uint32_t psm, int x0, int y0, int w, int h)
{
    size_t up = 0;
    int s;

    hd_frame++;
    hd_shot(bp, bw, psm, x0, y0, w, h);     /* (without a pack too: A/B pictures) */
    if (!hd_on)
        return;
    if (__atomic_load_n(&hd_nloaded, __ATOMIC_ACQUIRE)) {
        GL(glActiveTexture)(GL_TEXTURE0);
        for (s = 0; s < HD_MAXSLOT && up < (48u << 20); s++) {
            HdSlot *sl = &hd_slot[s];
            int l, lw, lh;
            const uint8_t *p;

            if (__atomic_load_n(&sl->state, __ATOMIC_ACQUIRE) != 2)
                continue;
            pthread_mutex_lock(&hd_lock);
            hd_nloaded--;
            pthread_mutex_unlock(&hd_lock);
            GL(glGenTextures)(1, &sl->tex);
            GL(glBindTexture)(GL_TEXTURE_2D, sl->tex);
            GL(glTexParameteri)(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, sl->levels - 1);
            for (l = 0, p = sl->data; l < sl->levels; l++) {
                size_t n;

                lw = sl->w >> l ? sl->w >> l : 1;
                lh = sl->h >> l ? sl->h >> l : 1;
                n = sl->block ? (size_t)((lw + 3) / 4) * ((lh + 3) / 4) * sl->block : (size_t)lw * lh * 4;
                if (sl->block)
                    hd_glCompressedTexImage2D(GL_TEXTURE_2D, l, sl->fmt, lw, lh, 0, (GLsizei)n, p);
                else
                    hd_glTexImage2D(GL_TEXTURE_2D, l, GL_RGBA8, lw, lh, 0, GL_RGBA, GL_UNSIGNED_BYTE, p);
                p += n;
            }
            GL(glTexParameteri)(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, sl->levels > 1 ? GL_LINEAR_MIPMAP_LINEAR : GL_LINEAR);
            GL(glTexParameteri)(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            GL(glTexParameteri)(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            GL(glTexParameteri)(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            GL(glBindTexture)(GL_TEXTURE_2D, 0);
            sl->handle = hd_glGetTextureHandle(sl->tex);
            if (!sl->handle) {
                GL(glDeleteTextures)(1, &sl->tex);
                free(sl->data);
                sl->data = NULL;
                sl->state = 4;
                continue;
            }
            hd_glMakeResident(sl->handle);
            free(sl->data);
            sl->data = NULL;
            up += sl->bytes;
            hd_vram += sl->bytes;
            sl->used = hd_frame;
            sl->state = 3;
            hd_stat[3]++;
        }
        if (up)
            hd_gen++;
    }
    if (hd_vram > hd_budget) {      /* least recently drawn first, never this frame's or the last */
        gl_submit();
        while (hd_vram > hd_budget * 7 / 8) {
            int best = -1;
            unsigned int bu = hd_frame - 1;

            for (s = 0; s < HD_MAXSLOT; s++)
                if (hd_slot[s].state == 3 && hd_slot[s].used < bu) {
                    bu = hd_slot[s].used;
                    best = s;
                }
            if (best < 0)
                break;
            hd_slot_free(best);
            hd_stat[4]++;
            hd_gen++;
        }
    }
    if (getenv("XENO_PC_TEXTURE_STATS") && (hd_frame % 300) == 0)
        pc_log("hdtex: lookups %lu hashes %lu hits %lu loads %lu evictions %lu (not uploaded %lu, no such size %lu), uploads mirrored %lu, unchanged %lu, known by upload %lu, mirror waits %lu, %u MB resident",
               hd_stat[0], hd_stat[1], hd_stat[2], hd_stat[3], hd_stat[4], hd_stat[6], hd_stat[7], hd_stat[8], hd_stat[9], hd_stat[10], hd_nsync, (unsigned)(hd_vram >> 20));
}

/* ---- lookup ---- */

/* Per texture (base, width, PSM TW TH, CLAMP): its hash and region, valid
 * while none of its blocks is written. The palette is hashed only for
 * textures whose hash is in the pack. */
typedef struct {
    uint32_t tbp, tbw, tex0bits;
    uint64_t clamp;
    uint32_t serial;                /* hd_serial when hashed or last checked */
    int hx0, hy0, hx1, hy1;         /* texels looked at */
    uint32_t b0, b1;                /* their block span */
    int inpack;                     /* th is a texture hash of the pack */
    uint64_t th;
    uint32_t rw, rh;                /* the region in the name (0: none) */
    int x0, y0, w, h;               /* the texels the replacement covers */
    uint64_t ch;                    /* last palette hash looked up, and its result */
    int name;                       /* -1: none */
    int used;
    unsigned int checked;           /* hd_frame of the last check */
    uint64_t raw;                   /* fingerprint of its blocks as stored (hd_raw_hash) */
} HdCache;

#define HD_CACHE 16384
static HdCache hd_cache[HD_CACHE];
/* results by the upload that wrote the texture (hd_sig) */
#define HD_SCACHE 8192
static struct { uint64_t sig; HdCache e; } hd_scache[HD_SCACHE];
static uint64_t *hd_ths;            /* texture hashes of the pack (0: empty) */
static uint32_t hd_ths_mask;

static int hd_th_known(uint64_t th)
{
    uint32_t i = hd_mix(th, 1, 2) & hd_ths_mask;

    while (hd_ths[i]) {
        if (hd_ths[i] == th)
            return 1;
        i = (i + 1) & hd_ths_mask;
    }
    return 0;
}

/* The blocks of the entry's texels as stored, hashed: games rewrite the same
 * data every frame, and this is far cheaper than hd_hash_level. */
static uint64_t hd_raw_hash(const HdCache *e)
{
    int bx, by, x, y;
    uint32_t psm = e->tex0bits & 63;
    XXH3_state_t st;

    XXH3_64bits_reset(&st);
    hd_blk_size(psm, &bx, &by);
    for (y = e->hy0 & ~(by - 1); y < e->hy1; y += by)
        for (x = e->hx0 & ~(bx - 1); x < e->hx1; x += bx)
            XXH3_64bits_update(&st, mem8() + (size_t)(hd_blk_of(e->tbp, e->tbw, psm, x, y) % HD_NBLK) * 256, 256);
    return XXH3_64bits_digest(&st);
}

/* nothing written over the entry's texels since it was hashed */
static int hd_entry_ok(const HdCache *e)
{
    unsigned int k, n = hd_nlog < HD_NLOG ? hd_nlog : HD_NLOG;
    int overlap = 0;

    for (k = 0; k < n; k++) {
        unsigned int j = (hd_nlog - 1 - k) % HD_NLOG;

        if (hd_log[j].serial <= e->serial)
            break;
        if (hd_log[j].b0 <= e->b1 && e->b0 <= hd_log[j].b1)
            overlap = 1;
    }
    if (k == n && n == HD_NLOG)
        overlap = 1;                /* the log does not reach back: look at every block */
    return !overlap || !hd_rect_blocks(e->tbp, e->tbw, e->tex0bits & 63, e->hx0, e->hy0, e->hx1, e->hy1, 0, e->serial, NULL, NULL);
}

/* hashes the texture over a region; 1 if the pack has that texture */
static int hd_try(const DrawState *st, uint32_t bits, int TW, int TH, const HdRegion *rg, HdCache *e)
{
    uint32_t rw = rg->hasx ? (uint32_t)(rg->x1 - rg->x0) : 0, rh = rg->hasy ? (uint32_t)(rg->y1 - rg->y0) : 0;
    uint64_t th;

    if (!hd_shape_has(bits, rw, rh)) {
        hd_stat[7]++;
        return 0;
    }
    th = hd_hash_level(st->tbp, st->tbw, st->tpsm, TW, TH, rg);
    hd_stat[1]++;
    if (!hd_th_known(th))
        return 0;
    e->inpack = 1;
    e->th = th;
    e->rw = rw;
    e->rh = rh;
    e->x0 = rg->hasx ? rg->x0 : 0;
    e->w = rg->hasx ? rg->x1 - rg->x0 : 1 << TW;
    e->y0 = rg->hasy ? rg->y0 : 0;
    e->h = rg->hasy ? rg->y1 - rg->y0 : 1 << TH;
    return 1;
}

/* 32-bit textures without a CLAMP region (not looked up by PCSX2): the last
 * upload to the base, when it is smaller than the texture (the title menu's
 * words, 120x72 in a 512x512 REPEAT texture whose rest is other data). */
static int hd_upload_region(const DrawState *st, int TW, int TH, HdRegion *rg)
{
    unsigned int i;

    for (i = 0; i < HD_NTR && i < hd_ntr; i++) {
        unsigned int j = (hd_ntr - 1 - i) % HD_NTR;

        if (hd_tr[j].bp == st->tbp && hd_tr[j].bw == st->tbw && hd_tr[j].psm == st->tpsm) {
            if (hd_tr[j].x1 > (1u << TW) || hd_tr[j].y1 > (1u << TH) ||
                (hd_tr[j].x1 == (1u << TW) && hd_tr[j].y1 == (1u << TH)))
                return 0;
            rg->hasx = rg->hasy = 1;
            rg->x0 = rg->y0 = 0;
            rg->x1 = (int)hd_tr[j].x1;
            rg->y1 = (int)hd_tr[j].y1;
            return 1;
        }
    }
    return 0;
}

static void hd_hash_entry(const DrawState *st, uint32_t bits, int TW, int TH, const HdRegion *rg, HdCache *e)
{
    HdRegion ur;

    if (st->tpsm == PSMCT32 && !rg->hasx && !rg->hasy && hd_upload_region(st, TW, TH, &ur))
        rg = &ur;
    memset(e, 0, sizeof(*e));
    e->used = 1;
    e->tbp = st->tbp; e->tbw = st->tbw; e->tex0bits = bits; e->clamp = st->cx.clamp;
    e->serial = hd_serial;
    e->checked = hd_frame;
    e->name = -1;
    e->hx0 = rg->hasx ? rg->x0 : 0;
    e->hx1 = rg->hasx ? rg->x1 : 1 << TW;
    e->hy0 = rg->hasy ? rg->y0 : 0;
    e->hy1 = rg->hasy ? rg->y1 : 1 << TH;
    /* none of its blocks drawn by the GPU */
    if (hd_rect_blocks(st->tbp, st->tbw, st->tpsm, e->hx0, e->hy0, e->hx1, e->hy1, 0, HD_GPU - 1, &e->b0, &e->b1)) {
        e->b0 = 0;                  /* any write may make it uploaded data again */
        e->b1 = HD_NBLK - 1;
        hd_stat[6]++;
        return;
    }
    hd_msync();                     /* (hd_blk is the GIF thread's: the check above needs no wait) */
    e->raw = hd_raw_hash(e);
    if (rg->hasx || rg->hasy) {
        hd_try(st, bits, TW, TH, rg, e);
        return;
    }
    /* PCSX2 guesses a region from a recent upload to this base when the
     * texture clamps and both axes are larger than it (LookupSource) */
    if (hd_clamp(st).wms == 1 && hd_clamp(st).wmt == 1) {
        unsigned int k;

        for (k = 0; k < HD_NTR && k < hd_ntr; k++) {
            unsigned int j = (hd_ntr - 1 - k) % HD_NTR;
            int pgw = 128, pgh = st->tpsm == PSMT8 ? 64 : 128, x, y, n = 0;

            if (hd_tr[j].bp != st->tbp || hd_tr[j].bw != st->tbw || hd_tr[j].psm != st->tpsm)
                continue;
            for (x = (int)hd_tr[j].x1; x < (1 << TW) && n < 16; x = (x / pgw + 1) * pgw)
                for (y = (int)hd_tr[j].y1; y < (1 << TH) && n < 16; y = (y / pgh + 1) * pgh, n++) {
                    HdRegion g = { 1, 1, 0, x, 0, y };
                    if (hd_try(st, bits, TW, TH, &g, e))
                        return;
                }
            break;
        }
    }
    hd_try(st, bits, TW, TH, rg, e);
}

/* XENO_PC_TEXTURE_DUMP: a 32-bit texture as a PNG named like its replacement
 * (the region the lookup hashes: the CLAMP region, else the last upload to
 * its base (hd_upload_region); else whole up to 512x512). With
 * XENO_PC_TEXTURE_DUMP_PAL=1 paletted textures too, through their palette,
 * named <texhash>-<palhash>[-r<w>x<h>]-<bits> over the game's CLAMP region
 * (for a pc-port folder: hd_game_try); XENO_PC_TEXTURE_DUMP_TBP=<block> only
 * that base. Each texture (and palette) once; each base looked at every 30 frames. */
static int hd_mem_region(const DrawState *st, int TW, int TH, HdRegion *rg);
static const char *hd_dump_dir;
static int hd_dump_pal, hd_dump_tbp = -1, hd_dump_nested;
static char hd_dump_also[128];
static void hd_dump(const DrawState *st, int TW, int TH, uint32_t bits)
{
    static struct { uint32_t tbp, tbw, bits, frame; int x0, y0; } seen[64];
    static uint64_t done[1024];
    static unsigned int ndone;
    int pal8 = st->tpsm == PSMT8, paletted = pal8 || st->tpsm == PSMT4;
    uint32_t pal[256];
    uint64_t ch = 0;
    HdRegion rg;

    if ((paletted && !hd_dump_pal) || (hd_dump_tbp >= 0 && st->tbp != (uint32_t)hd_dump_tbp && !hd_dump_nested))
        return;
    hd_game_region = paletted;
    rg = hd_region(st, TW, TH);
    hd_game_region = 0;
    if (paletted) {                 /* (each palette of a texture counts: a font's shadow is another one) */
        hd_pal_out = pal;
        ch = hd_clut_hash(st);
        hd_pal_out = NULL;
        rg.x0 ^= (int)(ch & 0x7FFF) << 12;  /* only to key the throttle below; undone after */
    }
    unsigned int k = (st->tbp * 7 + bits * 13 + (unsigned)(rg.x0 * 31 + rg.y0 * 17)) % 64, i;
    int w, h, x, y;
    uint64_t th;
    uint8_t *px;
    char path[1024];

    if (seen[k].tbp == st->tbp && seen[k].tbw == st->tbw && seen[k].bits == bits && seen[k].x0 == rg.x0 &&
        seen[k].y0 == rg.y0 && hd_frame - seen[k].frame < 30)
        return;
    seen[k].tbp = st->tbp; seen[k].tbw = st->tbw; seen[k].bits = bits; seen[k].frame = hd_frame;
    seen[k].x0 = rg.x0; seen[k].y0 = rg.y0;
    if (paletted)
        rg.x0 ^= (int)(ch & 0x7FFF) << 12;
    if (!rg.hasx && !rg.hasy && !paletted)
        hd_upload_region(st, TW, TH, &rg);
    else if (!rg.hasx && !rg.hasy)
        hd_mem_region(st, TW, TH, &rg);
    w = rg.hasx ? rg.x1 - rg.x0 : 1 << TW;
    h = rg.hasy ? rg.y1 - rg.y0 : 1 << TH;
    if (w <= 0 || h <= 0 || w > (paletted ? 1024 : 512) || h > (paletted ? 1024 : 512))
        return;
    hd_msync();
    if (hd_rect_blocks(st->tbp, st->tbw, st->tpsm, rg.x0, rg.y0, rg.x0 + w, rg.y0 + h, 0, HD_GPU - 1, NULL, NULL))
        return;                     /* drawn by the GPU: not uploaded data */
    th = hd_hash_level(st->tbp, st->tbw, st->tpsm, TW, TH, &rg);
    for (i = 0; i < ndone && i < 1024; i++)
        if (done[i] == (th ^ ch * 0x9E3779B97F4A7C15ull))
            return;
    done[ndone++ % 1024] = th ^ ch * 0x9E3779B97F4A7C15ull;
    {
        char cs[24] = "";
        if (paletted)
            snprintf(cs, sizeof(cs), "-%llx", (unsigned long long)ch);
        if (rg.hasx || rg.hasy)
            snprintf(path, sizeof(path), "%s/%016llx%s-r%dx%d-%08x.png", hd_dump_dir, (unsigned long long)th, cs, w, h, bits);
        else
            snprintf(path, sizeof(path), "%s/%016llx%s-%08x.png", hd_dump_dir, (unsigned long long)th, cs, bits);
    }
    px = malloc((size_t)w * h * 4);
    for (y = 0; y < h; y++)
        for (x = 0; x < w; x++) {
            uint32_t v = read_raw(st->tbp, st->tbw, st->tpsm, (rg.x0 + x) & 2047, (rg.y0 + y) & 2047);

            if (paletted)
                v = pal[v & (pal8 ? 255 : 15)];
            memcpy(px + ((size_t)y * w + x) * 4, &v, 4);
        }
    if (pc_fbimg_save_png(path, px, w, h))
        pc_log("hdtex: dumped %s (tbp %u, %s)", path, st->tbp, rg.hasx || rg.hasy ? "region" : "whole");
    if (paletted) {
        /* the indices (8-bit grey) and the palette, to make the texture with
         * other palettes (pc/tools/hdtex_palettes.py) */
        FILE *f;

        for (y = 0; y < h; y++)
            for (x = 0; x < w; x++) {
                uint32_t v = read_raw(st->tbp, st->tbw, st->tpsm, (rg.x0 + x) & 2047, (rg.y0 + y) & 2047) & 255;

                v = v | v << 8 | v << 16 | 0xFF000000u;
                memcpy(px + ((size_t)y * w + x) * 4, &v, 4);
            }
        if (rg.hasx || rg.hasy)
            snprintf(path, sizeof(path), "%s/%016llx-r%dx%d-%08x.idx.png", hd_dump_dir, (unsigned long long)th, w, h, bits);
        else
            snprintf(path, sizeof(path), "%s/%016llx-%08x.idx.png", hd_dump_dir, (unsigned long long)th, bits);
        pc_fbimg_save_png(path, px, w, h);
        snprintf(path, sizeof(path), "%s/%llx.pal", hd_dump_dir, (unsigned long long)ch);
        if ((f = fopen(path, "w")) != NULL) {
            for (i = 0; i < (pal8 ? 256u : 16u); i++)
                fprintf(f, "%08x\n", pal[i]);
            fclose(f);
        }
    }
    free(px);
    if (paletted && hd_dump_also[0] && !hd_dump_nested) {
        /* XENO_PC_TEXTURE_DUMP_ALSO=<block>[,<block>]: the same texture at
         * other bases too (the fonts' second sheet pair) */
        const char *p = hd_dump_also;

        hd_dump_nested = 1;
        while (*p) {
            DrawState o = *st;
            int b = atoi(p);

            if (b > 0 && (uint32_t)b != st->tbp) {
                o.tbp = (uint32_t)b;
                hd_dump(&o, TW, TH, bits);
            }
            while (*p && *p != ',')
                p++;
            if (*p)
                p++;
        }
        hd_dump_nested = 0;
    }
}

/* The replacement for the draw's texture: its hd_cache entry + 1 when the
 * replacement is resident, 0 otherwise. */
static int hd_last, hd_m_inpack;
static unsigned int hd_m_ver, hd_m_row, hd_m_serial, hd_m_gen;
static uint8_t hd_bitset[1 << 11];  /* PSM | TW << 6 | TH << 10 of the pack's names */
static uint8_t hd_gbitset[1 << 11]; /* the same of the names in pc-port folders */

/* The memory the last upload to the texture's base filled, as rows of this
 * format (the fonts: 320x192 32-bit uploads read as 640x768 PSMT4 of a
 * 1024x1024 texture whose rest is other data): only for an upload of whole
 * buffer-width rows from (0,0), which fills its pages in order. */
static int hd_mem_region(const DrawState *st, int TW, int TH, HdRegion *rg)
{
    unsigned int i;
    int pw, ph, w = (int)st->tbw * 64, rows;
    uint64_t bytes;

    switch (st->tpsm) {
    case PSMT4: pw = 128; ph = 128; break;
    case PSMT8: pw = 128; ph = 64; break;
    case PSMCT32: case PSMCT24: pw = 64; ph = 32; break;
    default: return 0;
    }
    if (w <= 0 || w % pw)
        return 0;
    for (i = 0; i < HD_NTR && i < hd_ntr; i++) {
        unsigned int j = (hd_ntr - 1 - i) % HD_NTR;

        if (hd_tr[j].bp != st->tbp)
            continue;
        if (hd_tr[j].x1 != hd_tr[j].bw * 64 || hd_tr[j].x1 == 0)
            return 0;
        bytes = (uint64_t)hd_tr[j].x1 * hd_tr[j].y1 * psm_bits_trx(hd_tr[j].psm) / 8;
        rows = (int)((bytes + 8191) / 8192 + (uint64_t)(w / pw) - 1) / (w / pw) * ph;
        if (w > (1 << TW))
            w = 1 << TW;
        if (rows > (1 << TH))
            rows = 1 << TH;
        if (w == (1 << TW) && rows == (1 << TH))
            return 0;           /* all of it: no region */
        rg->hasx = rg->hasy = 1;
        rg->x0 = rg->y0 = 0;
        rg->x1 = w;
        rg->y1 = rows;
        return 1;
    }
    return 0;
}

/* Paletted replacements in a pc-port folder (made with XENO_PC_TEXTURE_DUMP,
 * e.g. the font sheets) are hashed over the region of the game's CLAMP
 * register, not the DrawState's that widescreen narrows to each squeezed
 * sprite's texels (every glyph its own region). Tried only when the usual
 * lookup found nothing, so the pack's matches stay as they are. */
static void hd_game_try(const DrawState *st, uint32_t bits, int TW, int TH, HdCache *e)
{
    HdRegion rg;
    uint32_t rw, rh, b0, b1;
    uint64_t th;
    int hx0, hy0, hx1, hy1;

    if (!(hd_gbitset[bits >> 3] & (1 << (bits & 7))))
        return;
    hd_game_region = 1;
    rg = hd_region(st, TW, TH);
    hd_game_region = 0;
    if (!rg.hasx && !rg.hasy)
        hd_mem_region(st, TW, TH, &rg);
    rw = rg.hasx ? (uint32_t)(rg.x1 - rg.x0) : 0;
    rh = rg.hasy ? (uint32_t)(rg.y1 - rg.y0) : 0;
    if (!hd_shape_has(bits, rw, rh))
        return;
    hx0 = rg.hasx ? rg.x0 : 0; hx1 = rg.hasx ? rg.x1 : 1 << TW;
    hy0 = rg.hasy ? rg.y0 : 0; hy1 = rg.hasy ? rg.y1 : 1 << TH;
    if (hd_rect_blocks(st->tbp, st->tbw, st->tpsm, hx0, hy0, hx1, hy1, 0, HD_GPU - 1, &b0, &b1))
        return;
    hd_msync();
    th = hd_hash_level(st->tbp, st->tbw, st->tpsm, TW, TH, &rg);
    hd_stat[1]++;
    if (!hd_th_known(th))
        return;
    e->inpack = 1;
    e->th = th;
    e->rw = rw;
    e->rh = rh;
    e->x0 = hx0; e->w = hx1 - hx0;
    e->y0 = hy0; e->h = hy1 - hy0;
    e->hx0 = hx0; e->hx1 = hx1; e->hy0 = hy0; e->hy1 = hy1;
    e->b0 = b0; e->b1 = b1;
    e->name = -1;
    e->raw = hd_raw_hash(e);
}

static int hdtex_lookup(const DrawState *st, unsigned int ver, unsigned int clut_row)
{
    uint64_t t0 = st->cx.tex0, ch;
    int TW = (int)BITS(t0, 26, 4), TH = (int)BITS(t0, 30, 4), s;
    uint32_t bits, i;
    HdCache *e;
    HdRegion rg;

    if (ver == hd_m_ver && hd_serial == hd_m_serial && hd_gen == hd_m_gen) {
        if (clut_row == hd_m_row || !hd_m_inpack) {     /* (a new CLUT matters only to textures in the pack) */
            if (hd_last)
                hd_slot[hd_slot_of[hd_cache[hd_last - 1].name] - 1].used = hd_frame;
            return hd_last;
        }
    }
    hd_m_ver = ver; hd_m_row = clut_row; hd_m_serial = hd_serial; hd_m_gen = hd_gen;
    hd_last = 0;
    hd_m_inpack = 0;
    if (st->tpsm != PSMT8 && st->tpsm != PSMT4 && st->tpsm != PSMCT32)
        return 0;
    if (TW > 10 || TH > 10)
        return 0;
    bits = st->tpsm | (uint32_t)TW << 6 | (uint32_t)TH << 10;
    if (hd_dump_dir)
        hd_dump(st, TW, TH, bits);
    if (!(hd_bitset[bits >> 3] & (1 << (bits & 7))))
        return 0;                   /* no replacement has this format and size */
    hd_stat[0]++;
    i = hd_mix(st->cx.clamp, (uint64_t)st->tbp << 32 | st->tbw, bits) & (HD_CACHE - 1);
    for (s = 0; s < 8; s++, i = (i + 1) & (HD_CACHE - 1)) {
        e = &hd_cache[i];
        if (!e->used || (e->tbp == st->tbp && e->tbw == st->tbw && e->tex0bits == bits && e->clamp == st->cx.clamp))
            break;
    }
    if (s == 8)
        e = &hd_cache[(i - 8) & (HD_CACHE - 1)];  /* replace the first probed */
    if (e->used && e->tbp == st->tbp && e->tbw == st->tbw && e->tex0bits == bits && e->clamp == st->cx.clamp &&
        (e->serial == hd_serial || (!e->inpack && e->checked == hd_frame) || hd_entry_ok(e))) {
        /* (textures not in the pack are looked at again once per frame: a
         * replacement can show up a frame late, the check is not free) */
        if (e->checked != hd_frame) {
            e->serial = hd_serial;
            e->checked = hd_frame;
        }
    }
    else {
        /* written since: if one upload wrote all of it, a texture seen with
         * that upload before is known without reading memory */
        int same = e->used && e->tbp == st->tbp && e->tbw == st->tbw && e->tex0bits == bits && e->clamp == st->cx.clamp;
        uint64_t sig;
        uint32_t k = 0;

        rg = hd_region(st, TW, TH);
        sig = hd_sig(st->tbp, st->tbw, st->tpsm, rg.hasx ? rg.x0 : 0, rg.hasy ? rg.y0 : 0,
                     rg.hasx ? rg.x1 : 1 << TW, rg.hasy ? rg.y1 : 1 << TH);
        if (sig) {
            k = hd_mix(sig, (uint64_t)st->tbp << 32 | st->tbw, bits ^ (uint32_t)st->cx.clamp) & (HD_SCACHE - 1);
            if (hd_scache[k].sig == sig && hd_scache[k].e.tbp == st->tbp && hd_scache[k].e.tbw == st->tbw &&
                hd_scache[k].e.tex0bits == bits && hd_scache[k].e.clamp == st->cx.clamp) {
                *e = hd_scache[k].e;
                e->serial = hd_serial;
                e->checked = hd_frame;
                hd_stat[10]++;
                sig = 0;            /* nothing to store */
                goto known;
            }
        }
        if (same && e->b1 - e->b0 < HD_NBLK - 1 &&
            !hd_rect_blocks(e->tbp, e->tbw, st->tpsm, e->hx0, e->hy0, e->hx1, e->hy1, 0, HD_GPU - 1, NULL, NULL) &&
            (hd_msync(), hd_raw_hash(e) == e->raw)) {
            e->serial = hd_serial;  /* written again with the same data */
            e->checked = hd_frame;
        } else {
            hd_hash_entry(st, bits, TW, TH, &rg, e);
            if (!e->inpack && st->tpsm != PSMCT32)
                hd_game_try(st, bits, TW, TH, e);
        }
        if (sig) {
            hd_scache[k].sig = sig;
            hd_scache[k].e = *e;
        }
    }
known:
    if (!e->inpack)
        return 0;
    hd_m_inpack = 1;
    ch = st->tpsm == PSMCT32 ? 0 : hd_clut_hash(st);
    if (e->name < 0 || e->ch != ch) {
        e->ch = ch;
        e->name = hd_find(e->th, ch, e->rw, e->rh, bits);
        if (getenv("XENO_PC_TEXTURE_LOG")) {
            if (e->name >= 0)
                pc_log("hdtex: tbp %u tbw %u psm %02x %dx%d region %d,%d %dx%d -> %s", st->tbp, st->tbw, st->tpsm,
                       1 << TW, 1 << TH, e->x0, e->y0, e->w, e->h, hd_paths + hd_names[e->name].path);
            else
                pc_log("hdtex: %llx in the pack, not with palette %llx (%ux%u %04x tbp %u)", (unsigned long long)e->th,
                       (unsigned long long)ch, e->rw, e->rh, bits, st->tbp);
        }
        if (e->name < 0)
            hd_stat[5]++;
    }
    if (e->name < 0)
        return 0;
    hd_stat[2]++;
    if (!hd_slot_of[e->name]) {
        hd_request(e->name);
        return 0;
    }
    s = hd_slot_of[e->name] - 1;
    if (hd_slot[s].state != 3)
        return 0;
    hd_slot[s].used = hd_frame;
    hd_last = (int)(e - hd_cache) + 1;
    return hd_last;
}

static int hdtex_key(const DrawState *st, unsigned int ver, unsigned int clut_row)
{
    if (!HD_ACTIVE || !st->tme)
        return 0;
    if (hd_trx_on == 1)
        hd_trx_finish();            /* (a draw inside an upload: what arrived) */
    return hdtex_lookup(st, ver, clut_row);
}

/* gl_prepare: the replacement's handle and the texels it covers */
static void hdtex_fill(int *sv, int hd)
{
    const HdCache *e;
    const HdSlot *sl;

    if (!hd)
        return;
    e = &hd_cache[hd - 1];
    if (e->name < 0 || !hd_slot_of[e->name])
        return;
    sl = &hd_slot[hd_slot_of[e->name] - 1];
    if (sl->state != 3)
        return;
    sv[S_HD] = hd_names[e->name].soft ? 2 : 1;
    sv[S_HDLO] = (int)(uint32_t)sl->handle;
    sv[S_HDHI] = (int)(uint32_t)(sl->handle >> 32);
    sv[S_HDX0] = e->x0;
    sv[S_HDY0] = e->y0;
    sv[S_HDW] = e->w;
    sv[S_HDH] = e->h;
}

/* gsreplay: once per present */
void gsgl_hdtex_frame(void)
{
    hdtex_frame(0, 0, 0, 0, 0, 0, 0);
}

/* GL context current (gl_draw_init): find the pack, check bindless */
static const char *hdtex_init(void)
{
    const char *dir = getenv("XENO_PC_TEXTURE_DIR");
    const char *mb = getenv("XENO_PC_TEXTURE_MB");
    uint32_t i, sz;

    if (gs_gl == 2 || getenv("XENO_PC_NO_TEXTURES"))    /* (gsreplay sets gs_gl after this) */
        return "";
    if (!dir || !*dir)
        dir = "mods/textures";
    hd_scan(dir, 0);
    hd_dump_dir = getenv("XENO_PC_TEXTURE_DUMP");
    if (hd_dump_dir && !*hd_dump_dir)
        hd_dump_dir = NULL;
    hd_dump_pal = getenv("XENO_PC_TEXTURE_DUMP_PAL") && atoi(getenv("XENO_PC_TEXTURE_DUMP_PAL"));
    if (getenv("XENO_PC_TEXTURE_DUMP_TBP"))
        hd_dump_tbp = atoi(getenv("XENO_PC_TEXTURE_DUMP_TBP"));
    if (getenv("XENO_PC_TEXTURE_DUMP_ALSO"))
        snprintf(hd_dump_also, sizeof(hd_dump_also), "%s", getenv("XENO_PC_TEXTURE_DUMP_ALSO"));
    if (hd_dump_dir)
#ifdef _WIN32
        mkdir(hd_dump_dir);
#else
        mkdir(hd_dump_dir, 0755);
#endif
    if (!hd_nnames)
        return "";
    if (!SDL_GL_ExtensionSupported("GL_ARB_bindless_texture")) {
        pc_log("hdtex: %u replacement textures in %s, but this GL has no GL_ARB_bindless_texture: not used", hd_nnames, dir);
        return "";
    }
    hd_glGetTextureHandle = (PFN_hdGetTextureHandle)SDL_GL_GetProcAddress("glGetTextureHandleARB");
    hd_glMakeResident = (PFN_hdHandleResident)SDL_GL_GetProcAddress("glMakeTextureHandleResidentARB");
    hd_glMakeNonResident = (PFN_hdHandleResident)SDL_GL_GetProcAddress("glMakeTextureHandleNonResidentARB");
    hd_glCompressedTexImage2D = (PFN_hdCompressedTexImage2D)SDL_GL_GetProcAddress("glCompressedTexImage2D");
    hd_glTexImage2D = (PFN_hdTexImage2D)SDL_GL_GetProcAddress("glTexImage2D");
    if (!hd_glGetTextureHandle || !hd_glMakeResident || !hd_glMakeNonResident || !hd_glCompressedTexImage2D || !hd_glTexImage2D)
        return "";
    for (sz = 1024; sz < hd_nnames * 2; sz *= 2)
        ;
    hd_ntab = malloc(sizeof(int32_t) * sz);
    memset(hd_ntab, 0xFF, sizeof(int32_t) * sz);
    hd_ntab_mask = sz - 1;
    hd_shapes = calloc(sz, sizeof(uint64_t));
    hd_shapes_mask = sz - 1;
    for (i = 0; i < hd_nnames; i++) {
        const HdName *n = &hd_names[i];
        uint32_t j = hd_mix(n->th, n->ch, n->bits ^ n->rw << 14 ^ n->rh << 23) & hd_ntab_mask;
        uint64_t k = hd_shape_key(n->bits, n->rw, n->rh);

        while (hd_ntab[j] >= 0)
            j = (j + 1) & hd_ntab_mask;
        hd_ntab[j] = (int32_t)i;
        j = hd_mix(k, 0, 0) & hd_shapes_mask;
        while (hd_shapes[j] && hd_shapes[j] != k)
            j = (j + 1) & hd_shapes_mask;
        hd_shapes[j] = k;
    }
    hd_ths = calloc(sz, sizeof(uint64_t));
    hd_ths_mask = sz - 1;
    for (i = 0; i < hd_nnames; i++) {
        uint32_t j = hd_mix(hd_names[i].th, 1, 2) & hd_ths_mask;

        while (hd_ths[j] && hd_ths[j] != hd_names[i].th)
            j = (j + 1) & hd_ths_mask;
        hd_ths[j] = hd_names[i].th;
    }
    for (i = 0; i < hd_nnames; i++) {
        hd_bitset[hd_names[i].bits >> 3] |= (uint8_t)(1 << (hd_names[i].bits & 7));
        if (hd_names[i].game)
            hd_gbitset[hd_names[i].bits >> 3] |= (uint8_t)(1 << (hd_names[i].bits & 7));
    }
    hd_slot_of = calloc(hd_nnames, sizeof(int32_t));
    hd_budget = (size_t)(mb && atoi(mb) > 0 ? atoi(mb) : 1024) << 20;
    memset(hd_blk, 0, sizeof(hd_blk));
    hd_ring = malloc(HD_RING);
    if (!hd_ring || pthread_create(&hd_thread, NULL, hd_thread_main, NULL) ||
        pthread_create(&hd_mthread, NULL, hd_mthread_main, NULL))
        return "";
    hd_on = 1;
    for (i = 0; i < hd_nnames; i++)
        if (hd_names[i].soft)
            pc_font_soft_shadow = 1;
    hd_bindless = 1;
    pc_log("hdtex: %u replacement textures in %s (budget %u MB)", hd_nnames, dir, (unsigned)(hd_budget >> 20));
    return getenv("XENO_PC_TEXTURE_TINT") ? "#extension GL_ARB_bindless_texture : require\n#define HDTEX 1\n#define HDTINT 1\n"
                                          : "#extension GL_ARB_bindless_texture : require\n#define HDTEX 1\n";
}
