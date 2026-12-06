/* PC port: full-screen movies decoded by ffmpeg (pc_movie.c). */
#ifndef PC_MOVIE_H
#define PC_MOVIE_H

#include <stdint.h>

struct SDL_Renderer;

int pc_movie_open(const char *name, unsigned int lbn, int size);   /* EE: xglMpeg2Open */
int pc_movie_play(int *frame);                                     /* EE: xglMpeg2Play, 1 = finished */
void pc_movie_close(void);                                         /* EE: xglMpeg2Close */
void pc_movie_pause(int paused);                                   /* EE: story pause menu */
void pc_movie_mix(int16_t *out, int n);                            /* IOP: add movie sound to the mix */
int pc_movie_present(struct SDL_Renderer *ren);                    /* window: 1 = drew the movie */
int pc_movie_take(void (*upload)(const uint8_t *, int, int), double *aspect);   /* window, GL: 1 = a movie plays */
int pc_movie_ps2_frame(uint8_t *dst, int w, int h);                /* EE: frame as IPU macroblocks */
/* EE: frame `index` of an in-memory "ipum" texture movie as w*h RGBA, or NULL (xglMoviePlay) */
const uint8_t *pc_ipum_frame(const void *src, int size, int w, int h, int frames, int index);

#endif
