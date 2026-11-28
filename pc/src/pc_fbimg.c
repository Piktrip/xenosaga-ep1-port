/*
 * PC port: full-screen image replacements.
 *
 * Some screens are one picture the game uploads whole into the displayed
 * frame buffer (the title screen's background, 512x448), drawn over by 2D
 * afterwards (the "New Game / Continue" menu). In widescreen such an upload
 * is squeezed to 4:3 and pillarboxed (pc_gs.c, ws_squeeze_rect). With a
 * replacement file the picture is swapped instead:
 *
 *   mods/Replacements/screens/<hash>[anything].png     (also .jpg .webp .bmp)
 *
 * <hash> is 16 lowercase hex digits, the XXH3-64 of the uploaded pixels as
 * 32-bit values (24-bit formats with alpha 0), row by row. A 16:9 picture
 * (wider than 1.55:1) fills the whole widescreen frame and is not used in 4:3
 * mode; a 4:3 one is used in both (pillarboxed in widescreen). Any size: the
 * GPU GS (XENO_PC_RENDERER=gl) draws it at the window's resolution
 * (pc_gs_gl.inc, gl_fbimg_*); GS memory and the software GS get it scaled to
 * the frame buffer. XENO_PC_SCREEN_DUMP=<dir> saves each picture uploaded
 * like this as <dir>/<hash>.png (opaque) to find the names;
 * XENO_PC_SCREEN_DIR replaces the folder list (pc_mods.c).
 *
 * Files are decoded by an ffmpeg process, like the movies.
 */
#include <dirent.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>
#ifndef _WIN32
#include <sys/wait.h>
#endif

#define XXH_INLINE_ALL
#include <xxhash.h>

#include "pc_platform.h"
#include "pc_mods.h"
#include "pc_fbimg.h"

typedef struct {
    uint64_t hash;
    char path[640];
    int tried, hw, hh;
    uint8_t *hd;
    PcFbImg img[2];         /* [widescreen]: made on first use */
    int made[2];
} FbFile;

static pthread_mutex_t fb_lock = PTHREAD_MUTEX_INITIALIZER;
static FbFile *fb_files;
static int fb_nfiles, fb_scanned;
static unsigned int fb_serial;

#define FB_SEEN_MAX 256
static uint64_t fb_seen[FB_SEEN_MAX];
static int fb_nseen;

static int hexval(int c)
{
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

static void fb_scan(void)
{
    PcModDir dirs[PC_MOD_DIRS_MAX];
    int nd = pc_mod_dirs("screens", "XENO_PC_SCREEN_DIR", dirs, PC_MOD_DIRS_MAX), d;

    fb_scanned = 1;
    for (d = 0; d < nd; d++) {
        DIR *dir = opendir(dirs[d].path);
        struct dirent *e;

        if (!dir)
            continue;
        while ((e = readdir(dir)) != NULL) {
            const char *dot = strrchr(e->d_name, '.');
            uint64_t h = 0;
            int k, v = 0;

            if (!dot || (strcasecmp(dot, ".png") && strcasecmp(dot, ".jpg") && strcasecmp(dot, ".jpeg") &&
                         strcasecmp(dot, ".webp") && strcasecmp(dot, ".bmp")))
                continue;
            for (k = 0; k < 16 && (v = hexval((unsigned char)e->d_name[k])) >= 0; k++)
                h = h << 4 | (uint64_t)v;
            if (k < 16 || hexval((unsigned char)e->d_name[16]) >= 0)
                continue;
            fb_files = realloc(fb_files, sizeof(FbFile) * (size_t)(fb_nfiles + 1));
            memset(&fb_files[fb_nfiles], 0, sizeof(FbFile));
            fb_files[fb_nfiles].hash = h;
            snprintf(fb_files[fb_nfiles].path, sizeof(fb_files[fb_nfiles].path), "%s/%s", dirs[d].path, e->d_name);
            fb_nfiles++;
        }
        closedir(dir);
    }
    if (fb_nfiles)
        pc_log("screens: %d replacement picture%s", fb_nfiles, fb_nfiles == 1 ? "" : "s");
}

int pc_fbimg_any(void)
{
    int n;

    pthread_mutex_lock(&fb_lock);
    if (!fb_scanned)
        fb_scan();
    n = fb_nfiles;
    pthread_mutex_unlock(&fb_lock);
    return n > 0;
}

/* Runs argv with stdin from in[0..inlen) (or /dev/null) and stdout into out
 * (up to outlen bytes). Returns the bytes read, or -1 if it failed. */
static long run_pipe(char *const argv[], const void *in, size_t inlen, void *out, size_t outlen)
{
#ifdef _WIN32
    /* (the Windows build has pc_spawn, pc_win32.c: not wired up here yet) */
    (void)argv; (void)in; (void)inlen; (void)out; (void)outlen;
    return -1;
#else
    int pin[2] = { -1, -1 }, pout[2], status;
    size_t n = 0;
    pid_t pid;
    void (*old)(int);

    if (pipe(pout) < 0)
        return -1;
    if (in && pipe(pin) < 0) {
        close(pout[0]);
        close(pout[1]);
        return -1;
    }
    pid = fork();
    if (pid < 0)
        return -1;
    if (pid == 0) {
        int nul = open("/dev/null", O_RDWR);

        dup2(in ? pin[0] : nul, 0);
        dup2(pout[1], 1);
        if (in) {
            close(pin[0]);
            close(pin[1]);
        }
        close(pout[0]);
        close(pout[1]);
        execvp(argv[0], argv);
        _exit(127);
    }
    close(pout[1]);
    old = signal(SIGPIPE, SIG_IGN);
    if (in) {
        const uint8_t *p = in;
        size_t off = 0;

        close(pin[0]);
        while (off < inlen) {
            ssize_t w = write(pin[1], p + off, inlen - off);

            if (w <= 0)
                break;
            off += (size_t)w;
        }
        close(pin[1]);
    }
    while (out && n < outlen) {
        ssize_t r = read(pout[0], (uint8_t *)out + n, outlen - n);

        if (r <= 0)
            break;
        n += (size_t)r;
    }
    close(pout[0]);
    waitpid(pid, &status, 0);
    signal(SIGPIPE, old);
    return WIFEXITED(status) && WEXITSTATUS(status) == 0 ? (long)n : -1;
#endif
}

static int fb_decode(FbFile *f)
{
    char out[256], *argv[16];
    int w = 0, h = 0;
    long got;

    f->tried = 1;
    argv[0] = "ffprobe"; argv[1] = "-v"; argv[2] = "error"; argv[3] = "-select_streams"; argv[4] = "v:0";
    argv[5] = "-show_entries"; argv[6] = "stream=width,height"; argv[7] = "-of"; argv[8] = "csv=p=0";
    argv[9] = f->path; argv[10] = NULL;
    memset(out, 0, sizeof(out));
    if (run_pipe(argv, NULL, 0, out, sizeof(out) - 1) < 0 || sscanf(out, "%d,%d", &w, &h) != 2 ||
        w <= 0 || h <= 0 || w > 16384 || h > 16384) {
        pc_log("screens: cannot read %s (is ffmpeg installed?)", f->path);
        return 0;
    }
    f->hd = malloc((size_t)w * h * 4);
    argv[0] = "ffmpeg"; argv[1] = "-v"; argv[2] = "error"; argv[3] = "-i"; argv[4] = f->path;
    argv[5] = "-frames:v"; argv[6] = "1"; argv[7] = "-f"; argv[8] = "rawvideo"; argv[9] = "-pix_fmt";
    argv[10] = "rgba"; argv[11] = "-"; argv[12] = NULL;
    got = run_pipe(argv, NULL, 0, f->hd, (size_t)w * h * 4);
    if (got != (long)w * h * 4) {
        pc_log("screens: cannot decode %s", f->path);
        free(f->hd);
        f->hd = NULL;
        return 0;
    }
    f->hw = w;
    f->hh = h;
    pc_log("screens: %s: %dx%d", f->path, w, h);
    return 1;
}

static int fb_wide(const FbFile *f)
{
    return f->hw * 100 > f->hh * 155;
}

/* The picture scaled (area average) into columns x0..x1 of a w x h rectangle. */
static void fb_make(FbFile *f, PcFbImg *im, int w, int h, int ws, uint32_t alpha)
{
    int x, y, dw;

    memset(im, 0, sizeof(*im));
    im->w = w;
    im->h = h;
    im->hd = f->hd;
    im->hw = f->hw;
    im->hh = f->hh;
    im->alpha = alpha;
    im->serial = ++fb_serial;
    dw = (ws && !fb_wide(f)) ? (int)(w * 0.75f + 0.5f) : w;
    im->x0 = (w - dw) / 2;
    im->x1 = im->x0 + dw;
    im->lo = calloc((size_t)w * h, 4);
    for (y = 0; y < h; y++) {
        double sy0 = (double)y * f->hh / h, sy1 = (double)(y + 1) * f->hh / h;

        for (x = 0; x < dw; x++) {
            double sx0 = (double)x * f->hw / dw, sx1 = (double)(x + 1) * f->hw / dw, acc[3] = { 0, 0, 0 }, wt = 0;
            int ix, iy, k;

            for (iy = (int)sy0; iy < f->hh && iy < sy1; iy++) {
                double fy = (iy + 1 < sy1 ? iy + 1 : sy1) - (iy > sy0 ? iy : sy0);

                for (ix = (int)sx0; ix < f->hw && ix < sx1; ix++) {
                    double fx = (ix + 1 < sx1 ? ix + 1 : sx1) - (ix > sx0 ? ix : sx0);
                    const uint8_t *p = f->hd + ((size_t)iy * f->hw + ix) * 4;

                    for (k = 0; k < 3; k++)
                        acc[k] += p[k] * fx * fy;
                    wt += fx * fy;
                }
            }
            if (wt > 0)
                im->lo[(size_t)y * w + im->x0 + x] = (uint32_t)(acc[0] / wt + 0.5) | (uint32_t)(acc[1] / wt + 0.5) << 8 |
                                                     (uint32_t)(acc[2] / wt + 0.5) << 16 | alpha << 24;
        }
    }
}

/* The alpha most of the picture has (the game's own, kept for the replacement). */
static uint32_t fb_alpha(const uint32_t *px, size_t n)
{
    static unsigned int cnt[256];
    uint32_t best = 0;
    size_t i;

    memset(cnt, 0, sizeof(cnt));
    for (i = 0; i < n; i += 7)
        cnt[px[i] >> 24]++;
    for (i = 1; i < 256; i++)
        if (cnt[i] > cnt[best])
            best = (uint32_t)i;
    return best;
}

static void fb_dump(uint64_t hash, const uint32_t *px, int w, int h, int ws)
{
    const char *dir = getenv("XENO_PC_SCREEN_DUMP");
    char path[600], size[32], *argv[16];
    uint32_t *rgb;
    int i;

    for (i = 0; i < fb_nseen; i++)
        if (fb_seen[i] == hash)
            return;
    if (fb_nseen < FB_SEEN_MAX)
        fb_seen[fb_nseen++] = hash;
    pc_log("screens: picture %016llx (%dx%d, alpha 0x%02x)%s", (unsigned long long)hash, w, h,
           (unsigned)fb_alpha(px, (size_t)w * h), ws ? "" : " in 4:3 mode");
    if (!dir || !*dir)
        return;
#ifdef _WIN32
    mkdir(dir);
#else
    mkdir(dir, 0755);
#endif
    snprintf(path, sizeof(path), "%s/%016llx.png", dir, (unsigned long long)hash);
    snprintf(size, sizeof(size), "%dx%d", w, h);
    rgb = malloc((size_t)w * h * 4);
    for (i = 0; i < w * h; i++)
        rgb[i] = px[i] | 0xFF000000u;
    argv[0] = "ffmpeg"; argv[1] = "-v"; argv[2] = "error"; argv[3] = "-y"; argv[4] = "-f"; argv[5] = "rawvideo";
    argv[6] = "-pix_fmt"; argv[7] = "rgba"; argv[8] = "-s"; argv[9] = size; argv[10] = "-i"; argv[11] = "-";
    argv[12] = "-frames:v"; argv[13] = "1"; argv[14] = path; argv[15] = NULL;
    if (run_pipe(argv, rgb, (size_t)w * h * 4, NULL, 0) >= 0)
        pc_log("screens: saved %s", path);
    free(rgb);
}

int pc_fbimg_save_png(const char *path, const uint8_t *rgba, int w, int h)
{
    char size[32], *argv[16];

    snprintf(size, sizeof(size), "%dx%d", w, h);
    argv[0] = "ffmpeg"; argv[1] = "-v"; argv[2] = "error"; argv[3] = "-y"; argv[4] = "-f"; argv[5] = "rawvideo";
    argv[6] = "-pix_fmt"; argv[7] = "rgba"; argv[8] = "-s"; argv[9] = size; argv[10] = "-i"; argv[11] = "-";
    argv[12] = "-frames:v"; argv[13] = "1"; argv[14] = (char *)path; argv[15] = NULL;
    return run_pipe(argv, rgba, (size_t)w * h * 4, NULL, 0) >= 0;
}

const PcFbImg *pc_fbimg_lookup(const uint32_t *px, int w, int h, int widescreen)
{
    uint64_t hash;
    const PcFbImg *res = NULL;
    FbFile *pick = NULL;
    int i, ws = widescreen ? 1 : 0;

    if (w <= 0 || h <= 0)
        return NULL;
    pthread_mutex_lock(&fb_lock);
    if (!fb_scanned)
        fb_scan();
    if (!fb_nfiles && !getenv("XENO_PC_SCREEN_DUMP")) {
        pthread_mutex_unlock(&fb_lock);
        return NULL;        /* nothing to do: no hashing */
    }
    hash = XXH3_64bits(px, (size_t)w * h * 4);
    if (getenv("XENO_PC_SCREEN_DUMP"))
        fb_dump(hash, px, w, h, ws);
    for (i = 0; i < fb_nfiles; i++) {
        FbFile *f = &fb_files[i];

        if (f->hash != hash)
            continue;
        if (!f->tried)
            fb_decode(f);
        if (!f->hd || (fb_wide(f) && !ws))
            continue;
        if (!pick || (ws && fb_wide(f) && !fb_wide(pick)))
            pick = f;       /* in widescreen a 16:9 picture over a 4:3 one */
    }
    if (pick) {
        if (!pick->made[ws] || pick->img[ws].w != w || pick->img[ws].h != h) {
            free(pick->img[ws].lo);
            fb_make(pick, &pick->img[ws], w, h, ws, fb_alpha(px, (size_t)w * h));
            pick->made[ws] = 1;
        }
        res = &pick->img[ws];
    }
    pthread_mutex_unlock(&fb_lock);
    return res;
}
