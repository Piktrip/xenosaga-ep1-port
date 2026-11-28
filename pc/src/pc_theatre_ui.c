/*
 * Event Theatre screen: a 1280x720 picture drawn here and shown through the
 * full-screen movie path (pc_movie_take / pc_movie_present), so it is sharp
 * and 16:9 whatever the game's own resolution. The title screen (title.c)
 * keeps running underneath and passes the pad to pc_theatre_ui_frame.
 *
 * Left: the scenes, under chapter headings in story order (or sorted by
 * length or name), filtered to all / in-game / pre-rendered. Right: the
 * highlighted scene's preview picture and its details. Previews come from
 * theatre.pak (pc/tools/theatre_previews.py): one 384x216 JPEG per scene.
 *
 * Buttons: Up/Down move, L1/R1 previous/next chapter, L2/R2 filter, Select
 * sort, Triangle subtitles, Circle play, Square play all from here, Cross
 * back. L1+R1+Select shows every scene / only the unlocked ones.
 */
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <SDL2/SDL.h>

#define STBI_ONLY_JPEG
#define STBI_NO_STDIO
#define STB_IMAGE_STATIC
#define STB_IMAGE_IMPLEMENTATION
#include "stb_image.h"

void pc_log(const char *fmt, ...);
int pc_theatre_count(void);
const char *pc_theatre_title(int i);
int pc_theatre_secs(int i);
int pc_theatre_kind(int i);
int pc_theatre_chapter(int i);
int pc_theatre_unlocked(int i);
int pc_theatre_subs_pref(void);
void pc_theatre_set_subs_pref(int on);
int pc_theatre_show_all(void);
void pc_theatre_toggle_show_all(void);
void pc_theatre_key(int i, char *out, size_t n);
void pc_theatre_play_all(const int *list, int n);

typedef struct {
    const unsigned char *px;
    int w;
    const short (*g)[6];    /* x, y, w, h, x offset, advance * 16 */
    int asc, line;
} ThFont;
#include "pc_theatre_font.inc"

#define UW 1280
#define UH 720
#define PW 384
#define PH 216
#define ELLIPSIS '\001'

enum { PAD_L2 = 0x1, PAD_R2 = 0x2, PAD_L1 = 0x4, PAD_R1 = 0x8, PAD_TRI = 0x10, PAD_CIRCLE = 0x20,
       PAD_CROSS = 0x40, PAD_SQUARE = 0x80, PAD_SELECT = 0x100, PAD_START = 0x800,
       PAD_UP = 0x1000, PAD_DOWN = 0x4000 };

/* ---- presentation (read by the movie path on the window / present thread) ---- */

static uint8_t canvas[UW * UH * 4];
static uint8_t shown[UW * UH * 4];
static pthread_mutex_t ui_lock = PTHREAD_MUTEX_INITIALIZER;
static int ui_on, ui_dirty;
static SDL_Texture *ui_tex;

int pc_theatre_ui_take(void (*upload)(const uint8_t *rgba, int w, int h), double *aspect)
{
    int on;

    pthread_mutex_lock(&ui_lock);
    on = ui_on;
    if (on && ui_dirty) {
        upload(shown, UW, UH);
        ui_dirty = 0;
    }
    pthread_mutex_unlock(&ui_lock);
    if (on)
        *aspect = 16.0 / 9.0;
    return on;
}

int pc_theatre_ui_present(SDL_Renderer *ren)
{
    int ow, oh, w, h;
    SDL_Rect dst;

    pthread_mutex_lock(&ui_lock);
    if (!ui_on) {
        pthread_mutex_unlock(&ui_lock);
        return 0;
    }
    if (!ui_tex) {
        ui_tex = SDL_CreateTexture(ren, SDL_PIXELFORMAT_ABGR8888, SDL_TEXTUREACCESS_STREAMING, UW, UH);
        ui_dirty = 1;
    }
    if (ui_dirty && ui_tex) {
        SDL_UpdateTexture(ui_tex, NULL, shown, UW * 4);
        ui_dirty = 0;
    }
    pthread_mutex_unlock(&ui_lock);
    SDL_GetRendererOutputSize(ren, &ow, &oh);
    w = ow;
    h = ow * 9 / 16;
    if (h > oh) {
        h = oh;
        w = oh * 16 / 9;
    }
    dst.x = (ow - w) / 2;
    dst.y = (oh - h) / 2;
    dst.w = w;
    dst.h = h;
    SDL_SetRenderDrawColor(ren, 0, 0, 0, 255);
    SDL_RenderClear(ren);
    SDL_RenderCopy(ren, ui_tex, NULL, &dst);
    return 1;
}

static void publish(void)
{
    const char *dump = getenv("XENO_PC_THEATRE_SHOT");

    pthread_mutex_lock(&ui_lock);
    memcpy(shown, canvas, sizeof(shown));
    ui_on = 1;
    ui_dirty = 1;
    pthread_mutex_unlock(&ui_lock);
    if (dump && *dump) {                    /* test tool: the screen as a PPM */
        FILE *f = fopen(dump, "wb");

        if (f) {
            fprintf(f, "P6\n%d %d\n255\n", UW, UH);
            for (int i = 0; i < UW * UH; i++)
                fwrite(canvas + 4 * i, 1, 3, f);
            fclose(f);
        }
    }
}

/* ---- drawing ---- */

typedef struct { uint8_t r, g, b; } Rgb;
static const Rgb C_TEXT = { 232, 240, 250 }, C_DIM = { 128, 156, 190 }, C_CYAN = { 80, 210, 255 },
                 C_AMBER = { 255, 190, 90 }, C_TEAL = { 90, 230, 190 }, C_LINE = { 46, 96, 150 };

static void blend(int x, int y, Rgb c, int a)
{
    uint8_t *p;

    if ((unsigned)x >= UW || (unsigned)y >= UH || a <= 0)
        return;
    p = canvas + 4 * (y * UW + x);
    if (a >= 255) {
        p[0] = c.r, p[1] = c.g, p[2] = c.b;
        return;
    }
    p[0] += (c.r - p[0]) * a / 255;
    p[1] += (c.g - p[1]) * a / 255;
    p[2] += (c.b - p[2]) * a / 255;
}

static void rect(int x, int y, int w, int h, Rgb c, int a)
{
    for (int j = y; j < y + h; j++)
        for (int i = x; i < x + w; i++)
            blend(i, j, c, a);
}

static void frame(int x, int y, int w, int h, Rgb c, int a)
{
    rect(x, y, w, 1, c, a);
    rect(x, y + h - 1, w, 1, c, a);
    rect(x, y, 1, h, c, a);
    rect(x + w - 1, y, 1, h, c, a);
}

/* corner brackets around a box, the U.M.N. window look */
static void brackets(int x, int y, int w, int h, int len, Rgb c, int a)
{
    rect(x - 3, y - 3, len, 2, c, a), rect(x - 3, y - 3, 2, len, c, a);
    rect(x + w + 1 - len, y - 3, len, 2, c, a), rect(x + w + 1, y - 3, 2, len, c, a);
    rect(x - 3, y + h + 1, len, 2, c, a), rect(x - 3, y + h + 3 - len, 2, len, c, a);
    rect(x + w + 1 - len, y + h + 1, len, 2, c, a), rect(x + w + 1, y + h + 3 - len, 2, len, c, a);
}

static int glyph_of(unsigned char ch)
{
    if (ch == (unsigned char)ELLIPSIS)
        return 95;
    if (ch < 32 || ch > 126)
        return '?' - 32;
    return ch - 32;
}

static int text_width(const ThFont *f, const char *s)
{
    int w = 0;

    while (*s)
        w += f->g[glyph_of((unsigned char)*s++)][5];
    return w / 16;
}

/* Draws s with its top at y; cut with an ellipsis at maxw pixels (0: no cut).
 * Returns the width drawn. */
static int text(const ThFont *f, int x, int y, const char *s, Rgb c, int a, int maxw)
{
    char buf[256];
    int pen = x * 16;

    if (maxw > 0 && text_width(f, s) > maxw) {
        int n = 0, ew = f->g[95][5] / 16;

        while (s[n] && n < 250) {
            buf[n] = s[n];
            buf[n + 1] = 0;
            if (text_width(f, buf) + ew > maxw)
                break;
            n++;
        }
        while (n > 0 && buf[n - 1] == ' ')
            n--;
        buf[n] = ELLIPSIS;
        buf[n + 1] = 0;
        s = buf;
    }
    for (; *s; s++) {
        const short *g = f->g[glyph_of((unsigned char)*s)];
        int gx = pen / 16 + g[4];

        for (int j = 0; j < g[3]; j++)
            for (int i = 0; i < g[2]; i++) {
                int v = f->px[(g[1] + j) * f->w + g[0] + i];

                if (v)
                    blend(gx + i, y + j, c, v * a / 255);
            }
        pen += g[5];
    }
    return pen / 16 - x;
}

/* letter-spaced capitals (headings) */
static int text_spaced(const ThFont *f, int x, int y, const char *s, Rgb c, int a, int space)
{
    char one[2] = { 0, 0 };
    int x0 = x;

    for (; *s; s++) {
        one[0] = *s;
        x += text(f, x, y, one, c, a, 0) + space;
    }
    return x - x0 - space;
}

/* anti-aliased shapes for the pad buttons, d = disc distance helpers */
static void ring(int cx, int cy, float r, float th, Rgb c)
{
    for (int y = cy - (int)r - 2; y <= cy + (int)r + 2; y++)
        for (int x = cx - (int)r - 2; x <= cx + (int)r + 2; x++) {
            float dx = x - cx, dy = y - cy, d = SDL_sqrtf(dx * dx + dy * dy);
            float cov = th / 2 + 0.5f - SDL_fabsf(d - r);

            if (cov > 0)
                blend(x, y, c, (int)(255 * (cov > 1 ? 1 : cov)));
        }
}

static void seg(float x0, float y0, float x1, float y1, float th, Rgb c)
{
    int minx = (int)SDL_floorf(SDL_min(x0, x1) - th), maxx = (int)SDL_ceilf(SDL_max(x0, x1) + th);
    int miny = (int)SDL_floorf(SDL_min(y0, y1) - th), maxy = (int)SDL_ceilf(SDL_max(y0, y1) + th);
    float vx = x1 - x0, vy = y1 - y0, len2 = vx * vx + vy * vy;

    for (int y = miny; y <= maxy; y++)
        for (int x = minx; x <= maxx; x++) {
            float t = ((x - x0) * vx + (y - y0) * vy) / len2, px, py, d, cov;

            t = t < 0 ? 0 : t > 1 ? 1 : t;
            px = x0 + t * vx - x;
            py = y0 + t * vy - y;
            d = SDL_sqrtf(px * px + py * py);
            cov = th / 2 + 0.5f - d;
            if (cov > 0)
                blend(x, y, c, (int)(255 * (cov > 1 ? 1 : cov)));
        }
}

static const Rgb B_CIRCLE = { 255, 110, 120 }, B_CROSS = { 120, 170, 255 }, B_TRI = { 90, 230, 190 },
                 B_SQUARE = { 240, 140, 230 }, B_GREY = { 200, 210, 225 };

/* a button symbol centred at (cx, cy); returns its width */
static int button(int kind, int cx, int cy)
{
    switch (kind) {
    case 'O': ring(cx, cy, 7, 2.2f, B_CIRCLE); return 18;
    case 'X': seg(cx - 6, cy - 6, cx + 6, cy + 6, 2.4f, B_CROSS); seg(cx - 6, cy + 6, cx + 6, cy - 6, 2.4f, B_CROSS); return 18;
    case 'T': seg(cx, cy - 7, cx - 7, cy + 5, 2.2f, B_TRI); seg(cx - 7, cy + 5, cx + 7, cy + 5, 2.2f, B_TRI);
              seg(cx + 7, cy + 5, cx, cy - 7, 2.2f, B_TRI); return 18;
    case 'S': seg(cx - 6, cy - 6, cx + 6, cy - 6, 2.2f, B_SQUARE); seg(cx + 6, cy - 6, cx + 6, cy + 6, 2.2f, B_SQUARE);
              seg(cx + 6, cy + 6, cx - 6, cy + 6, 2.2f, B_SQUARE); seg(cx - 6, cy + 6, cx - 6, cy - 6, 2.2f, B_SQUARE); return 18;
    }
    return 0;
}

/* a key-cap label such as "L1/R1" or "SELECT" */
static int keycap(int x, int cy, const char *label)
{
    int w = text_width(&font_small, label) + 12;

    rect(x, cy - 10, w, 20, B_GREY, 34);
    frame(x, cy - 10, w, 20, B_GREY, 110);
    text(&font_small, x + 6, cy - 13, label, B_GREY, 230, 0);
    return w;
}

/* ---- previews ---- */

static unsigned char *pak;
static long pak_size;
static int pak_tried;

static void pak_load(void)
{
    char exe[1024], path[1200];
    const char *cands[4];
    ssize_t n;
    int k = 0;

    pak_tried = 1;
    if (getenv("XENO_PC_THEATRE_PAK"))
        cands[k++] = getenv("XENO_PC_THEATRE_PAK");
    n = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
    if (n > 0) {
        exe[n] = 0;
        *strrchr(exe, '/') = 0;
        snprintf(path, sizeof(path), "%s/../share/xenosaga-pc/theatre.pak", exe);
        cands[k++] = strdup(path);
        snprintf(path, sizeof(path), "%s/theatre.pak", exe);
        cands[k++] = strdup(path);
    }
    cands[k++] = "pc/data/theatre.pak";
    for (int i = 0; i < k; i++) {
        FILE *f = fopen(cands[i], "rb");

        if (!f)
            continue;
        fseek(f, 0, SEEK_END);
        pak_size = ftell(f);
        fseek(f, 0, SEEK_SET);
        pak = malloc(pak_size);
        if (fread(pak, 1, pak_size, f) != (size_t)pak_size || memcmp(pak, "XTPV", 4)) {
            free(pak);
            pak = 0;
        }
        fclose(f);
        if (pak) {
            pc_log("event theatre: previews from %s", cands[i]);
            return;
        }
    }
    pc_log("event theatre: no theatre.pak, previews off");
}

/* The preview of scene i as PWxPH RGB, or 0. Keeps the last few decoded. */
static const unsigned char *preview(int i)
{
    static struct { int scene; unsigned char *rgb; } cache[8];
    static int next;
    char key[32];
    unsigned int count;

    for (int k = 0; k < 8; k++)
        if (cache[k].rgb && cache[k].scene == i)
            return cache[k].rgb;
    if (!pak_tried)
        pak_load();
    if (!pak)
        return 0;
    pc_theatre_key(i, key, sizeof(key));
    memcpy(&count, pak + 4, 4);
    for (unsigned int e = 0; e < count; e++) {
        const unsigned char *ent = pak + 8 + e * 24;
        unsigned int off, size;
        int w, h, ch;
        unsigned char *rgb;

        if (strncmp((const char *)ent, key, 16))
            continue;
        memcpy(&off, ent + 16, 4);
        memcpy(&size, ent + 20, 4);
        rgb = stbi_load_from_memory(pak + off, (int)size, &w, &h, &ch, 3);
        if (!rgb || w != PW || h != PH) {
            stbi_image_free(rgb);
            return 0;
        }
        stbi_image_free(cache[next].rgb);
        cache[next].scene = i;
        cache[next].rgb = rgb;
        next = (next + 1) % 8;
        return rgb;
    }
    return 0;
}

/* bilinear blit of a PWxPH picture into (x, y, w, h), times `light`/256 */
static void blit(const unsigned char *img, int x, int y, int w, int h, int light)
{
    for (int j = 0; j < h; j++) {
        float sy = (j + 0.5f) * PH / h - 0.5f;
        int y0 = sy < 0 ? 0 : (int)sy, y1 = y0 + 1 < PH ? y0 + 1 : y0;
        float fy = sy - (int)sy;

        if (sy < 0)
            fy = 0;
        for (int i = 0; i < w; i++) {
            float sx = (i + 0.5f) * PW / w - 0.5f;
            int x0 = sx < 0 ? 0 : (int)sx, x1 = x0 + 1 < PW ? x0 + 1 : x0;
            float fx = sx < 0 ? 0 : sx - (int)sx;
            uint8_t *p = canvas + 4 * ((y + j) * UW + x + i);

            if ((unsigned)(x + i) >= UW || (unsigned)(y + j) >= UH)
                continue;
            for (int c = 0; c < 3; c++) {
                float a = img[(y0 * PW + x0) * 3 + c] * (1 - fx) + img[(y0 * PW + x1) * 3 + c] * fx;
                float b = img[(y1 * PW + x0) * 3 + c] * (1 - fx) + img[(y1 * PW + x1) * 3 + c] * fx;
                int v = (int)((a * (1 - fy) + b * fy) * light / 256);

                p[c] = v > 255 ? 255 : v;
            }
        }
    }
}

/* ---- the list ---- */

enum { FILTER_ALL, FILTER_GAME, FILTER_MOVIE };
enum { SORT_STORY, SORT_LENGTH, SORT_NAME };
static const char *const filter_names[] = { "ALL", "IN-GAME", "PRE-RENDERED" };
static const char *const sort_names[] = { "Story order", "Length", "Name" };

typedef struct { int scene; int chapter; } Row;    /* scene -1: chapter heading */
static Row rows[512];
static int nrows, cursor_row, top_row, filter, sort_mode;

#define LIST_X 40
#define LIST_Y 112
#define LIST_W 600
#define ROW_H 33
#define LIST_ROWS 16

static int cmp_scene;
static int by_sort(const void *a, const void *b)
{
    int x = *(const int *)a, y = *(const int *)b;

    if (cmp_scene == SORT_LENGTH && pc_theatre_secs(x) != pc_theatre_secs(y))
        return pc_theatre_secs(y) - pc_theatre_secs(x);
    if (cmp_scene == SORT_NAME) {
        int c = strcasecmp(pc_theatre_title(x), pc_theatre_title(y));

        if (c)
            return c;
    }
    return x - y;
}

static void build_rows(int keep_scene)
{
    int list[512], n = 0, last_chapter = -1;

    for (int i = 0; i < pc_theatre_count(); i++) {
        if (filter == FILTER_GAME && pc_theatre_kind(i) != 0)
            continue;
        if (filter == FILTER_MOVIE && pc_theatre_kind(i) != 1)
            continue;
        list[n++] = i;
    }
    cmp_scene = sort_mode;
    qsort(list, n, sizeof(int), by_sort);
    nrows = 0;
    for (int k = 0; k < n; k++) {
        int ch = pc_theatre_chapter(list[k]);

        if (sort_mode == SORT_STORY && ch != last_chapter) {
            rows[nrows].scene = -1;
            rows[nrows++].chapter = ch;
            last_chapter = ch;
        }
        rows[nrows].scene = list[k];
        rows[nrows++].chapter = ch;
    }
    cursor_row = -1;
    for (int r = 0; r < nrows; r++)
        if (rows[r].scene >= 0 && (cursor_row < 0 || rows[r].scene == keep_scene)) {
            cursor_row = r;
            if (rows[r].scene == keep_scene)
                break;
        }
}

static int selected(void)
{
    return cursor_row >= 0 ? rows[cursor_row].scene : -1;
}

static void move_cursor(int dir)
{
    int r = cursor_row;

    do {
        r += dir;
    } while (r >= 0 && r < nrows && rows[r].scene < 0);
    if (r >= 0 && r < nrows)
        cursor_row = r;
}

/* first scene of the previous / next chapter (a page in the other sorts) */
static void move_chapter(int dir)
{
    int r = cursor_row, ch = rows[cursor_row].chapter, first;

    if (sort_mode != SORT_STORY) {
        for (int k = 0; k < LIST_ROWS; k++)
            move_cursor(dir);
        return;
    }
    while (r > 0 && rows[r - 1].chapter == ch)
        r--;                                /* this chapter's heading */
    first = rows[r].scene < 0 ? r + 1 : r;
    if (dir < 0) {
        if (cursor_row != first) {
            cursor_row = first;             /* to this chapter's start first */
            return;
        }
        if (r == 0)
            return;
        r--;
        while (r > 0 && rows[r - 1].chapter == rows[r].chapter)
            r--;
    } else {
        while (r < nrows && rows[r].chapter == ch)
            r++;
        if (r >= nrows)
            return;
    }
    cursor_row = rows[r].scene < 0 ? r + 1 : r;
}

static int chapter_first_scene(int ch)
{
    for (int i = 0; i < pc_theatre_count(); i++)
        if (pc_theatre_chapter(i) == ch)
            return i;
    return 0;
}

static void fmt_time(char *out, int secs)
{
    sprintf(out, "%d:%02d", secs / 60, secs % 60);
}

/* ---- the picture ---- */

static void draw(void)
{
    int sel = selected();
    const unsigned char *img = sel >= 0 && pc_theatre_unlocked(sel) ? preview(sel) : 0;
    char buf[160];
    int unlocked = 0, total = pc_theatre_count();

    for (int i = 0; i < total; i++)
        unlocked += pc_theatre_unlocked(i);

    /* background: the preview, blurred and dark, under a navy wash and a grid */
    if (img) {
        static unsigned char small[48 * 27 * 3], big[PW * PH * 3];

        for (int y = 0; y < 27; y++)
            for (int x = 0; x < 48; x++)
                for (int c = 0; c < 3; c++) {
                    int s = 0;

                    for (int j = 0; j < 8; j++)
                        for (int i = 0; i < 8; i++)
                            s += img[((y * 8 + j) * PW + x * 8 + i) * 3 + c];
                    small[(y * 48 + x) * 3 + c] = s / 64;
                }
        for (int y = 0; y < PH; y++)
            for (int x = 0; x < PW; x++)
                for (int c = 0; c < 3; c++) {
                    float sx = (x + 0.5f) / 8 - 0.5f, sy = (y + 0.5f) / 8 - 0.5f;
                    int x0 = SDL_clamp((int)SDL_floorf(sx), 0, 47), y0 = SDL_clamp((int)SDL_floorf(sy), 0, 26);
                    int x1 = SDL_min(x0 + 1, 47), y1 = SDL_min(y0 + 1, 26);
                    float fx = SDL_clamp(sx - x0, 0, 1), fy = SDL_clamp(sy - y0, 0, 1);
                    float a = small[(y0 * 48 + x0) * 3 + c] * (1 - fx) + small[(y0 * 48 + x1) * 3 + c] * fx;
                    float b = small[(y1 * 48 + x0) * 3 + c] * (1 - fx) + small[(y1 * 48 + x1) * 3 + c] * fx;

                    big[(y * PW + x) * 3 + c] = (unsigned char)(a * (1 - fy) + b * fy);
                }
        blit(big, 0, 0, UW, UH, 100);
    } else {
        memset(canvas, 0, sizeof(canvas));
    }
    for (int y = 0; y < UH; y++) {
        Rgb navy = { 4, 12, 28 };

        rect(0, y, UW, 1, navy, 150 + y * 60 / UH);
    }
    for (int x = 0; x < UW; x += 40)
        rect(x, 0, 1, UH, C_LINE, 16);
    for (int y = 0; y < UH; y += 40)
        rect(0, y, UW, 1, C_LINE, 16);

    /* header */
    text_spaced(&font_title, 40, 22, "EVENT THEATRE", C_TEXT, 255, 6);
    sprintf(buf, "%d of %d scenes  \xb7  %d chapters", unlocked, total, pc_theatre_chapter(total - 1));
    for (char *p = buf; *p; p++)
        if ((unsigned char)*p == 0xb7)
            *p = ' ';
    text(&font_small, 44, 76, buf, C_DIM, 255, 0);
    rect(40, 100, 1200, 1, C_LINE, 200);
    rect(40, 100, 330, 2, C_CYAN, 230);
    {   /* filter tabs and sort, top right */
        int x = 1240;

        for (int k = 2; k >= 0; k--) {
            int w = text_width(&font_small, filter_names[k]) + 26;

            x -= w;
            if (k == filter) {
                rect(x, 30, w, 28, C_CYAN, 70);
                frame(x, 30, w, 28, C_CYAN, 230);
                text(&font_small, x + 13, 33, filter_names[k], C_TEXT, 255, 0);
            } else {
                frame(x, 30, w, 28, C_LINE, 200);
                text(&font_small, x + 13, 33, filter_names[k], C_DIM, 255, 0);
            }
            x -= 8;
        }
        sprintf(buf, "Sort: %s", sort_names[sort_mode]);
        text(&font_small, 1240 - text_width(&font_small, buf), 68, buf, C_DIM, 255, 0);
    }

    /* the list */
    {
        Rgb panel = { 6, 16, 34 };

        rect(LIST_X, LIST_Y, LIST_W, LIST_ROWS * ROW_H + 12, panel, 190);
        frame(LIST_X, LIST_Y, LIST_W, LIST_ROWS * ROW_H + 12, C_LINE, 160);
        if (cursor_row < top_row)
            top_row = cursor_row;
        if (cursor_row >= top_row + LIST_ROWS)
            top_row = cursor_row - LIST_ROWS + 1;
        if (top_row > 0 && rows[top_row - 1].scene < 0 && cursor_row - (top_row - 1) < LIST_ROWS)
            top_row--;                       /* keep a chapter heading with its first scene */
        for (int k = 0; k < LIST_ROWS && top_row + k < nrows; k++) {
            Row *r = &rows[top_row + k];
            int y = LIST_Y + 6 + k * ROW_H;

            if (r->scene < 0) {
                sprintf(buf, "CHAPTER %d", r->chapter);
                text_spaced(&font_small, LIST_X + 16, y + 7, buf, C_CYAN, 255, 2);
                rect(LIST_X + 140, y + 17, LIST_W - 160, 1, C_CYAN, 70);
                continue;
            }
            {
                int i = r->scene, open = pc_theatre_unlocked(i), on = top_row + k == cursor_row;
                Rgb tc = open ? C_TEXT : C_DIM;

                if (on) {
                    for (int x = 0; x < LIST_W - 8; x++)
                        rect(LIST_X + 4 + x, y, 1, ROW_H - 2, C_CYAN, 80 - x * 70 / LIST_W);
                    rect(LIST_X + 4, y, 3, ROW_H - 2, C_CYAN, 255);
                }
                sprintf(buf, "%03d", i + 1);
                text(&font_small, LIST_X + 18, y + 6, buf, C_DIM, 255, 0);
                text(on ? &font_bold : &font_body, LIST_X + 62, y + 3, open ? pc_theatre_title(i) : "? ? ?",
                     tc, open ? 255 : 150, 360);
                if (open) {
                    const char *badge = pc_theatre_kind(i) ? "MOVIE" : "IN-GAME";
                    Rgb bc = pc_theatre_kind(i) ? C_AMBER : C_TEAL;
                    int bw = text_width(&font_small, badge) + 12;

                    frame(LIST_X + 436, y + 6, bw, 21, bc, 170);
                    text(&font_small, LIST_X + 442, y + 3, badge, bc, 230, 0);
                    fmt_time(buf, pc_theatre_secs(i));
                    text(&font_small, LIST_X + LIST_W - 18 - text_width(&font_small, buf), y + 6, buf, tc, 255, 0);
                }
            }
        }
        if (nrows > LIST_ROWS) {             /* scroll bar */
            int h = LIST_ROWS * ROW_H, bar = SDL_max(30, h * LIST_ROWS / nrows);
            int pos = (h - bar) * top_row / SDL_max(1, nrows - LIST_ROWS);

            rect(LIST_X + LIST_W - 4, LIST_Y + 6, 2, h, C_LINE, 120);
            rect(LIST_X + LIST_W - 5, LIST_Y + 6 + pos, 4, bar, C_CYAN, 200);
        }
    }

    /* the highlighted scene */
    if (sel >= 0) {
        int px = 664, py = 112, pw = 576, ph = 324, open = pc_theatre_unlocked(sel);

        if (img) {
            blit(img, px, py, pw, ph, 256);
        } else {
            Rgb dark = { 2, 6, 14 };

            rect(px, py, pw, ph, dark, 230);
            text_spaced(&font_head, px + pw / 2 - 70, py + ph / 2 - 20, open ? "NO PREVIEW" : "LOCKED",
                        C_DIM, 255, 4);
        }
        frame(px, py, pw, ph, C_CYAN, 90);
        brackets(px, py, pw, ph, 22, C_CYAN, 255);

        text(&font_head, px, py + ph + 18, open ? pc_theatre_title(sel) : "? ? ?", C_TEXT, 255, pw);
        sprintf(buf, "CHAPTER %d", pc_theatre_chapter(sel));
        text_spaced(&font_small, px, py + ph + 62, buf, C_CYAN, 255, 2);
        if (open) {
            const char *first = pc_theatre_title(chapter_first_scene(pc_theatre_chapter(sel)));

            text(&font_small, px + 112, py + ph + 62, first, C_DIM, 255, pw - 112);
        }
        {   /* details */
            static const char *const labels[4] = { "TYPE", "LENGTH", "SCENE", "SUBTITLES" };
            char vals[4][64];
            int y = py + ph + 98;

            snprintf(vals[0], 64, "%s", pc_theatre_kind(sel) ? "Pre-rendered movie" : "In-game cutscene");
            fmt_time(vals[1], pc_theatre_secs(sel));
            snprintf(vals[2], 64, "%d of %d", sel + 1, total);
            snprintf(vals[3], 64, "%s", pc_theatre_kind(sel) ? "Part of the movie" : pc_theatre_subs_pref() ? "On" : "Off");
            for (int k = 0; k < 4; k++) {
                int x = px + (k % 2) * 300, yy = y + (k / 2) * 54;

                text_spaced(&font_small, x, yy, labels[k], C_DIM, 255, 2);
                text(&font_body, x, yy + 22, open ? vals[k] : "-", C_TEXT, 255, 280);
            }
        }
    }

    /* button guide */
    rect(0, 668, UW, 52, (Rgb){ 2, 8, 20 }, 200);
    rect(0, 668, UW, 1, C_LINE, 200);
    {
        int x = 40, cy = 694;

        x += button('O', x + 9, cy) + 6;
        x += text(&font_small, x, cy - 12, "Play", C_TEXT, 255, 0) + 26;
        x += button('S', x + 9, cy) + 6;
        x += text(&font_small, x, cy - 12, "Play all from here", C_TEXT, 255, 0) + 26;
        x += button('T', x + 9, cy) + 6;
        x += text(&font_small, x, cy - 12, pc_theatre_subs_pref() ? "Subtitles: On" : "Subtitles: Off", C_TEXT, 255, 0) + 26;
        x += keycap(x, cy, "L1/R1") + 8;
        x += text(&font_small, x, cy - 12, "Chapter", C_TEXT, 255, 0) + 26;
        x += keycap(x, cy, "L2/R2") + 8;
        x += text(&font_small, x, cy - 12, "Filter", C_TEXT, 255, 0) + 26;
        x += keycap(x, cy, "SELECT") + 8;
        x += text(&font_small, x, cy - 12, "Sort", C_TEXT, 255, 0) + 26;
        x += button('X', x + 9, cy) + 6;
        text(&font_small, x, cy - 12, "Back", C_TEXT, 255, 0);
    }
}

/* ---- the title screen's calls ---- */

static int redraw;

/* Opens the screen on scene `scene` (or the first). */
void pc_theatre_ui_open(int scene)
{
    build_rows(scene);
    redraw = 1;
}

void pc_theatre_ui_close(void)
{
    pthread_mutex_lock(&ui_lock);
    ui_on = 0;
    pthread_mutex_unlock(&ui_lock);
}

int pc_theatre_ui_selected(void)
{
    return selected();
}

/*
 * One frame of input (the PS2 pad: pressed this frame, auto-repeat, held).
 * Returns 0 to stay, 1 to go back to the title menu, 2 to play the selected
 * scene, 3 to start Play All (the list is handed to pc_theatre_play_all).
 */
int pc_theatre_ui_frame(unsigned int pressed, unsigned int repeat, unsigned int held)
{
    int old = cursor_row, action = 0, sel;

    if ((held & (PAD_L1 | PAD_R1)) == (PAD_L1 | PAD_R1) && (pressed & PAD_SELECT)) {
        pc_theatre_toggle_show_all();       /* the test switch: all / unlocked */
        redraw = 1;
        pressed &= ~(PAD_SELECT | PAD_L1 | PAD_R1);
    }
    if (repeat & PAD_UP)
        move_cursor(-1);
    if (repeat & PAD_DOWN)
        move_cursor(1);
    if (pressed & PAD_L1)
        move_chapter(-1);
    if (pressed & PAD_R1)
        move_chapter(1);
    if (pressed & (PAD_L2 | PAD_R2)) {
        sel = selected();
        filter = (filter + ((pressed & PAD_R2) ? 1 : 2)) % 3;
        build_rows(sel);
        redraw = 1;
    }
    if (pressed & PAD_SELECT) {
        sel = selected();
        sort_mode = (sort_mode + 1) % 3;
        build_rows(sel);
        redraw = 1;
    }
    if (pressed & PAD_TRI) {
        pc_theatre_set_subs_pref(!pc_theatre_subs_pref());
        redraw = 1;
    }
    sel = selected();
    if (pressed & PAD_CROSS) {
        action = 1;
    } else if ((pressed & (PAD_CIRCLE | PAD_START)) && sel >= 0 && pc_theatre_unlocked(sel)) {
        action = 2;
    } else if ((pressed & PAD_SQUARE) && sel >= 0) {
        int list[512], n = 0;

        for (int r = cursor_row; r < nrows; r++)
            if (rows[r].scene >= 0 && pc_theatre_unlocked(rows[r].scene))
                list[n++] = rows[r].scene;
        if (n > 0) {
            pc_theatre_play_all(list, n);
            action = 3;
        }
    }
    if (cursor_row != old)
        redraw = 1;
    if (redraw && action == 0) {
        redraw = 0;
        draw();
        publish();
    }
    return action;
}
