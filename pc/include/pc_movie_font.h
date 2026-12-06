#ifndef PC_MOVIE_FONT_H
#define PC_MOVIE_FONT_H

/* The game font emits its usual caption glyphs into a CPU mask, not the GS. */
int pc_movie_caption_prefix(char *dst);
int pc_font_movie_width(const char *line);
int pc_font_movie_draw(char *line, int x, int y);
void pc_movie_sub_glyph(const unsigned char *image, int plane, int u, int v,
                       int tw, int th, int x, int y, int w, int h, int outline);

#endif
