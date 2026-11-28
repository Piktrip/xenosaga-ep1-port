#ifndef PC_FBIMG_H
#define PC_FBIMG_H

#include <stdint.h>

/* Full-screen image replacements (pc_fbimg.c): pictures the game uploads
 * whole into the displayed frame buffer (the title screen) swapped for files
 * from mods/Replacements/screens/<hash>*.png. */
typedef struct PcFbImg {
    int w, h;               /* the uploaded rectangle, GS pixels */
    uint32_t *lo;           /* w * h pixels for GS memory (0 outside the picture) */
    const uint8_t *hd;      /* the file at its own size, RGBA, top row first */
    int hw, hh;
    int x0, x1;             /* columns of the rectangle the picture covers */
    uint32_t alpha;         /* the game's alpha for it (0..255) */
    unsigned int serial;    /* unique per picture */
} PcFbImg;

/* Any replacement files at all (scanned once). */
int pc_fbimg_any(void);

/* px: the uploaded w x h pixels as 32-bit values (24-bit formats: alpha 0).
 * Returns the replacement for the current mode (16:9 pictures in widescreen,
 * 4:3 ones in either, pillarboxed in widescreen) or NULL. With
 * XENO_PC_SCREEN_DUMP=<dir>, each new picture is also saved there as
 * <hash>.png. Thread-safe; the first use of a file decodes it (ffmpeg). */
const PcFbImg *pc_fbimg_lookup(const uint32_t *px, int w, int h, int widescreen);

/* Writes w x h RGBA pixels to a PNG (an ffmpeg process). 1 if it worked. */
int pc_fbimg_save_png(const char *path, const uint8_t *rgba, int w, int h);

#endif
