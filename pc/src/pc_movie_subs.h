#ifndef PC_MOVIE_SUBS_H
#define PC_MOVIE_SUBS_H

#include <stddef.h>
#include <stdint.h>

#define PC_MOVIE_SUB_W 512
#define PC_MOVIE_SUB_H 448

typedef struct { int x0, y0, x1, y1; } PcMovieBox;

/* The playback state belongs to the EE thread. */
int pc_movie_subs_start(const char *base);
void pc_movie_subs_draw(int frame, uint8_t *rgba, int w, int h);

PcMovieBox pc_movie_sub_box(PcMovieBox box, int text_width, int w, int h);
void pc_movie_sub_blur(uint8_t *rgba, int w, int h, PcMovieBox box, uint8_t *scratch);

#endif
