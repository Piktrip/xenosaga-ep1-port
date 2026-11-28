/*
 * PC port: EE DMAC chain walking for the graphics channels.
 *
 * pc_device.c finds a started transfer (CHCR.STR) and calls pc_gs_dma, which
 * walks the source chain exactly as the DMAC does (CNT/NEXT/REF/REFS/REFE/
 * CALL/RET/END, two-level call stack, TTE passing the tag's upper half to
 * VIF1) and hands the data to VIF1 (channel 1) or the GIF (channel 2).
 * Addresses with bit 31 set are scratchpad offsets; the uncached mirrors
 * (0x2xxxxxxx/0x3xxxxxxx) of EE RAM are folded back. Every other address is
 * used as it is: on the PC, packets also point at host data (the game's
 * .data/.rodata, linked into the executable below 0x20000000).
 */
#include "pc_platform.h"
#include "pc_gs.h"

/* The PS2 kernel's RAM below 0x00100000 is not mapped on the PC (and Linux
 * cannot map page 0). A packet pointing there (a null data pointer in a model
 * the game has not loaded yet, during scene changes) read harmless garbage on
 * the PS2; here it reads zeros instead of faulting. */
static const uint8_t dma_low_zero[0x10000 * 16 + 16] __attribute__((aligned(16)));

static const void *dma_ptr(uint32_t a)
{
    if (!(a & 0x80000000u) && (a & 0x0FFFFFFFu) < 0x00100000u) {
        static int reported;

        if (reported++ < 5)
            pc_log("DMA: packet points at 0x%08x (PS2 kernel RAM, not mapped on the PC): reading zeros", a);
        return dma_low_zero;
    }
    if (a & 0x80000000u)
        return (const void *)(uintptr_t)(0x70000000u + (a & 0x3FF0u));
    if ((a & 0xF0000000u) == 0x20000000u || (a & 0xF0000000u) == 0x30000000u)
        if ((a & 0x0FFFFFFFu) < 0x02000000u)
            return (const void *)(uintptr_t)(a & 0x0FFFFFFFu);
    return (const void *)(uintptr_t)(a & ~15u);
}

static void sink(int channel, const void *p, uint32_t qwc)
{
    if (!qwc)
        return;
    if (channel == 1)
        vif1_transfer(p, qwc * 4);
    else if (channel == 2)
        gif_transfer(3, p, qwc);
}

/* recent channel-1 tags, logged when VIF1 meets an impossible command */
static struct { uint32_t tadr, t0, t1, start, t2, t3, tte; } dma1_hist[32];
static unsigned dma1_n;

void pc_dma_bad_vif(uint32_t code)
{
    static int reported;
    unsigned k;

    if (reported++ >= 2)
        return;
    pc_log("VIF1 met impossible command %08x; last channel-1 DMA tags (oldest first):", code);
    for (k = dma1_n > 32 ? dma1_n - 32 : 0; k < dma1_n; k++) {
        uint32_t id = (dma1_hist[k & 31].t0 >> 28) & 7;

        if (id == 3 || id == 4 || id == 0) {
            const uint32_t *w = dma_ptr(dma1_hist[k & 31].t1);

            pc_log("  REF data at 0x%08x: %08x %08x %08x %08x | %08x %08x %08x %08x | %08x %08x %08x %08x",
                   dma1_hist[k & 31].t1, w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7], w[8], w[9], w[10], w[11]);
        }
    }
    for (k = dma1_n > 32 ? dma1_n - 32 : 0; k < dma1_n; k++)
        pc_log("  chain 0x%08x tag at 0x%08x: %08x %08x | %08x %08x tte %u (id %u qwc %u)", dma1_hist[k & 31].start, dma1_hist[k & 31].tadr,
               dma1_hist[k & 31].t0, dma1_hist[k & 31].t1, dma1_hist[k & 31].t2, dma1_hist[k & 31].t3, dma1_hist[k & 31].tte,
               (dma1_hist[k & 31].t0 >> 28) & 7, dma1_hist[k & 31].t0 & 0xFFFF);
}

static void walk_chain(int channel, uint32_t tadr, int tte)
{
    uint32_t asr[2], start = tadr, hist[24][3];
    int sp = 0;
    long guard = 0;
    static int long_reported;

    for (;;) {
        const uint32_t *tag = dma_ptr(tadr);
        uint32_t qwc = tag[0] & 0xFFFF, id = (tag[0] >> 28) & 7, addr = tag[1];
        uint32_t next;

        if (channel == 1) {
            dma1_hist[dma1_n & 31].tadr = tadr;
            dma1_hist[dma1_n & 31].t0 = tag[0];
            dma1_hist[dma1_n & 31].t1 = tag[1];
            dma1_hist[dma1_n & 31].start = start;
            dma1_hist[dma1_n & 31].t2 = tag[2];
            dma1_hist[dma1_n & 31].t3 = tag[3];
            dma1_hist[dma1_n & 31].tte = tte;
            dma1_n++;
        }
        if (guard < 24) {
            hist[guard][0] = tadr;
            hist[guard][1] = tag[0];
            hist[guard][2] = tag[1];
        }
        if (guard == 20000 && long_reported++ < 3) {
            int k;

            pc_log("DMA ch%d: chain from 0x%08x passed 20000 tags; first tags:", channel, start);
            for (k = 0; k < 24; k++)
                pc_log("  tag at 0x%08x: %08x %08x (id %u qwc %u)", hist[k][0], hist[k][1], hist[k][2],
                       (hist[k][1] >> 28) & 7, hist[k][1] & 0xFFFF);
        }
        if (++guard > 1000000) {
            pc_log("DMA ch%d: chain does not end (tag at 0x%08x)", channel, tadr);
            return;
        }
        if (tte && channel == 1)
            vif1_transfer(tag + 2, 2);
        switch (id) {
        case 0:     /* REFE */
            sink(channel, dma_ptr(addr), qwc);
            return;
        case 1:     /* CNT */
            sink(channel, tag + 4, qwc);
            tadr += 16 + qwc * 16;
            break;
        case 2:     /* NEXT */
            sink(channel, tag + 4, qwc);
            tadr = addr;
            break;
        case 3: case 4:     /* REF, REFS */
            sink(channel, dma_ptr(addr), qwc);
            tadr += 16;
            break;
        case 5:     /* CALL */
            sink(channel, tag + 4, qwc);
            next = tadr + 16 + qwc * 16;
            if (sp < 2)
                asr[sp++] = next;
            tadr = addr;
            break;
        case 6:     /* RET */
            sink(channel, tag + 4, qwc);
            if (sp == 0)
                return;
            tadr = asr[--sp];
            break;
        default:    /* END */
            sink(channel, tag + 4, qwc);
            return;
        }
        if ((tag[0] >> 31) & 1) {   /* IRQ with TIE: stop */
            /* the game does not use tag interrupts; keep going */
        }
        if (tadr & 0x80000000u)
            tadr = 0x80000000u | (tadr & 0x3FF0u);
    }
}

unsigned int pc_stat_dma[3];

void pc_gs_dma(int channel, uint32_t chcr, uint32_t madr, uint32_t qwc, uint32_t tadr)
{
    if (channel != 1 && channel != 2)
        return;     /* VIF0: the VU0 microprogram is native C (pc_vu0_micro.c) */
    pc_stat_dma[channel - 1]++;
    if (channel == 2 && getenv("XENO_PC_DMA_LOG")) {
        const uint64_t *t = dma_ptr(((chcr >> 2) & 3) == 1 ? tadr : madr);

        pc_log("dma2 %s chcr %08x madr %08x qwc %u tadr %08x | %016llx %016llx %016llx %016llx",
               ((chcr >> 2) & 3) == 1 ? "chain" : "normal", chcr, madr, qwc, tadr,
               (unsigned long long)t[0], (unsigned long long)t[1], (unsigned long long)t[2], (unsigned long long)t[3]);
    }
    if (((chcr >> 2) & 3) == 1)
        walk_chain(channel, tadr, (chcr >> 6) & 1);
    else
        sink(channel, dma_ptr(madr), qwc);
}

/* GIF draining the MFIFO ring [rbor, rbor+size) from tag `from` up to `to`. */
void pc_gs_mfifo(uint32_t rbor, uint32_t size, uint32_t from, uint32_t to)
{
    long guard = 0;

    pc_stat_dma[2]++;
    while (from != to && ++guard < 100000) {
        const uint32_t *tag = (const uint32_t *)(uintptr_t)from;
        uint32_t qwc = tag[0] & 0xFFFF, id = (tag[0] >> 28) & 7, i;

        from = rbor + ((from + 16 - rbor) % size);
        if (id == 3 || id == 4 || id == 0) {        /* REF/REFS/REFE: data elsewhere */
            gif_transfer(3, dma_ptr(tag[1]), qwc);
            if (id == 0)
                break;
            continue;
        }
        for (i = 0; i < qwc; i++) {                 /* CNT/END: data in the ring */
            gif_transfer(3, (const void *)(uintptr_t)from, 1);
            from = rbor + ((from + 16 - rbor) % size);
        }
        if (id == 7)
            break;
    }
}
