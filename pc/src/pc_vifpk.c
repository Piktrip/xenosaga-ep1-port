/*
 * PC port: libvifpk (VIF1 packet building) and sceGsSetDefLoadImage.
 *
 * Translated instruction by instruction from the library code linked into
 * the retail MAIN image (main 0x0020AC68..0x0020B57C, 0x0020A090), so the PC
 * build lays out exactly the DMA tags, VIF codes and GIF tags the PS2 build
 * does; pc_ps2dma.c then executes those packets.
 *
 * sceVif1Packet as the library uses it (the game's XglPacket has the same
 * first words): +0 write cursor, +4 base, +8 open DMA tag, +0xC open VIF code,
 * +0x10 UNPACK size bookkeeping, +0x14 open GIF tag.
 */
#include "pc_platform.h"

typedef struct {
    uint32_t *cur;
    uint32_t *base;
    uint32_t *dmatag;
    uint32_t *vifcode;
    uint32_t numlen;
    uint32_t *giftag;
} PcVifPk;

void sceVif1PkInit(PcVifPk *p, uint32_t *base) { p->cur = base; p->dmatag = NULL; p->base = base; }
void sceVif1PkReset(PcVifPk *p) { p->dmatag = NULL; p->cur = p->base; }

uint32_t *sceVif1PkTerminate(PcVifPk *p)
{
    uint32_t *c = p->cur;

    while ((uintptr_t)c & 0xC)
        *c++ = 0;
    if (p->dmatag)
        *p->dmatag += (uint32_t)(((char *)c - (char *)p->dmatag) >> 4) - 1;
    p->dmatag = NULL;
    p->cur = c;
    return c;
}

uint32_t sceVif1PkSize(PcVifPk *p) { return (uint32_t)((char *)p->cur - (char *)p->base) >> 4; }

static void pk_tag(PcVifPk *p, uint32_t word0)
{
    uint32_t *t = sceVif1PkTerminate(p);

    p->dmatag = t;
    t[0] = word0;
    p->vifcode = NULL;
    t[1] = 0;
    p->cur = t + 2;
}

void sceVif1PkCnt(PcVifPk *p, uint32_t opt) { pk_tag(p, opt | 0x10000000u); }
void sceVif1PkEnd(PcVifPk *p, uint32_t opt) { pk_tag(p, opt | 0x70000000u); }

void sceVif1PkRef(PcVifPk *p, const void *addr, uint32_t count, uint32_t vif0, uint32_t vif1, uint32_t opt)
{
    uint32_t *t;

    sceVif1PkTerminate(p);
    t = p->cur;
    t[0] = opt | count | 0x30000000u;
    t[1] = (uint32_t)(uintptr_t)addr & 0x9FFFFFFFu;
    t[2] = vif0;
    t[3] = vif1;
    p->cur = t + 4;
}

void sceVif1PkOpenUpkCode(PcVifPk *p, uint32_t addr, uint32_t type, uint32_t cl, uint32_t wl)
{
    uint32_t *c = p->cur;
    uint32_t bits = (0x20u >> (type & 3)) * (((type >> 2) & 3) + 1);
    uint32_t ecl = cl ? cl : 0x100, ewl = wl ? wl : 0x100;

    c[0] = (wl << 8) | cl | 0x01000000u;            /* STCYCL */
    c[1] = (type << 24) | (addr & 0xFFFF);          /* UNPACK, NUM filled at close */
    p->vifcode = c + 1;
    p->cur = c + 2;
    if (ecl < ewl)
        p->numlen = (ewl << 16) | (bits * ecl);
    else
        p->numlen = 0x10000u | bits;
}

void sceVif1PkCloseUpkCode(PcVifPk *p)
{
    uint32_t bits = (uint32_t)(((char *)p->cur - 4 - (char *)p->vifcode) >> 2) << 5;
    uint32_t unit = p->numlen & 0xFFFF, mul = p->numlen & 0xFFFF0000u;

    *p->vifcode += mul * ((bits + unit - 1) / unit);
    p->vifcode = NULL;
}

void sceVif1PkAlign(PcVifPk *p, int bit, int pos)
{
    uint32_t mask = 0xFFFFFFFFu >> (32 - ((bit + 2) & 31));
    uintptr_t c = (uintptr_t)p->cur;
    uintptr_t target = (c & ~(uintptr_t)mask) + (uintptr_t)pos * 4;

    if (target < c)
        target += mask + 1;
    while (c < target) {
        *(uint32_t *)c = 0;
        c += 4;
    }
    p->cur = (uint32_t *)c;
}

static void pk_open_direct(PcVifPk *p, int mode, uint32_t code, uint32_t icode)
{
    uint32_t *c;

    sceVif1PkAlign(p, 2, 3);
    c = p->cur;
    p->cur = c + 1;
    p->vifcode = c;
    *c = mode ? icode : code;
}

static void pk_close_direct(PcVifPk *p)
{
    uint32_t *v = p->vifcode;

    p->vifcode = NULL;
    *v += (uint32_t)(((char *)p->cur - 4 - (char *)v) >> 2) >> 2;
}

void sceVif1PkOpenDirectCode(PcVifPk *p, int mode) { pk_open_direct(p, mode, 0x50000000u, 0xD0000000u); }
void sceVif1PkCloseDirectCode(PcVifPk *p) { pk_close_direct(p); }
void sceVif1PkOpenDirectHLCode(PcVifPk *p, int mode) { pk_open_direct(p, mode, 0x51000000u, 0xD1000000u); }
void sceVif1PkCloseDirectHLCode(PcVifPk *p) { pk_close_direct(p); }

void sceVif1PkOpenGifTag(PcVifPk *p, pc_quad tag)
{
    uint32_t *c = p->cur;

    memcpy(c, &tag, 16);
    p->cur = c + 4;
    p->giftag = c;
}

void sceVif1PkCloseGifTag(PcVifPk *p)
{
    uint32_t *g = p->giftag, *c = p->cur;
    uint64_t lo;
    uint32_t dwords = (uint32_t)(((char *)c - (char *)g) >> 3) - 2;
    uint32_t n, flg, nreg;

    memcpy(&lo, g, 8);
    flg = (uint32_t)(lo >> 58) & 3;
    n = flg != 1 ? dwords >> 1 : dwords;     /* PACKED/IMAGE count quadwords, REGLIST doublewords */
    if (flg != 2) {
        nreg = (uint32_t)(lo >> 60);
        if (!nreg)
            nreg = 16;
        n = (n + nreg - 1) / nreg;
    }
    p->giftag = NULL;
    lo += n;
    memcpy(g, &lo, 8);
    while ((uintptr_t)c & 0xC)
        *c++ = 0;
    p->cur = c;
}

uint32_t *sceVif1PkReserve(PcVifPk *p, int words)
{
    uint32_t *at = p->cur;

    p->cur = at + words;
    return at;
}

void sceVif1PkAddCode(PcVifPk *p, uint32_t code) { *p->cur++ = code; }

void sceVif1PkAddDataN(PcVifPk *p, const uint32_t *data, int count)
{
    while (count-- > 0)
        *p->cur++ = *data++;
}

void sceVif1PkAddUpkData128(PcVifPk *p, pc_quad value) { memcpy(p->cur, &value, 16); p->cur += 4; }
void sceVif1PkAddGsPacked(PcVifPk *p, pc_quad value) { memcpy(p->cur, &value, 16); p->cur += 4; }
void sceVif1PkAddGsData(PcVifPk *p, uint64_t value) { memcpy(p->cur, &value, 8); p->cur += 2; }

void sceVif1PkAddGsAD(PcVifPk *p, uint32_t reg, uint64_t value)
{
    uint32_t *c = p->cur;

    memcpy(c, &value, 8);
    c[2] = reg;
    c[3] = 0;
    p->cur = c + 4;
}

void sceVif1PkAddUpkData128N(PcVifPk *p, const void *data, int count)
{
    memcpy(p->cur, data, (size_t)count * 16);
    p->cur += count * 4;
}

void sceVif1PkAddDirectDataN(PcVifPk *p, const void *data, int count)
{
    memcpy(p->cur, data, (size_t)count * 16);
    p->cur += count * 4;
}

void sceVif1PkRefLoadImage(PcVifPk *p, uint16_t bp, uint8_t psm, uint16_t bw, const void *image,
                           uint32_t qwc, uint32_t x, uint32_t y, uint32_t w, uint32_t h)
{
    static const uint64_t tag[2] = { 0x1000000000000000ull, 0xE };   /* NREG 1, A+D (D_004D53C0) */
    const char *src = image;
    pc_quad q;

    memcpy(&q, tag, 16);
    sceVif1PkCnt(p, 0);
    sceVif1PkOpenDirectHLCode(p, 0);
    sceVif1PkOpenGifTag(p, q);
    sceVif1PkAddGsAD(p, 0x50, ((uint64_t)bp << 32) | ((uint64_t)bw << 48) | ((uint64_t)psm << 56));
    sceVif1PkAddGsAD(p, 0x51, ((uint64_t)(x & 0xFFFF) << 32) | ((uint64_t)(y & 0xFFFF) << 48));
    sceVif1PkAddGsAD(p, 0x52, (uint64_t)w | ((uint64_t)h << 32));
    sceVif1PkAddGsAD(p, 0x53, 0);
    sceVif1PkCloseGifTag(p);
    sceVif1PkCloseDirectHLCode(p);
    while (qwc) {
        uint32_t n = qwc < 0x7FFF ? qwc : 0x7FFF;
        uint64_t *g;

        sceVif1PkCnt(p, 0);
        sceVif1PkAlign(p, 2, 3);
        sceVif1PkAddCode(p, 0x51000001u);
        g = (uint64_t *)sceVif1PkReserve(p, 4);
        g[1] = 0;
        g[0] = n | (1ull << 59) | (n == qwc ? 0x8000u : 0);    /* IMAGE, EOP on the last piece */
        sceVif1PkRef(p, src, n, 0, 0x51000000u | n, 0);
        qwc -= n;
        src += n * 16;
    }
}

/* sceGsLoadImage: giftag0, BITBLTBUF, TRXPOS, TRXREG, TRXDIR (A+D), giftag1 (IMAGE). */
int sceGsSetDefLoadImage(uint64_t *li, short bp, short bw, short psm, short x, short y, short w, short h)
{
    int qwc;

    switch (psm) {
    case 0x00: case 0x30: qwc = (w * h) >> 2; break;          /* PSMCT32, PSMZ32 */
    case 0x01: case 0x31: qwc = (w * h * 3) >> 4; break;      /* PSMCT24, PSMZ24 */
    case 0x02: case 0x0A: case 0x32: case 0x3A:
        qwc = (w * h) >> 3; break;                            /* 16-bit colour and Z */
    case 0x13: case 0x1B: qwc = (w * h) >> 4; break;          /* PSMT8, PSMT8H */
    case 0x14: case 0x24: case 0x2C: qwc = (w * h) >> 5; break;   /* PSMT4, 4HL, 4HH */
    default: qwc = 0; break;
    }
    if (qwc > 0x7FFF) {
        printf("sceGsSetDefLoadImage: too big size\n");
        return 0;
    }
    li[0] = 4 | (1ull << 60);
    li[1] = 0xE;
    li[2] = ((uint64_t)(uint16_t)bp << 32) | ((uint64_t)(uint16_t)bw << 48) | ((uint64_t)(uint8_t)psm << 56);
    li[3] = 0x50;
    li[4] = ((uint64_t)(uint16_t)x << 32) | ((uint64_t)(uint16_t)y << 48);
    li[5] = 0x51;
    li[6] = (uint64_t)(uint16_t)w | ((uint64_t)(uint16_t)h << 32);
    li[7] = 0x52;
    li[8] = 0;
    li[9] = 0x53;
    li[10] = (uint64_t)(qwc & 0x7FFF) | 0x8000 | (2ull << 58);
    li[11] = 0;
    return 6;
}
