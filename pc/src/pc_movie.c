/*
 * PC port: full-screen movies (GameMpeg2Play -> xglMpeg2Open/Play/Close).
 *
 * The PS2 decodes PSS files (MPEG-2 video + PS2 ADPCM audio) with libmpeg and
 * the IPU and shows them in its 640x448 frame buffer. Here an `ffmpeg`
 * process decodes the movie and the frames are shown straight in the window
 * at the source resolution and aspect, so a movie can be replaced:
 *
 *   mods/Replacements/movies/<NAME>.mp4  (or .mkv .webm .mov .m4v .avi)
 *
 * (then mods/movies/, then the launcher's conversions in
 * mods/Original/movies/: pc_mods.c; XENO_PC_MOVIE_DIR searches one folder
 * instead) replaces \DATA\MOVIE\MPEG2\<NAME>.PSS. Without a replacement the original
 * PSS is read from the disc image (ffmpeg's subfile protocol over the byte
 * range the game's own file table gives).
 *
 * ffmpeg writes raw RGBA frames to one pipe and 48 kHz s16 stereo to another;
 * a reader thread drains each. The audio is mixed into the SPU2 output
 * (pc_spu2.c), and the movie clock is the audio actually played, so the
 * picture follows the sound. When the game stops calling xglMpeg2Play (its
 * pause screen) the overlay and the sound pause with it.
 */
#include <SDL2/SDL.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <strings.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "pc_platform.h"
#include "pc_movie.h"
#include "pc_movie_subs.h"
#include "pc_mods.h"

extern int pc_widescreen;               /* pc_gs.c: XENO_PC_WIDESCREEN */

#define MOVIE_SLOTS 4
#define AUDIO_RING (48000 * 4 * 2)      /* 2 s of s16 stereo */
#define ALIVE_SECONDS 0.15              /* no xglMpeg2Play for this long = paused */
#define STALL_SECONDS 0.5               /* sound clock stuck this long while playing = run on the wall clock */

static struct {
    int active;
    pid_t pid;
    int vfd, afd;
    int width, height, has_audio, pss_audio;
    double fps, aspect;
    pthread_t vthread, athread;
    pthread_mutex_t lock;
    pthread_cond_t cond;
    /* video queue */
    uint8_t *slot[MOVIE_SLOTS];
    int slot_index[MOVIE_SLOTS];
    int head, count, next_index, vid_eof;
    /* frame on screen */
    uint8_t *display, *sub_frame;
    int display_index, display_dirty;
    /* audio ring */
    uint8_t *ring;
    int ring_read, ring_fill, aud_eof;
    uint64_t played;                    /* samples handed to the mixer */
    /* clock */
    double wall_time;
    struct timespec last_play, last_mix;
    int calls, paused;
    /* sound clock watchdog */
    uint64_t stall_played;
    double stall_time;
    int stalls, gaps;
} mv = { .lock = PTHREAD_MUTEX_INITIALIZER, .cond = PTHREAD_COND_INITIALIZER, .vfd = -1, .afd = -1 };

static SDL_Texture *mv_tex;
static int mv_tex_w, mv_tex_h;

static double since(const struct timespec *t)
{
    struct timespec n;

    clock_gettime(CLOCK_MONOTONIC, &n);
    return (n.tv_sec - t->tv_sec) + (n.tv_nsec - t->tv_nsec) / 1e9;
}

/* Caller holds mv.lock. */
static int alive(void)
{
    return mv.active && !mv.paused && mv.calls > 0 && since(&mv.last_play) < ALIVE_SECONDS;
}

/* ---- running ffmpeg / ffprobe ---- */

/* Runs argv with stdout captured into out (NUL-terminated). Returns the exit status or -1. */
static int run_capture(char *const argv[], char *out, size_t size)
{
    int p[2], status;
    size_t n = 0;
    pid_t pid;

    if (pipe(p) < 0)
        return -1;
    pid = fork();
    if (pid < 0) {
        close(p[0]);
        close(p[1]);
        return -1;
    }
    if (pid == 0) {
        int nul = open("/dev/null", O_RDWR);

        dup2(nul, 0);
        dup2(p[1], 1);
        close(p[0]);
        close(p[1]);
        execvp(argv[0], argv);
        _exit(127);
    }
    close(p[1]);
    for (;;) {
        ssize_t r = read(p[0], out + n, size - 1 - n);

        if (r <= 0)
            break;
        n += (size_t)r;
        if (n >= size - 1)
            break;
    }
    out[n] = 0;
    close(p[0]);
    waitpid(pid, &status, 0);
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

static double parse_ratio(const char *s)
{
    double a, b;

    if (s && sscanf(s, "%lf/%lf", &a, &b) == 2 && a > 0 && b > 0)
        return a / b;
    if (s && sscanf(s, "%lf:%lf", &a, &b) == 2 && a > 0 && b > 0)
        return a / b;
    return 0;
}

static const char *field(const char *text, const char *key)
{
    static char val[64];
    const char *p = strstr(text, key);
    size_t n = 0;

    if (!p)
        return NULL;
    p += strlen(key);
    while (*p && *p != '\n' && n < sizeof(val) - 1)
        val[n++] = *p++;
    val[n] = 0;
    return val;
}

static int probe(const char *input)
{
    char out[1024];
    const char *v;
    double sar;
    char *vargs[] = { "ffprobe", "-v", "error", "-select_streams", "v:0", "-show_entries",
                      "stream=width,height,avg_frame_rate,r_frame_rate,sample_aspect_ratio,display_aspect_ratio",
                      "-of", "default=nw=1", (char *)input, NULL };
    char *aargs[] = { "ffprobe", "-v", "error", "-select_streams", "a:0", "-show_entries", "stream=codec_name",
                      "-of", "csv=p=0", (char *)input, NULL };

    if (run_capture(vargs, out, sizeof(out)) != 0)
        return -1;
    mv.width = (v = field(out, "width=")) ? atoi(v) : 0;
    mv.height = (v = field(out, "height=")) ? atoi(v) : 0;
    if (mv.width <= 0 || mv.height <= 0)
        return -1;
    mv.fps = parse_ratio(field(out, "avg_frame_rate="));
    if (mv.fps <= 0 || mv.fps > 120)
        mv.fps = parse_ratio(field(out, "r_frame_rate="));
    if (mv.fps <= 0 || mv.fps > 120)
        mv.fps = 30000.0 / 1001;
    mv.aspect = parse_ratio(field(out, "display_aspect_ratio="));
    sar = parse_ratio(field(out, "sample_aspect_ratio="));
    /* PS2 movies are 4:3 pictures in a 640/512-wide frame with square-pixel tags */
    if ((mv.width == 640 || mv.width == 512) && mv.height <= 512)
        mv.aspect = 4.0 / 3;
    else if (mv.aspect <= 0)
        mv.aspect = (double)mv.width / mv.height * (sar > 0 ? sar : 1);
    mv.has_audio = run_capture(aargs, out, sizeof(out)) == 0 && out[0] != 0;
    return 0;
}

static void *video_reader(void *unused)
{
    size_t frame = (size_t)mv.width * mv.height * 4;

    (void)unused;
    for (;;) {
        uint8_t *dst;
        size_t got = 0;
        int slot;

        pthread_mutex_lock(&mv.lock);
        while (mv.active && mv.count == MOVIE_SLOTS)
            pthread_cond_wait(&mv.cond, &mv.lock);
        if (!mv.active) {
            pthread_mutex_unlock(&mv.lock);
            break;
        }
        slot = (mv.head + mv.count) % MOVIE_SLOTS;
        dst = mv.slot[slot];
        pthread_mutex_unlock(&mv.lock);
        while (got < frame) {
            ssize_t r = read(mv.vfd, dst + got, frame - got);

            if (r <= 0)
                break;
            got += (size_t)r;
        }
        pthread_mutex_lock(&mv.lock);
        if (got < frame) {
            mv.vid_eof = 1;
            pthread_cond_broadcast(&mv.cond);
            pthread_mutex_unlock(&mv.lock);
            break;
        }
        /* Count complete ffmpeg frames, even if the player later drops one. */
        mv.slot_index[slot] = mv.next_index++;
        mv.count++;
        pthread_cond_broadcast(&mv.cond);
        pthread_mutex_unlock(&mv.lock);
    }
    return NULL;
}

/* Appends PCM bytes to the audio ring, waiting while it is full. Returns 0 once the movie closes. */
static int ring_push(const uint8_t *buf, int r)
{
    int off = 0;

    while (off < r) {
        int n, at;

        pthread_mutex_lock(&mv.lock);
        while (mv.active && mv.ring_fill == AUDIO_RING)
            pthread_cond_wait(&mv.cond, &mv.lock);
        if (!mv.active) {
            pthread_mutex_unlock(&mv.lock);
            return 0;
        }
        at = (mv.ring_read + mv.ring_fill) % AUDIO_RING;
        n = r - off;
        if (n > AUDIO_RING - mv.ring_fill)
            n = AUDIO_RING - mv.ring_fill;
        if (n > AUDIO_RING - at)
            n = AUDIO_RING - at;
        memcpy(mv.ring + at, buf + off, n);
        mv.ring_fill += n;
        off += n;
        pthread_mutex_unlock(&mv.lock);
    }
    return 1;
}

static void audio_finished(void)
{
    pthread_mutex_lock(&mv.lock);
    mv.aud_eof = 1;
    pthread_mutex_unlock(&mv.lock);
}

/* ffmpeg's audio pipe -> ring */
static void *audio_reader(void *unused)
{
    uint8_t buf[16384];

    (void)unused;
    for (;;) {
        ssize_t r = read(mv.afd, buf, sizeof(buf));

        if (r <= 0 || !ring_push(buf, (int)r))
            break;
    }
    audio_finished();
    return NULL;
}

/*
 * The sound of a PSS (Sony's MPEG-2 program stream): private stream 1 packets
 * whose payload is a 4-byte sub-stream header (xx Ax 00 00) and then one
 * continuous "SShd" header + "SSbd" body of PS ADPCM, the channels
 * interleaved in blocks. ffmpeg does not recognise it, so it is demuxed and
 * decoded here, straight from the disc image.
 */
static struct { int fd; uint64_t start, end; } pss;

static const int pss_filter[5][2] = { { 0, 0 }, { 60, 0 }, { 115, -52 }, { 98, -55 }, { 122, -60 } };

typedef struct {
    uint8_t *buf;               /* audio sub-stream bytes not yet decoded */
    int len, cap;
    int header_done, channels, interleave, rate, type;
    int hist[2][2];
} PssAudio;

static void pss_decode(PssAudio *a)
{
    int block = a->interleave * a->channels, off = 0;
    int frames = a->interleave / 16 * 28, f, c, i;
    int16_t *pcm;

    if (block <= 0 || a->len < block)
        return;
    pcm = malloc((size_t)frames * 4);
    while (a->len - off >= block) {
        for (c = 0; c < 2; c++) {
            const uint8_t *src = a->buf + off + (c < a->channels ? c : 0) * a->interleave;

            for (f = 0; f < a->interleave / 16; f++) {
                const uint8_t *fr = src + f * 16;
                int shift = fr[0] & 15, filter = (fr[0] >> 4) & 7;

                if (shift > 12) shift = 9;
                if (filter > 4) filter = 4;
                for (i = 0; i < 28; i++) {
                    int nib = (fr[2 + i / 2] >> ((i & 1) * 4)) & 15;
                    int smp = ((int16_t)(nib << 12) >> shift) +
                              ((a->hist[c][0] * pss_filter[filter][0] + a->hist[c][1] * pss_filter[filter][1] + 32) >> 6);

                    if (smp > 32767) smp = 32767;
                    if (smp < -32768) smp = -32768;
                    a->hist[c][1] = a->hist[c][0];
                    a->hist[c][0] = smp;
                    pcm[(f * 28 + i) * 2 + c] = (int16_t)smp;
                }
            }
        }
        off += block;
        if (!ring_push((const uint8_t *)pcm, frames * 4))
            break;
    }
    free(pcm);
    memmove(a->buf, a->buf + off, a->len - off);
    a->len -= off;
}

static void pss_append(PssAudio *a, const uint8_t *p, int n)
{
    if (a->len + n > a->cap) {
        a->cap = (a->len + n) * 2;
        a->buf = realloc(a->buf, a->cap);
    }
    memcpy(a->buf + a->len, p, n);
    a->len += n;
    if (!a->header_done && a->len >= 40) {
        if (memcmp(a->buf, "SShd", 4) == 0 && memcmp(a->buf + 32, "SSbd", 4) == 0) {
            memcpy(&a->type, a->buf + 8, 4);
            memcpy(&a->rate, a->buf + 12, 4);
            memcpy(&a->channels, a->buf + 16, 4);
            memcpy(&a->interleave, a->buf + 20, 4);
            if (a->channels < 1 || a->channels > 2 || a->interleave <= 0 || a->interleave % 16)
                a->channels = 0;
            if (a->rate != 48000)
                pc_log("movie: PSS sound at %d Hz played as 48000 Hz", a->rate);
        }
        memmove(a->buf, a->buf + 40, a->len - 40);
        a->len -= 40;
        a->header_done = 1;
    }
    if (a->header_done && a->channels)
        pss_decode(a);
}

static void *pss_audio_reader(void *unused)
{
    PssAudio a;
    uint8_t *win = malloc(65536 + 8192);
    uint64_t pos = pss.start;
    int have = 0, at = 0;

    (void)unused;
    memset(&a, 0, sizeof(a));
    while (mv.active) {
        int need;

        /* keep at least one maximal packet (6 + 65535 bytes) in the window */
        if (have - at < 65542 && pos < pss.end) {
            ssize_t r;

            memmove(win, win + at, have - at);
            have -= at;
            at = 0;
            need = 65536 + 8192 - have;
            if ((uint64_t)need > pss.end - pos)
                need = (int)(pss.end - pos);
            r = pread(pss.fd, win + have, need, (off_t)pos);
            if (r <= 0)
                break;
            have += (int)r;
            pos += (uint64_t)r;
        }
        if (have - at < 6)
            break;
        if (win[at] != 0 || win[at + 1] != 0 || win[at + 2] != 1) {
            at++;
            continue;
        }
        {
            int id = win[at + 3], len;

            if (id == 0xb9)
                break;
            if (id == 0xba) {       /* MPEG-2 pack header: 14 bytes + stuffing */
                if (have - at < 14)
                    break;
                at += 14 + (win[at + 13] & 7);
                continue;
            }
            if (id < 0xbb) {
                at += 4;
                continue;
            }
            len = win[at + 4] << 8 | win[at + 5];
            if (have - at < 6 + len)
                break;
            if (id == 0xbd && len > 3) {
                int hl = win[at + 8];
                const uint8_t *pay = win + at + 9 + hl;
                int plen = len - 3 - hl;

                if (plen > 4 && (pay[1] & 0xf0) == 0xa0)
                    pss_append(&a, pay + 4, plen - 4);
            }
            at += 6 + len;
        }
    }
    free(win);
    free(a.buf);
    audio_finished();
    return NULL;
}

/* ---- finding the movie ---- */

static const char *const movie_exts[] = { ".mp4", ".mkv", ".webm", ".mov", ".m4v", ".avi", NULL };

/* NAME of \DATA\MOVIE\MPEG2\NAME.PSS;1 */
static void movie_base(const char *name, char *out, size_t size)
{
    const char *p = name, *s;
    size_t n = 0;

    for (s = name; *s; s++)
        if (*s == '\\' || *s == '/' || *s == ':')
            p = s + 1;
    while (p[n] && p[n] != '.' && p[n] != ';' && n < size - 1) {
        out[n] = p[n];
        n++;
    }
    out[n] = 0;
}

/* One optional movie preview when the title has loaded its font. */
int pc_movie_test_path(char *path, unsigned int size)
{
    static int tried;
    const char *name = getenv("XENO_PC_MOVIE_TEST");
    size_t n;

    if (tried || !name || !*name)
        return 0;
    tried = 1;
    n = strspn(name, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_-");
    if (name[n] || n > 47)
        return 0;
    return snprintf(path, size, "data\\movie\\mpeg2\\%s.pss", name) < (int)size;
}

static int find_replacement(const char *base, char *path, size_t size)
{
    PcModDir dirs[PC_MOD_DIRS_MAX];
    int n = pc_mod_dirs("movies", "XENO_PC_MOVIE_DIR", dirs, PC_MOD_DIRS_MAX), found = 0;
    size_t bl = strlen(base);

    for (int k = 0; k < n && !found; k++) {
        DIR *d = opendir(dirs[k].path);
        struct dirent *e;

        if (!d)
            continue;
        while (!found && (e = readdir(d)) != NULL) {
            if (strncasecmp(e->d_name, base, bl) != 0)
                continue;
            for (int i = 0; movie_exts[i]; i++)
                if (strcasecmp(e->d_name + bl, movie_exts[i]) == 0) {
                    snprintf(path, size, "%s/%s", dirs[k].path, e->d_name);
                    found = 1;
                    break;
                }
        }
        closedir(d);
    }
    return found;
}

/* ---- the game's calls ---- */

void pc_movie_close(void)
{
    int i;

    if (!mv.active && !mv.pid)
        return;
    pthread_mutex_lock(&mv.lock);
    mv.active = 0;
    pthread_cond_broadcast(&mv.cond);
    pthread_mutex_unlock(&mv.lock);
    if (mv.pid > 0)
        kill(mv.pid, SIGKILL);
    pthread_join(mv.vthread, NULL);
    if (mv.has_audio)
        pthread_join(mv.athread, NULL);
    if (pss.fd >= 0) close(pss.fd);
    pss.fd = -1;
    if (mv.vfd >= 0) close(mv.vfd);
    if (mv.afd >= 0) close(mv.afd);
    mv.vfd = mv.afd = -1;
    if (mv.pid > 0)
        waitpid(mv.pid, NULL, 0);
    mv.pid = 0;
    pthread_mutex_lock(&mv.lock);
    for (i = 0; i < MOVIE_SLOTS; i++) {
        free(mv.slot[i]);
        mv.slot[i] = NULL;
    }
    free(mv.ring);
    mv.ring = NULL;
    free(mv.sub_frame);
    mv.sub_frame = NULL;
    pthread_mutex_unlock(&mv.lock);
    if (mv.stalls)
        pc_log("movie: the wall clock stood in for the sound for %d game frames", mv.stalls);
    pc_log("movie: closed after %d frames", mv.display_index + 1);
    {
        extern unsigned int pc_movies_closed;

        pc_movies_closed++;
    }
}

int pc_movie_open(const char *name, unsigned int lbn, int size)
{
    char base[64], input[1024], vrate[32];
    int vp[2], ap[2] = { -1, -1 }, i, subs;
    pid_t pid;

    pc_movie_close();
    movie_base(name, base, sizeof(base));
    subs = pc_movie_subs_start(strcasestr(name, ".ipu") ? NULL : base);
    pss.fd = -1;
    {   /* Event Theatre: notes the pre-rendered scenes seen in this playthrough,
         * and skips the movies inside an in-game theatre scene */
        extern int pc_theatre_movie_opened(const char *path);
        if (pc_theatre_movie_opened(name)) {
            pc_log("movie: %s skipped (Event Theatre in-game scene)", name);
            return -1;
        }
    }
    /* XENO_PC_SKIP_MOVIES=1 (test tool): skip the full-screen movies, as a
     * missing file is; the logo streams (.ipu) still play */
    if (getenv("XENO_PC_SKIP_MOVIES") && *getenv("XENO_PC_SKIP_MOVIES") == '1' && !strcasestr(name, ".ipu")) {
        pc_log("movie: %s skipped (XENO_PC_SKIP_MOVIES)", name);
        return -1;
    }
    if (!find_replacement(base, input, sizeof(input))) {
        const char *loose = lbn && size > 0 ? pc_cdvd_loose_path(lbn) : NULL;
        const char *iso = loose ? loose : pc_iso_path();

        if (!iso || !lbn || size <= 0) {
            pc_log("movie: %s: no file in mods/*/movies and not on the disc image; skipped", name);
            return -1;
        }
        pss.start = loose ? 0 : (uint64_t)lbn * 2048;
        pss.end = pss.start + (unsigned int)size;
        if (loose)
            snprintf(input, sizeof(input), "%s", loose);
        else
            snprintf(input, sizeof(input), "subfile,,start,%llu,end,%llu,,:%s",
                     (unsigned long long)pss.start, (unsigned long long)pss.end, iso);
        /* PS2 sound demuxed by hand only for MPEG program streams (PSS),
         * not for the silent IPU logo streams */
        if (!strcasestr(name, ".ipu"))
            pss.fd = open(iso, O_RDONLY);
    }
    if (probe(input) != 0) {
        pc_log("movie: %s: ffprobe cannot read %s (is ffmpeg installed?); skipped", name, input);
        return -1;
    }
    if (pipe(vp) < 0 || (mv.has_audio && pipe(ap) < 0))
        return -1;
    mv.pss_audio = !mv.has_audio && pss.fd >= 0;   /* PS2 sound ffmpeg cannot see */
    snprintf(vrate, sizeof(vrate), "%d", 48000);
    pid = fork();
    if (pid < 0)
        return -1;
    if (pid == 0) {
        char *argv[40];
        int n = 0, nul = open("/dev/null", O_RDWR);

        dup2(nul, 0);
        dup2(vp[1], 1);
        if (mv.has_audio)
            dup2(ap[1], 3);
        for (i = 4; i < 256; i++)
            close(i);
        close(vp[0]);
        argv[n++] = "ffmpeg";
        argv[n++] = "-nostdin";
        argv[n++] = "-v"; argv[n++] = "error";
        argv[n++] = "-i"; argv[n++] = input;
        argv[n++] = "-map"; argv[n++] = "0:v:0";
        if (subs) {
            /* Do not let ffmpeg duplicate or drop frames to fit a clock. */
            argv[n++] = "-fps_mode"; argv[n++] = "passthrough";
        }
        argv[n++] = "-f"; argv[n++] = "rawvideo";
        argv[n++] = "-pix_fmt"; argv[n++] = "rgba";
        argv[n++] = "pipe:1";
        if (mv.has_audio) {
            argv[n++] = "-map"; argv[n++] = "0:a:0";
            argv[n++] = "-f"; argv[n++] = "s16le";
            argv[n++] = "-ar"; argv[n++] = vrate;
            argv[n++] = "-ac"; argv[n++] = "2";
            argv[n++] = "pipe:3";
        }
        argv[n] = NULL;
        execvp("ffmpeg", argv);
        _exit(127);
    }
    close(vp[1]);
    if (mv.has_audio)
        close(ap[1]);
    mv.pid = pid;
    mv.vfd = vp[0];
    mv.afd = ap[0];
    for (i = 0; i < MOVIE_SLOTS; i++)
        mv.slot[i] = malloc((size_t)mv.width * mv.height * 4);
    free(mv.display);
    mv.display = calloc((size_t)mv.width * mv.height, 4);
    mv.sub_frame = subs ? malloc((size_t)mv.width * mv.height * 4) : NULL;
    mv.ring = malloc(AUDIO_RING);
    mv.head = mv.count = mv.next_index = mv.vid_eof = 0;
    mv.ring_read = mv.ring_fill = mv.aud_eof = 0;
    mv.played = 0;
    mv.wall_time = 0;
    mv.calls = mv.paused = 0;
    mv.stall_played = 0;
    mv.stall_time = 0;
    mv.stalls = mv.gaps = 0;
    clock_gettime(CLOCK_MONOTONIC, &mv.last_mix);
    mv.display_index = -1;
    mv.display_dirty = 0;
    mv.has_audio |= mv.pss_audio;
    pthread_mutex_lock(&mv.lock);
    mv.active = 1;
    pthread_mutex_unlock(&mv.lock);
    pthread_create(&mv.vthread, NULL, video_reader, NULL);
    if (mv.pss_audio)
        pthread_create(&mv.athread, NULL, pss_audio_reader, NULL);
    else if (mv.has_audio)
        pthread_create(&mv.athread, NULL, audio_reader, NULL);
    if (pc_trace || getenv("XENO_PC_MOVIE_LOG"))
        pc_log("movie: input %s", input);
    pc_log("movie: %s from %s: %dx%d, %.3f fps, aspect %.3f, %s", base,
           strncmp(input, "subfile,", 8) == 0 ? "the disc" : input, mv.width, mv.height, mv.fps, mv.aspect,
           mv.pss_audio ? "PS2 sound" : mv.has_audio ? "with sound" : "silent");
    return 0;
}

static void write_shot(void)
{
    static const char *dir;
    char path[512];
    FILE *f;

    if (!dir)
        dir = getenv("XENO_PC_SHOT_DIR") ? getenv("XENO_PC_SHOT_DIR") : "";
    if (!*dir || mv.display_index < 0)
        return;
    snprintf(path, sizeof(path), "%s/movie_%05d.ppm", dir, mv.display_index);
    f = fopen(path, "wb");
    if (!f)
        return;
    fprintf(f, "P6\n%d %d\n255\n", mv.width, mv.height);
    {
        size_t i, n = (size_t)mv.width * mv.height;

        for (i = 0; i < n; i++)
            fwrite(mv.display + i * 4, 1, 3, f);
    }
    fclose(f);
}

/* Once per game frame while the movie plays: 0 = playing, 1 = finished. */
int pc_movie_play(int *frame)
{
    double t;
    int target, done, sub_index = -1;

    pthread_mutex_lock(&mv.lock);
    if (!mv.active) {
        pthread_mutex_unlock(&mv.lock);
        return 1;
    }
    if (mv.calls > 0) {
        double dt = since(&mv.last_play);

        if (dt < ALIVE_SECONDS) {
            mv.wall_time += dt;
            /* The clock is the sound the mixer has taken. If that stops while
             * the game keeps playing (mixer not called, or ffmpeg holding the
             * sound back behind a full video pipe), the frames would wait for
             * it forever: let the wall clock carry the movie on, dropping as
             * much queued sound so it stays in step. */
            if (mv.has_audio && !mv.paused) {
                if (mv.played != mv.stall_played) {
                    mv.stall_played = mv.played;
                    mv.stall_time = 0;
                } else if ((mv.stall_time += dt) > (mv.played ? STALL_SECONDS : 4 * STALL_SECONDS)) {
                    uint64_t n = (uint64_t)(dt * 48000);
                    int drop = (int)(n < (uint64_t)(mv.ring_fill / 4) ? n : (uint64_t)(mv.ring_fill / 4));

                    if (mv.stalls++ == 0)
                        pc_log("movie: sound clock stuck at frame %d for %.2f s (ring %d bytes, %d frames queued, "
                               "video %s, sound %s, mixer last called %.2f s ago); running on the wall clock",
                               mv.display_index, mv.stall_time, mv.ring_fill, mv.count, mv.vid_eof ? "ended" : "open",
                               mv.aud_eof ? "ended" : "open", since(&mv.last_mix));
                    mv.ring_read = (mv.ring_read + drop * 4) % AUDIO_RING;
                    mv.ring_fill -= drop * 4;
                    mv.played += n;
                    mv.stall_played = mv.played;
                    pthread_cond_broadcast(&mv.cond);
                }
            }
        } else if (!mv.paused && mv.gaps++ < 5) {
            pc_log("movie: no frame asked for %.2f s at frame %d", dt, mv.display_index);
        }
    }
    clock_gettime(CLOCK_MONOTONIC, &mv.last_play);
    mv.calls++;
    t = mv.has_audio ? mv.played / 48000.0 : mv.wall_time;
    target = (int)(t * mv.fps);
    while (mv.count > 0 && mv.slot_index[mv.head] <= target) {
        if (mv.count == 1 || mv.slot_index[(mv.head + 1) % MOVIE_SLOTS] > target) {
            if (mv.sub_frame) {
                uint8_t *free_slot = mv.sub_frame;

                mv.sub_frame = mv.slot[mv.head];
                mv.slot[mv.head] = free_slot;
                sub_index = mv.slot_index[mv.head];
            } else {
                memcpy(mv.display, mv.slot[mv.head], (size_t)mv.width * mv.height * 4);
                mv.display_index = mv.slot_index[mv.head];
                mv.display_dirty = 1;
            }
        }
        mv.head = (mv.head + 1) % MOVIE_SLOTS;
        mv.count--;
        pthread_cond_broadcast(&mv.cond);
    }
    done = mv.vid_eof && mv.count == 0 && (!mv.has_audio || (mv.aud_eof && mv.ring_fill == 0));
    pthread_mutex_unlock(&mv.lock);
    if (sub_index >= 0) {
        uint8_t *old;

        /* Blur and draw before publishing, without blocking the audio mix. */
        pc_movie_subs_draw(sub_index, mv.sub_frame, mv.width, mv.height);
        pthread_mutex_lock(&mv.lock);
        old = mv.display;
        mv.display = mv.sub_frame;
        mv.sub_frame = old;
        mv.display_index = sub_index;
        mv.display_dirty = 1;
        pthread_mutex_unlock(&mv.lock);
    }
    if (frame)
        *frame = target;
    if (mv.calls % 90 == 0)
        write_shot();
    return done;
}

void pc_movie_pause(int paused)
{
    pthread_mutex_lock(&mv.lock);
    if (mv.active && mv.sub_frame) {
        mv.paused = paused;
        if (!paused)
            clock_gettime(CLOCK_MONOTONIC, &mv.last_play);
    }
    pthread_mutex_unlock(&mv.lock);
}

/* IOP thread (pc_spu2.c): adds up to n stereo frames of movie sound to out. */
void pc_movie_mix(int16_t *out, int n)
{
    int i, avail, take;

    pthread_mutex_lock(&mv.lock);
    clock_gettime(CLOCK_MONOTONIC, &mv.last_mix);
    if (!alive() || !mv.has_audio) {
        pthread_mutex_unlock(&mv.lock);
        return;
    }
    avail = mv.ring_fill / 4;
    take = n < avail ? n : avail;
    for (i = 0; i < take; i++) {
        int c;

        for (c = 0; c < 2; c++) {
            int16_t s;
            int v;

            memcpy(&s, mv.ring + (mv.ring_read + i * 4 + c * 2) % AUDIO_RING, 2);
            v = out[2 * i + c] + s;
            out[2 * i + c] = (int16_t)(v > 32767 ? 32767 : v < -32768 ? -32768 : v);
        }
    }
    mv.ring_read = (mv.ring_read + take * 4) % AUDIO_RING;
    mv.ring_fill -= take * 4;
    mv.played += take;
    /* the stream has run dry at its end: let the clock run on so the last frames show */
    if (take < n && mv.aud_eof)
        mv.played += n - take;
    if (take)
        pthread_cond_broadcast(&mv.cond);
    pthread_mutex_unlock(&mv.lock);
}

/* Window thread (pc_video.c): draws the movie instead of the GS picture. Returns 1 if it did. */
int pc_movie_present(SDL_Renderer *ren)
{
    int ow, oh, w, h;
    double aspect;
    SDL_Rect dst;
    extern int pc_theatre_ui_present(SDL_Renderer *ren);

    if (pc_theatre_ui_present(ren))         /* the Event Theatre screen */
        return 1;

    pthread_mutex_lock(&mv.lock);
    if (!alive()) {
        pthread_mutex_unlock(&mv.lock);
        return 0;
    }
    aspect = mv.aspect;
    if (!mv_tex || mv_tex_w != mv.width || mv_tex_h != mv.height) {
        if (mv_tex)
            SDL_DestroyTexture(mv_tex);
        mv_tex = SDL_CreateTexture(ren, SDL_PIXELFORMAT_ABGR8888, SDL_TEXTUREACCESS_STREAMING, mv.width, mv.height);
        mv_tex_w = mv.width;
        mv_tex_h = mv.height;
        mv.display_dirty = 1;
    }
    if (mv.display_dirty && mv_tex) {
        SDL_UpdateTexture(mv_tex, NULL, mv.display, mv.width * 4);
        mv.display_dirty = 0;
    }
    pthread_mutex_unlock(&mv.lock);
    if (!mv_tex)
        return 0;
    /* draw in the renderer's logical units (pc_video.c sets 640x480, or
     * 854x480 in widescreen; SDL scales and letterboxes that to the window) */
    SDL_RenderGetLogicalSize(ren, &ow, &oh);
    if (ow <= 0 || oh <= 0)
        SDL_GetRendererOutputSize(ren, &ow, &oh);
    w = ow;
    h = (int)(ow / aspect + 0.5);
    if (h > oh) {
        h = oh;
        w = (int)(oh * aspect + 0.5);
    }
    dst.x = (ow - w) / 2;
    dst.y = (oh - h) / 2;
    dst.w = w;
    dst.h = h;
    SDL_SetRenderDrawColor(ren, 0, 0, 0, 255);
    SDL_RenderClear(ren);
    SDL_RenderCopy(ren, mv_tex, NULL, &dst);
    return 1;
}

/* Window thread, when the window presents through GL (pc_gs_gl.inc): while a
 * movie plays, hands its frame to upload when it changed and returns 1. */
int pc_movie_take(void (*upload)(const uint8_t *rgba, int w, int h), double *aspect)
{
    extern int pc_theatre_ui_take(void (*upload)(const uint8_t *rgba, int w, int h), double *aspect);

    if (pc_theatre_ui_take(upload, aspect)) /* the Event Theatre screen */
        return 1;
    pthread_mutex_lock(&mv.lock);
    if (!alive() || mv.display_index < 0 || !mv.display) {
        pthread_mutex_unlock(&mv.lock);
        return 0;
    }
    if (mv.display_dirty) {
        upload(mv.display, mv.width, mv.height);
        mv.display_dirty = 0;
    }
    *aspect = mv.aspect;
    pthread_mutex_unlock(&mv.lock);
    return 1;
}

/*
 * EE (xglMpeg2Play): the current frame for the game's own 512x448 upload, as
 * the IPU writes it -- 16x16 RGBA32 macroblocks, column by column (the order
 * setLoadImageTags walks). Other aspects are letter/pillarboxed into 4:3.
 * The GS picture then matches the movie for the pause screen, captions and
 * frame dumps; the window shows the full-quality frame while it plays.
 * Returns 0 before the first frame.
 */
int pc_movie_ps2_frame(uint8_t *dst, int w, int h)
{
    /* 4:3 also in widescreen: the game draws this picture into the frame as
     * a textured sprite, which the GS squeezes like the rest of the 2D
     * (ws_squeeze), so it is pillarboxed there; boxing it for 16:9 here too
     * squeezed it twice (a 1:1 picture behind the pause screen). */
    double shown = 4.0 / 3;
    int cw = w, ch = h, ox, oy, x, y;

    if (!mv.active || mv.display_index < 0 || !mv.display)
        return 0;
    if (mv.aspect > shown + 0.01)
        ch = (int)(h * shown / mv.aspect + 0.5) & ~1;
    else if (mv.aspect < shown - 0.01)
        cw = (int)(w * mv.aspect / shown + 0.5) & ~1;
    ox = (w - cw) / 2;
    oy = (h - ch) / 2;
    pthread_mutex_lock(&mv.lock);
    for (x = 0; x < w; x += 16)
        for (y = 0; y < h; y += 16) {
            uint8_t *mb = dst + ((size_t)(x / 16) * (h / 16) + y / 16) * 1024;
            int i, j;

            for (j = 0; j < 16; j++)
                for (i = 0; i < 16; i++) {
                    int px = x + i - ox, py = y + j - oy;
                    uint8_t *o = mb + (j * 16 + i) * 4;

                    if (px < 0 || py < 0 || px >= cw || py >= ch) {
                        o[0] = o[1] = o[2] = 0;
                    } else {
                        const uint8_t *s = mv.display +
                            ((size_t)(py * mv.height / ch) * mv.width + (size_t)(px * mv.width / cw)) * 4;

                        o[0] = s[0];
                        o[1] = s[1];
                        o[2] = s[2];
                    }
                    o[3] = 0x80;
                }
        }
    pthread_mutex_unlock(&mv.lock);
    return 1;
}

/* ---- texture movies ("ipum": xglMovieOpen / xglMoviePlay) ----
 *
 * Map units (unit6003: the bridge consoles' hologram screens) play small
 * movies from memory: I-frame streams the PS2 decodes with the IPU, one frame
 * per xglMoviePlay, into the RGBA buffers their textures point at. There is no
 * IPU here; ffmpeg's ipu decoder reads the same "ipum" file. A movie's frames
 * are decoded once, in order, as the game asks for them, and kept, so a loop
 * or a reopened unit never starts ffmpeg again (a 128x112 movie of 150 frames
 * is 8.6 MB). Movies are keyed by their source bytes, at most IPUM_SLOTS of
 * them, the least recently used dropped first.
 */

#define IPUM_SLOTS 12
#define IPUM_CACHE_MAX (48u << 20)     /* larger movies keep only the latest frame */

typedef struct {
    const void *src;
    int size;
    uint32_t sum;           /* of the first bytes: the same address may get another file */
    int w, h, frames;
    int decoded;            /* frames read so far */
    int keep_all;
    int failed;
    uint8_t *buf;           /* keep_all: every frame; otherwise the latest */
    pid_t pid;
    int fd;
    unsigned int used;
} IpumSlot;

static IpumSlot ipum[IPUM_SLOTS];
static unsigned int ipum_clock;

static uint32_t ipum_sum(const uint8_t *p, int size)
{
    uint32_t h = 2166136261u;
    int i, n = size < 4096 ? size : 4096;

    for (i = 0; i < n; i++)
        h = (h ^ p[i]) * 16777619u;
    return h ^ (uint32_t)size;
}

static void ipum_stop(IpumSlot *s)
{
    if (s->fd >= 0)
        close(s->fd);
    if (s->pid > 0) {
        kill(s->pid, SIGKILL);
        waitpid(s->pid, NULL, 0);
    }
    s->fd = -1;
    s->pid = 0;
}

static void ipum_free(IpumSlot *s)
{
    ipum_stop(s);
    free(s->buf);
    memset(s, 0, sizeof(*s));
    s->fd = -1;
}

/* Starts ffmpeg on the movie bytes (a memfd, so the demuxer can seek): raw RGBA frames on a pipe. */
static int ipum_start(IpumSlot *s)
{
    int p[2], mfd;
    pid_t pid;
    const uint8_t *src = s->src;
    size_t off = 0;

    mfd = memfd_create("ipum", MFD_CLOEXEC);
    if (mfd < 0)
        return -1;
    while (off < (size_t)s->size) {
        ssize_t r = write(mfd, src + off, (size_t)s->size - off);

        if (r <= 0) {
            close(mfd);
            return -1;
        }
        off += (size_t)r;
    }
    if (pipe(p) < 0) {
        close(mfd);
        return -1;
    }
    fcntl(p[0], F_SETPIPE_SZ, 1 << 20);    /* lets ffmpeg decode ahead */
    pid = fork();
    if (pid < 0) {
        close(mfd);
        close(p[0]);
        close(p[1]);
        return -1;
    }
    if (pid == 0) {
        int nul = open("/dev/null", O_RDWR), i;

        dup2(nul, 0);
        dup2(p[1], 1);
        dup2(mfd, 3);
        for (i = 4; i < 256; i++)
            close(i);
        execlp("ffmpeg", "ffmpeg", "-nostdin", "-v", "error", "-f", "ipu", "-i", "/dev/fd/3",
               "-f", "rawvideo", "-pix_fmt", "rgba", "pipe:1", (char *)NULL);
        _exit(127);
    }
    close(mfd);
    close(p[1]);
    s->pid = pid;
    s->fd = p[0];
    return 0;
}

/* Reads the next frame into dst; 0 at the end of the stream or on an error. */
static int ipum_read(IpumSlot *s, uint8_t *dst)
{
    size_t n = (size_t)s->w * s->h * 4, got = 0;

    while (got < n) {
        ssize_t r = read(s->fd, dst + got, n - got);

        if (r < 0 && errno == EINTR)
            continue;
        if (r <= 0)
            return 0;
        got += (size_t)r;
    }
    return 1;
}

/* Frame `index` of the ipum movie at src as w*h RGBA (alpha 255), or NULL if it cannot be decoded. */
const uint8_t *pc_ipum_frame(const void *src, int size, int w, int h, int frames, int index)
{
    IpumSlot *s = NULL;
    uint32_t sum;
    size_t fsize = (size_t)w * h * 4;
    int i;

    if (!src || size <= 16 || w <= 0 || h <= 0 || frames <= 0 || index < 0)
        return NULL;
    if (index >= frames)
        index = frames - 1;
    sum = ipum_sum(src, size);
    for (i = 0; i < IPUM_SLOTS; i++)
        if (ipum[i].src == src && ipum[i].size == size && ipum[i].sum == sum && ipum[i].w == w && ipum[i].h == h) {
            s = &ipum[i];
            break;
        }
    if (!s) {
        for (i = 0; i < IPUM_SLOTS; i++)
            if (!s || !ipum[i].src || (s->src && ipum[i].used < s->used))
                s = &ipum[i];
        if (s->src)
            ipum_free(s);
        else
            s->fd = -1;
        s->src = src;
        s->size = size;
        s->sum = sum;
        s->w = w;
        s->h = h;
        s->frames = frames;
        s->keep_all = fsize * frames <= IPUM_CACHE_MAX;
        s->buf = malloc(s->keep_all ? fsize * frames : fsize);
        if (!s->buf)
            s->failed = 1;
        pc_log("movie: texture movie %dx%d, %d frames (%s)", w, h, frames, s->keep_all ? "kept" : "streamed");
    }
    s->used = ++ipum_clock;
    if (s->failed)
        return NULL;
    if (s->keep_all && index < s->decoded)
        return s->buf + fsize * index;
    if (!s->keep_all && index == s->decoded - 1)
        return s->buf;
    if (!s->keep_all && index < s->decoded) {   /* rewound: start over */
        ipum_stop(s);
        s->decoded = 0;
    }
    if (s->fd < 0 && ipum_start(s) < 0) {
        pc_log("movie: cannot run ffmpeg for a texture movie (is ffmpeg installed?)");
        s->failed = 1;
        return NULL;
    }
    while (s->decoded <= index) {
        uint8_t *dst = s->keep_all ? s->buf + fsize * s->decoded : s->buf;

        if (!ipum_read(s, dst)) {
            pc_log("movie: texture movie %dx%d ended at frame %d of %d", w, h, s->decoded, frames);
            ipum_stop(s);
            if (s->decoded == 0) {
                s->failed = 1;
                return NULL;
            }
            s->frames = frames = s->decoded;    /* short stream: hold its last frame */
            index = s->decoded - 1;
            break;
        }
        s->decoded++;
    }
    if (s->keep_all && s->decoded >= s->frames)
        ipum_stop(s);                           /* all kept: ffmpeg is done */
    return s->keep_all ? s->buf + fsize * index : s->buf;
}
