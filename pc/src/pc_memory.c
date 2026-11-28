/*
 * PC port: the PS2 address windows the game uses as absolute addresses.
 *
 * The game code computes or hard-codes PS2 addresses (documentation/
 * architecture/memory.md): thread stacks at 0x001E5000..0x001F8000, the work
 * area 0x00A80000..0x00C00000, the packet buffers 0x00C00000..0x01000000,
 * upper memory 0x01000000..0x02000000 (EE_RAM_END), the scratchpad at
 * 0x70000000 (SCRATCHPAD_BASE, ~330 uses) and VU0 data memory at 0x11004000
 * (matrix stack, frustum planes). The xgl layer also programs EE hardware
 * registers directly from C (DMAC channels and D_STAT in xgl_dma.c, timer 0,
 * IPU, GIF/VIF status, GS DISPFB2/DISPLAY2/CSR); those pages are mapped as
 * plain memory for now, so writes land and reads return what was written --
 * a DMA started there never completes (CHCR.STR stays set) until step 3
 * emulates the DMAC/GIF/VIF/GS behind them. Instead of rewriting those sites, the PC
 * executable (32-bit, non-PIE, loaded at 0x08048000) maps the same windows at
 * the same addresses before main() runs.
 */
#include <errno.h>
#include <sys/mman.h>

#include "pc_platform.h"

#ifndef MAP_FIXED_NOREPLACE
#define MAP_FIXED_NOREPLACE 0x100000
#endif

static const struct {
    uintptr_t base;
    size_t size;
    const char *what;
} pc_windows[] = {
    { 0x00100000u, 0x01F00000u, "EE RAM window 0x00100000-0x02000000" },
    { 0x10000000u, 0x00010000u, "EE hardware registers (timers, IPU, GIF, VIF, DMAC) - plain RAM" },
    { 0x11000000u, 0x00010000u, "VU0/VU1 micro and data memory" },
    { 0x12000000u, 0x00002000u, "GS privileged registers - plain RAM" },
    { 0x70000000u, 0x00004000u, "scratchpad" },
};

__attribute__((constructor(101))) static void pc_memory_init(void)
{
    size_t i;

    for (i = 0; i < sizeof(pc_windows) / sizeof(pc_windows[0]); i++) {
        void *want = (void *)pc_windows[i].base;
        void *got = mmap(want, pc_windows[i].size, PROT_READ | PROT_WRITE,
                         MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);

        if (got != want) {
            fprintf(stderr, "[pc] cannot map %s at %p (%s)\n", pc_windows[i].what, want,
                    got == MAP_FAILED ? strerror(errno) : "placed elsewhere");
            if (got != MAP_FAILED)
                munmap(got, pc_windows[i].size);
        }
    }
}
