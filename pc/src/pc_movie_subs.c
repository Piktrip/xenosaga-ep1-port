/* Translated full-screen movie subtitles from a2t-movie-subs v1. */
#include "pc_platform.h"
#include "pc_lang_json.h"
#include "pc_movie_subs.h"
#include "pc_movie_font.h"
#include <strings.h>

#define MAX_SUB_BYTES 1024
#define MAX_SUB_ROWS 16

typedef struct {
    unsigned int start, end;
    PcMovieBox box;
    char *data, *text;
} Cue;

typedef struct Track {
    struct Track *next;
    char *name;
    Cue *cues;
    size_t count;
} Track;

static Track *tracks;
static const Track *track;
static const Cue *last;
static size_t cursor;
static int log_lines;

/* The pack contains text, not font commands. A truncated # escape or EUC
 * pair would let the game's renderer read beyond the end of the line. */
static int valid_text(const unsigned char *s, size_t n)
{
    int rows = 1, any = 0;
    size_t i;

    for (i = 0; i < n; i++) {
        unsigned int c = s[i], code;

        if (c == '\n') {
            if (++rows > MAX_SUB_ROWS)
                return 0;
            continue;
        }
        if (c == '#') {
            if (i + 1 < n && s[i + 1] == '#')
                i++;
            else if (i + 2 < n && pc_hex_number((const char *)s + i + 1, 2, &code))
                i += 2;
            else
                return 0;
        } else if (c >= 0xa1 && c <= 0xfe) {
            if (++i == n || s[i] < 0xa1 || s[i] > 0xfe)
                return 0;
        } else if (c < ' ' || c > '~') {
            return 0;
        }
        any |= c != ' ';
    }
    return any;
}

static int read_cue(const Json *j, Cue *cue)
{
    const Json *b = pc_json_get(j, "box");
    const char *hex = pc_json_str(j, "data"), *text;
    unsigned int box[4];
    char data[MAX_SUB_BYTES + 1];
    size_t n, i;

    if (!pc_json_uint(j, "start", &cue->start) ||
        !pc_json_uint(j, "end", &cue->end) || cue->end <= cue->start ||
        !b || b->type != J_ARR || !hex || (n = strlen(hex)) % 2 || n > 2 * MAX_SUB_BYTES)
        return 0;
    for (i = 0, b = b->child; i < 4; i++, b = b->next) {
        if (!b || b->type != J_NUM || !b->is_uint ||
            b->num > (unsigned int)(i % 2 ? PC_MOVIE_SUB_H : PC_MOVIE_SUB_W))
            return 0;
        box[i] = b->num;
    }
    if (b || box[0] >= box[2] || box[1] >= box[3])
        return 0;
    n /= 2;
    for (i = 0; i < n; i++) {
        unsigned int byte;

        if (!pc_hex_number(hex + 2 * i, 2, &byte))
            return 0;
        data[i] = byte;
    }
    if (!valid_text((const unsigned char *)data, n))
        return 0;
    data[n] = 0;
    cue->data = strdup(data);
    if (!cue->data)
        return 0;
    cue->box = (PcMovieBox){ box[0], box[1], box[2], box[3] };
    text = log_lines ? pc_json_str(j, "text") : NULL;
    cue->text = text ? strdup(text) : NULL;
    return 1;
}

static int cue_order(const void *a, const void *b)
{
    const Cue *ca = a, *cb = b;

    if (ca->start != cb->start)
        return ca->start < cb->start ? -1 : 1;
    return (ca->end > cb->end) - (ca->end < cb->end);
}

static void load_subs(void)
{
    const char *dir = getenv("XENO_PC_LANG_PACK"), *log = getenv("XENO_PC_LANG_LOG");
    const char *format, *fps;
    unsigned int version;
    char *storage;
    Json *root;
    const Json *movies, *m;
    size_t lines = 0, invalid = 0;

    if (!dir || !*dir)
        return;
    log_lines = log && !strcmp(log, "1");
    root = pc_json_read(dir, "movies.json", &storage);
    format = pc_json_str(root, "format");
    fps = pc_json_str(root, "fps");
    movies = pc_json_get(root, "movies");
    if (!format || strcmp(format, "a2t-movie-subs") || !fps || strcmp(fps, "30000/1001") ||
        !pc_json_uint(root, "version", &version) || version != 1 || !movies || movies->type != J_OBJ) {
        if (log_lines && storage)
            pc_log("lang movies: invalid movies.json");
        goto done;
    }
    for (m = movies->child; m; m = m->next) {
        const Json *j;
        Track *t;
        size_t n = 0;

        if (m->type != J_ARR || !m->key_len || m->key_len >= 64 ||
            memchr(m->key, 0, m->key_len))
            continue;
        for (j = m->child; j; j = j->next)
            n++;
        if (!n || !(t = calloc(1, sizeof(*t))))
            continue;
        t->name = strdup(m->key);
        t->cues = calloc(n, sizeof(*t->cues));
        if (t->name && t->cues) {
            for (j = m->child; j; j = j->next) {
                if (read_cue(j, &t->cues[t->count]))
                    t->count++;
                else
                    invalid++;
            }
        }
        if (t->count) {
            qsort(t->cues, t->count, sizeof(*t->cues), cue_order);
            t->next = tracks;
            tracks = t;
            lines += t->count;
        } else {
            free(t->name);
            free(t->cues);
            free(t);
        }
    }
    if (log_lines)
        pc_log("lang movies: %zu subtitle lines loaded, %zu invalid", lines, invalid);
done:
    pc_json_free(root);
    free(storage);
}

int pc_movie_subs_start(const char *base)
{
    static int loaded;

    if (!loaded) {
        loaded = 1;
        load_subs();
    }
    last = NULL;
    cursor = 0;
    for (track = base ? tracks : NULL; track; track = track->next)
        if (!strcasecmp(track->name, base))
            break;
    return track != NULL;
}

PcMovieBox pc_movie_sub_box(PcMovieBox box, int text_width, int w, int h)
{
    int64_t width = box.x1 - box.x0, padded = (int64_t)text_width + 16;
    int scaled;

    if (padded > width)
        width = padded;
    if (width > PC_MOVIE_SUB_W)
        width = PC_MOVIE_SUB_W;
    scaled = (width * w + PC_MOVIE_SUB_W - 1) / PC_MOVIE_SUB_W;
    box.x0 = (w - scaled) / 2;
    box.x1 = box.x0 + scaled;
    box.y0 = (int64_t)box.y0 * h / PC_MOVIE_SUB_H;
    box.y1 = ((int64_t)box.y1 * h + PC_MOVIE_SUB_H - 1) / PC_MOVIE_SUB_H;
    return box;
}

static int clamp(int x, int max)
{
    return x < 0 ? 0 : x > max ? max : x;
}

/* A sliding sum along each row or column, with edges extended inside the box. */
static void blur_axis(const uint8_t *src, size_t stride, size_t step, uint8_t *dst,
                      size_t out_stride, size_t out_step, int lines, int n, int radius, int light)
{
    int line, x, c, divisor = 2 * radius + 1;
    int scale = light == 100 ? divisor : divisor * 100;
    int factor = light == 100 ? 1 : light;

    for (line = 0; line < lines; line++, src += stride, dst += out_stride) {
        int sum[3] = { 0, 0, 0 };

        for (x = -radius; x <= radius; x++) {
            const uint8_t *p = src + clamp(x, n - 1) * step;

            for (c = 0; c < 3; c++)
                sum[c] += p[c];
        }
        for (x = 0; x < n; x++) {
            const uint8_t *drop = src + clamp(x - radius, n - 1) * step;
            const uint8_t *add = src + clamp(x + radius + 1, n - 1) * step;
            uint8_t *out = dst + x * out_step;

            for (c = 0; c < 3; c++) {
                out[c] = (sum[c] * factor + scale / 2) / scale;
                sum[c] += add[c] - drop[c];
            }
        }
    }
}

void pc_movie_sub_blur(uint8_t *rgba, int w, int h, PcMovieBox box, uint8_t *scratch)
{
    int bw = box.x1 - box.x0, bh = box.y1 - box.y0, pass;
    int rx = clamp(((int64_t)w * 4 + PC_MOVIE_SUB_W / 2) / PC_MOVIE_SUB_W, bw - 1);
    int ry = clamp(((int64_t)h * 4 + PC_MOVIE_SUB_H / 2) / PC_MOVIE_SUB_H, bh - 1);
    size_t pitch = (size_t)w * 4, tmp_pitch = (size_t)bw * 4;
    uint8_t *box_start = rgba + pitch * box.y0 + (size_t)box.x0 * 4;

    for (pass = 0; pass < 2; pass++) {
        blur_axis(box_start, pitch, 4, scratch, tmp_pitch, 4, bh, bw, rx, 100);
        blur_axis(scratch, 4, tmp_pitch, box_start, 4, pitch, bw, bh, ry, pass ? 55 : 100);
    }
}

/* 0 transparent, 1 black outline, 2..4 the font's three grey levels. */
static uint8_t mask[PC_MOVIE_SUB_H][PC_MOVIE_SUB_W];
static int left, top, right, bottom, text_width, text_y;

static void mask_pixel(int x, int y, int value)
{
    if ((unsigned int)x >= PC_MOVIE_SUB_W || (unsigned int)y >= PC_MOVIE_SUB_H ||
        (value == 1 && mask[y][x]))
        return;
    mask[y][x] = value;
    if (x < left) left = x;
    if (x >= right) right = x + 1;
    if (y < top) top = y;
    if (y >= bottom) bottom = y + 1;
}

extern uint32_t gs_addr32_ct(uint32_t bp, uint32_t bw, int x, int y);
extern uint32_t gs_addr4_t4(uint32_t bp, uint32_t bw, int x, int y);

void pc_movie_sub_glyph(const unsigned char *image, int plane, int u, int v,
                       int tw, int th, int x, int y, int w, int h, int outline)
{
    /* Invert the same 320x192 PSMCT32 upload that the GS samples as PSMT4. */
    static uint16_t inverse[320 * 192];
    static int ready;
    int i, j;

    if (!ready) {
        for (j = 0; j < 192; j++)
            for (i = 0; i < 320; i++)
                inverse[gs_addr32_ct(0, 5, i, j)] = j * 320 + i;
        ready = 1;
    }
    for (j = 0; j < h; j++)
        for (i = 0; i < w; i++) {
            int tx = u + i * tw / w, ty = v + j * th / h, level;
            uint32_t n;

            if ((unsigned int)tx >= 640 || (unsigned int)ty >= 768)
                continue;
            n = gs_addr4_t4(0, 10, tx, ty);
            level = (image[inverse[n >> 3] * 4 + ((n & 7) >> 1)] >> ((n & 1) * 4 + 2 * plane)) & 3;
            if (!level)
                continue;
            if (outline) {
                mask_pixel(x + i - 1, y + j, 1);
                mask_pixel(x + i + 1, y + j, 1);
                mask_pixel(x + i, y + j - 1, 1);
                mask_pixel(x + i, y + j + 1, 1);
            }
            mask_pixel(x + i, y + j, level + 1);
        }
}

static void prepare_text(const Cue *cue)
{
    char line[MAX_SUB_BYTES + 32];
    int prefix = pc_movie_caption_prefix(line), y = 1;
    const char *p = cue->data;

    memset(mask, 0, sizeof(mask));
    left = PC_MOVIE_SUB_W;
    top = PC_MOVIE_SUB_H;
    right = bottom = text_width = 0;
    do {
        size_t n = strcspn(p, "\n");
        int width;

        memcpy(line + prefix, p, n);
        line[prefix + n] = 0;
        width = pc_font_movie_width(line);
        if (width > text_width)
            text_width = width;
        y += pc_font_movie_draw(line, (PC_MOVIE_SUB_W - width) / 2, y);
        p += n;
    } while (*p++);
    text_y = (cue->box.y0 + cue->box.y1 - top - bottom) / 2;
}

static void draw_text(uint8_t *rgba, int w, int h)
{
    int x, y, x0, x1, y0, y1;

    if (right <= left || bottom <= top)
        return;
    x0 = (int64_t)left * w / PC_MOVIE_SUB_W;
    x1 = ((int64_t)right * w + PC_MOVIE_SUB_W - 1) / PC_MOVIE_SUB_W;
    y0 = (int64_t)clamp(top + text_y, PC_MOVIE_SUB_H) * h / PC_MOVIE_SUB_H;
    y1 = ((int64_t)clamp(bottom + text_y, PC_MOVIE_SUB_H) * h + PC_MOVIE_SUB_H - 1) / PC_MOVIE_SUB_H;
    for (y = y0; y < y1; y++) {
        int sy = (int64_t)y * PC_MOVIE_SUB_H / h - text_y;

        if (sy < top || sy >= bottom)
            continue;
        for (x = x0; x < x1; x++) {
            int sx = (int64_t)x * PC_MOVIE_SUB_W / w;
            int v = mask[sy][sx];

            if (v) {
                uint8_t *out = rgba + ((size_t)y * w + x) * 4;

                out[0] = out[1] = out[2] = (v - 1) * 85;
            }
        }
    }
}

void pc_movie_subs_draw(int frame, uint8_t *rgba, int w, int h)
{
    static uint8_t *scratch;
    static size_t capacity;
    const Cue *cue;
    PcMovieBox box;
    size_t bytes;
    unsigned int f = frame;

    if (!track || frame < 0)
        return;
    /* Only the newly selected frames get here, in stream order. Reopening
     * (including replay) resets the cursor. Earlier cues win overlaps. */
    while (cursor < track->count && track->cues[cursor].end <= f)
        cursor++;
    if (cursor == track->count || track->cues[cursor].start > f) {
        last = NULL;
        return;
    }
    cue = &track->cues[cursor];
    if (cue != last) {
        prepare_text(cue);
        if (log_lines)
            pc_log("lang movies: %s frame %d [%u,%u)%s%s", track->name, frame, cue->start,
                   cue->end, cue->text ? " " : "", cue->text ? cue->text : "");
        last = cue;
    }
    box = pc_movie_sub_box(cue->box, text_width, w, h);
    bytes = (size_t)(box.x1 - box.x0) * (box.y1 - box.y0) * 4;
    if (bytes > capacity) {
        uint8_t *buf = realloc(scratch, bytes);

        if (!buf)
            return;
        scratch = buf;
        capacity = bytes;
    }
    pc_movie_sub_blur(rgba, w, h, box, scratch);
    draw_text(rgba, w, h);
}
