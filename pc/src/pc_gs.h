/*
 * PC port: the emulated PS2 graphics path, shared declarations.
 *
 *   DMAC (pc_ps2dma.c) -> VIF1 + VU1 (pc_vu1.c) -> GIF (pc_gs.c) -> GS (pc_gs.c)
 *   -> display (pc_video.c)
 *
 * All of it runs on the device thread (pc_device.c), which is also where the
 * PS2 hardware it replaces runs asynchronously to the EE.
 */
#ifndef PC_GS_H
#define PC_GS_H

#include <stdint.h>

/* GS local memory: 4 MiB, addressed in 32-bit words. */
#define GS_MEM_WORDS (1024 * 1024)
extern uint32_t gs_mem[GS_MEM_WORDS];

/* GIF: feed quadwords for one path (1 = VU1 XGKICK, 2 = VIF1 DIRECT, 3 = GIF DMA). */
void gif_transfer(int path, const void *qwords, uint32_t count);
/* Feeds a whole GIF packet from VU1 data memory starting at qword address addr. */
void gif_xgkick(const uint8_t *vu_mem, uint32_t addr);

/* GS general register write (A+D register numbers). */
void gs_write_reg(uint32_t reg, uint64_t value);
/* Waits until the rasterizer workers have drawn everything submitted. */
void gs_flush(void);
/* FBP the drawing context renders to (for the display readout). */
uint32_t gs_draw_fbp(void);

/* Pixel access in local memory by format (used by the display). */
void gs_read_rect32(uint32_t bp, uint32_t bw, uint32_t psm, int x0, int y0, int w, int h, uint32_t *out);
uint32_t gs_read_pixel32(uint32_t bp, uint32_t bw, uint32_t psm, int x, int y);

/* VIF1: process a stream of 32-bit words coming from DMA channel 1. */
void vif1_transfer(const uint32_t *words, uint32_t count);
void vif1_reset(void);

/* VU1 execution starting at instruction index pc (MSCAL imm). */
void vu1_exec(uint32_t pc);
uint8_t *vu1_data_mem(void);
uint8_t *vu1_code_mem(void);
extern uint32_t vu1_top, vu1_itop;

/* Display: called once per vsync with the GS privileged registers. */
void pc_video_present(void);
void pc_video_poll_input(void);

/* Rasterizer worker statistics (TSC cycles), see pc_gs.c worker_main. */
struct gs_wstat {
    unsigned long long idle, dep, barrier, feedback, ndep;
    char pad[24];
};
extern struct gs_wstat gs_wstat[32];
int gs_workers(void);

/* Statistics for the trace log. */
extern unsigned int gs_stat_prims, gs_stat_pixels, gs_stat_kicks;

#endif
