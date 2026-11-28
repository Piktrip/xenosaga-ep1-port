/*
 * PC port: GS (libgraph), VIF1 packet building (libvifpk), MPEG and IPU.
 *
 * Step-2 stubs. The game builds DMA/VIF/GIF packets in its packet buffers
 * (0x00C00000..0x01000000, mapped by pc_memory.c) and kicks them to VU1/GS;
 * step 3 interprets those packets (or the xgl layer above them) with an
 * OpenGL/SDL backend. sceVif1PkReserve hands out space from the packet so
 * callers that fill reserved words do not write through NULL.
 */
#include <sched.h>
#include <time.h>

#include "pc_platform.h"

/* ---- libgraph: translated from the retail MAIN (0x00209410..0x0020A6C4) ---- */
#define REG32(a) (*(volatile uint32_t *)(uintptr_t)(a))
#define REG64(a) (*(volatile uint64_t *)(uintptr_t)(a))

static struct { short interlace, omode, ffmode, version; } pc_gparam = { 1, 2, 0, 2 };

short *sceGsGetGParam(void) { return &pc_gparam.interlace; }

/* set by sceGsResetGraph, applied by the device thread (pc_device.c) */
volatile int pc_gif_reset_request;

int sceGsResetGraph(int mode, int interlace, int omode, int ffmode)
{
    /* both modes reset the GIF: a half-sent packet on any path is dropped */
    __atomic_store_n(&pc_gif_reset_request, 1, __ATOMIC_RELEASE);
    if (mode == 0) {
        pc_gparam.interlace = (short)interlace;
        pc_gparam.omode = (short)omode;
        pc_gparam.ffmode = (short)ffmode;
        pc_gparam.version = 2;      /* not the first GS revision: PutDispEnv uses circuit 2 */
        REG64(0x12000020) = (uint64_t)(interlace ? (ffmode ? 3 : 1) : 2);
    }
    return 0;
}

void sceGsResetPath(void) { }

void sceGsSetDefDispEnv(uint64_t *env, short psm, short w, short h, short dx, short dy)
{
    int magh;
    uint64_t dxv, dyv, dh;

    env[0] = 0x66;
    env[1] = pc_gparam.interlace == 0 ? 2 : pc_gparam.ffmode ? 3 : 1;
    env[2] = ((uint64_t)(psm & 0xF) << 15) | ((uint64_t)(((w + 63) >> 6) & 0x3F) << 9);
    if (pc_gparam.omode != 2 && pc_gparam.omode != 3) {
        printf("sceGsSetDefDispEnv: unsupported video mode\n");
        env[4] = 0;
        return;
    }
    magh = (w + 0x9FF) / w;
    dxv = (uint64_t)((dx * magh + (pc_gparam.omode == 2 ? 0x27C : 0x290)) & 0xFFF);
    if (pc_gparam.interlace == 1) {
        dyv = (uint64_t)((dy + (pc_gparam.omode == 2 ? 0x32 : 0x48)) & 0xFFF);
        dh = pc_gparam.ffmode ? (uint64_t)(h * 2 - 1) : (uint64_t)(h - 1);
    } else {
        dyv = (uint64_t)((dy + (pc_gparam.omode == 2 ? 0x19 : 0x24)) & 0xFFF);
        dh = (uint64_t)(h - 1);
    }
    env[3] = dxv | (dyv << 12) | ((uint64_t)(magh - 1) << 23) | ((uint64_t)(magh * w - 1) << 32) | (dh << 44);
    env[4] = 0;
}

void sceGsPutDispEnv(const uint64_t *env)
{
    if (pc_gparam.version == 1) {
        REG64(0x12000000) = env[0];
        REG64(0x12000070) = env[2];
        REG64(0x12000080) = env[3];
        REG64(0x120000C0) = env[4];
    } else {
        REG64(0x12000000) = env[0];
        REG64(0x12000020) = env[1];
        REG64(0x12000090) = env[2];
        REG64(0x120000A0) = env[3];
        REG64(0x120000E0) = env[4];
    }
}

#include <time.h>

/* Waits for GIF DMA to finish; the device thread completes it asynchronously,
 * so allow it a few seconds of wall time (a slow frame) before giving up. */
static int gif_dma_wait(void)
{
    struct timespec t0, t;

    if (!(REG32(0x1000A000) & 0x100))
        return 0;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    while (REG32(0x1000A000) & 0x100) {
        clock_gettime(CLOCK_MONOTONIC, &t);
        if (t.tv_sec - t0.tv_sec > 5)
            return -1;
    }
    return 0;
}

static void gif_dma_normal(const void *data, uint32_t qwc)
{
    uint32_t a = (uint32_t)(uintptr_t)data;

    gif_dma_wait();
    REG32(0x1000A020) = qwc;
    REG32(0x1000A010) = (a & 0x70000000u) == 0x70000000u ? ((a & 0x0FFFFFFFu) | 0x80000000u) : (a & 0x0FFFFFFFu);
    REG32(0x1000A000) = 0x101;
}

int sceGsPutDrawEnv(const uint64_t *env)
{
    if (gif_dma_wait() < 0) {
        printf("sceGsPutDrawEnv: DMA Ch.2 does not terminate\n");
        return -1;
    }
    gif_dma_normal(env, (uint32_t)(env[0] & 0x7FFF) + 1);
    return 0;
}

/*
 * Waits until the VIF1 and GIF DMA channels are idle. It must not give up:
 * the render loop follows it with sceGsResetGraph and rebuilds the packets it
 * just sent, so returning while the device thread is still walking them cut
 * frames short and fed it rewritten packets (black bands in heavy scenes,
 * VIF unpacks through garbage pointers). On the PS2 the hardware always
 * finishes in time; here a busy GS can take longer, so spin briefly, then
 * yield the CPU to the threads doing the work, and only report long waits.
 */
/* Waits until no graphics DMA is in flight (VIF1/GIF CHCR.STR clear: the
 * chain has been consumed; GIF data is copied into the GS queue). On the PS2
 * a frame's DMA finishes within milliseconds, long before a disc load can
 * overwrite what it reads; here the device thread can still be walking the
 * last frame's chain while the game thread loads the next map over the
 * packets it points at (garbage VIF commands, runaway VU1 programs, a crash
 * at the real-combat transition). Loads call this before writing. */
void pc_dma_quiesce(void)
{
    extern int sceGsSyncPath(int, unsigned int);

    sceGsSyncPath(0, 0);
}

int sceGsSyncPath(int mode, unsigned int timeout)
{
    struct timespec t0, t;
    long n = 0;
    int reported = 0;

    (void)timeout;
    if (mode)
        return (REG32(0x10009000) | REG32(0x1000A000)) & 0x100 ? 1 : 0;
    while ((REG32(0x10009000) | REG32(0x1000A000)) & 0x100) {
        if (++n < 4000) {
            __builtin_ia32_pause();
            continue;
        }
        if (n == 4000)
            clock_gettime(CLOCK_MONOTONIC, &t0);
        sched_yield();
        if ((n & 1023) == 0) {
            clock_gettime(CLOCK_MONOTONIC, &t);
            if (t.tv_sec - t0.tv_sec >= 5 * (reported + 1)) {
                reported++;
                pc_log("sceGsSyncPath: DMA still busy after %d s (VIF1 chcr %08x, GIF chcr %08x)",
                       5 * reported, REG32(0x10009000), REG32(0x1000A000));
            }
        }
    }
    return 0;
}

/* sceGsStoreImage (GS local -> host). On the PS2 SetDef builds the transfer
 * packet in image and Exec runs it through the reversed VIF1/GIF FIFO; here
 * image only keeps the rectangle (the real structure is larger than this),
 * and Exec reads it out of gs_mem once the device thread has brought that up
 * to date. The save screen JPEG-encodes its thumbnail this way: with the
 * old stub it encoded whatever was in the staging buffer. */
typedef struct {
    uint32_t magic;
    short bp, bw, psm, x, y, w, h;
} PcStoreImage;
#define PC_STORE_IMAGE_MAGIC 0x53544F52u    /* "STOR" */

int pc_gs_mem_sync(void);
uint32_t gs_read_pixel32(uint32_t bp, uint32_t bw, uint32_t psm, int x, int y);

int sceGsSetDefStoreImage(void *image, short bp, short bw, short psm, short x, short y, short w, short h)
{
    PcStoreImage *si = (PcStoreImage *)image;

    si->magic = PC_STORE_IMAGE_MAGIC;
    si->bp = bp;
    si->bw = bw;
    si->psm = psm;
    si->x = x;
    si->y = y;
    si->w = w;
    si->h = h;
    return 0;
}

/* sceGsLoadImage (see sceGsSetDefLoadImage): 6 qwords of setup, then the IMAGE data */
int sceGsExecLoadImage(uint64_t *image, const void *data)
{
    uint32_t qwc = (uint32_t)(image[10] & 0x7FFF);

    gif_dma_normal(image, 6);
    gif_dma_normal(data, qwc);
    gif_dma_wait();
    return 0;
}


int sceGsExecStoreImage(void *image, void *data)
{
    const PcStoreImage *si = (const PcStoreImage *)image;
    uint8_t *out = (uint8_t *)data;
    int x, y;

    if (si->magic != PC_STORE_IMAGE_MAGIC)
        return -1;
    sceGsSyncPath(0, 0);                /* everything sent is with the GS */
    if (pc_gs_mem_sync() < 0)
        pc_log("sceGsExecStoreImage: GS memory sync timed out");
    for (y = 0; y < si->h; y++) {
        for (x = 0; x < si->w; x++) {
            uint32_t v = gs_read_pixel32((uint32_t)si->bp, (uint32_t)si->bw, (uint32_t)si->psm, si->x + x, si->y + y);

            switch (si->psm) {
            case 0x00:                  /* PSMCT32 */
                memcpy(out, &v, 4);
                out += 4;
                break;
            case 0x01:                  /* PSMCT24 */
                out[0] = (uint8_t)v;
                out[1] = (uint8_t)(v >> 8);
                out[2] = (uint8_t)(v >> 16);
                out += 3;
                break;
            case 0x02: case 0x0A: {     /* PSMCT16(S): back to 1-5-5-5 */
                uint16_t c = (uint16_t)(((v >> 3) & 31) | (((v >> 11) & 31) << 5) | (((v >> 19) & 31) << 10) | ((v >> 16) & 0x8000));

                memcpy(out, &c, 2);
                out += 2;
                break;
            }
            case 0x13:                  /* PSMT8 */
                *out++ = (uint8_t)v;
                break;
            default: {
                static int warned;

                if (!warned++)
                    pc_log("sceGsExecStoreImage: psm %x not handled", (unsigned)si->psm);
                return -1;
            }
            }
        }
    }
    return 0;
}

/* ---- libmpeg / libipu (FMVs) ---- */
void sceMpegInit(void) { PC_STUB("mpeg"); }
void sceMpegCreate(void *mpeg, void *work, int size) { (void)mpeg; (void)work; (void)size; PC_STUB("mpeg"); }
void sceMpegDelete(void *mpeg) { (void)mpeg; PC_STUB("mpeg"); }
void sceMpegReset(void *mpeg) { (void)mpeg; PC_STUB("mpeg"); }
void sceMpegAddCallback(void *mpeg, int type, int (*cb)(), void *arg) { (void)mpeg; (void)type; (void)cb; (void)arg; PC_STUB("mpeg"); }
void sceMpegAddStrCallback(void *mpeg, int stream, int ch, int (*cb)(), void *arg)
{ (void)mpeg; (void)stream; (void)ch; (void)cb; (void)arg; PC_STUB("mpeg"); }
int sceMpegDemuxPss(void *mpeg, unsigned char *src, int size) { (void)mpeg; (void)src; PC_STUB("mpeg"); return size; }
int sceMpegGetPicture(void *mpeg, unsigned char *dst, int size) { (void)mpeg; (void)dst; (void)size; PC_STUB("mpeg"); return -1; }
int sceMpegIsEnd(void *mpeg) { (void)mpeg; return 1; }
int sceIpuInit(void) { PC_STUB("ipu"); return 0; }
int sceIpuSync(int mode, int timeout) { (void)mode; (void)timeout; return 0; }
