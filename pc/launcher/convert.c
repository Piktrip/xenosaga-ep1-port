/*
 * The launcher's first-run conversion of the disc's own movies and streams
 * into the mods folder, where the game finds them (pc/src/pc_mods.c):
 *
 *   mods/Original/movies/<NAME>.mp4   each \DATA\MOVIE\MPEG2\<NAME>.PSS: the
 *        MPEG-2 video copied as it is (no quality loss, seconds per movie),
 *        the PS2 ADPCM sound (demuxed here; ffmpeg reads it as "ads") as AAC
 *   mods/Original/music/<name>.ogg    each streamed track (cutscene
 *        soundtracks, voice lines, the game-over music: data\sound\vda\*.vds
 *        / .vdm, yajima\gameover.vds), decoded here from PS2 ADPCM at the
 *        driver's 48 kHz and encoded by ffmpeg as Ogg Vorbis
 *
 * Every job writes <file>.part and renames it when ffmpeg succeeded, so a
 * file that exists is complete. Sequenced music (SMD) is synthesized by the
 * game's sound driver as it plays and has no file to convert.
 */
#include <SDL.h>
#include <stdlib.h>
#include <string.h>

#include "launcher.h"

typedef struct Job {
    DiscFile f;
    char out[LP_PATH];
    int state;                  /* 0 to do, 1 running, 2 done, 3 failed, 4 already there */
    uint64_t progress;          /* bytes of f.size done (running jobs) */
} Job;

struct Conv {
    Job *jobs;
    int n;
    char iso[LP_PATH], ffmpeg[LP_PATH], log[LP_PATH];
    SDL_mutex *lock;
    SDL_Thread *threads[16];
    int nthreads;
    SDL_atomic_t cancel;
    int next;
};

/* ---- PS2 ADPCM ---- */

int adpcm_decode(AdpcmState *st, const uint8_t *in, size_t frames, int16_t *out, int stride)
{
    static const int coef[5][2] = { { 0, 0 }, { 60, 0 }, { 115, -52 }, { 98, -55 }, { 122, -60 } };
    int n = 0;

    for (size_t f = 0; f < frames && !st->ended; f++, in += 16) {
        int shift = in[0] & 15, filter = in[0] >> 4;

        if (filter > 4)
            filter = 0;
        if (shift > 12)
            shift = 9;
        for (int i = 0; i < 28; i++) {
            int nib = (in[2 + i / 2] >> ((i & 1) * 4)) & 15;
            int s = (int16_t)(nib << 12) >> shift;

            s += (st->h1 * coef[filter][0] + st->h2 * coef[filter][1] + 32) >> 6;
            s = s > 32767 ? 32767 : s < -32768 ? -32768 : s;
            st->h2 = st->h1;
            st->h1 = s;
            out[n * stride] = (int16_t)s;
            n++;
        }
        if (in[1] & 1)              /* end of the sample */
            st->ended = 1;
    }
    return n;
}

/* ---- planning ---- */

static void join(char *out, size_t size, const char *a, const char *b, const char *c)
{
    if (c)
        snprintf(out, size, "%s%c%s%c%s", a, LP_SEP, b, LP_SEP, c);
    else
        snprintf(out, size, "%s%c%s", a, LP_SEP, b);
}

Conv *conv_plan(const char *iso, const DiscFile *files, int n, const char *mods_root,
                const char *ffmpeg, const char *log_path)
{
    Conv *c = calloc(1, sizeof(*c));
    char dir[LP_PATH], name[96];

    if (!c || !(c->jobs = calloc((size_t)(n ? n : 1), sizeof(Job)))) {
        free(c);
        return NULL;
    }
    snprintf(c->iso, sizeof(c->iso), "%s", iso);
    snprintf(c->ffmpeg, sizeof(c->ffmpeg), "%s", ffmpeg);
    snprintf(c->log, sizeof(c->log), "%s", log_path ? log_path : "");
    c->lock = SDL_CreateMutex();
    join(dir, sizeof(dir), mods_root, "Original", "movies");
    lp_mkdirs(dir);
    join(dir, sizeof(dir), mods_root, "Original", "music");
    lp_mkdirs(dir);
    for (int i = 0; i < n; i++) {
        Job *j = &c->jobs[c->n++];
        int movie = files[i].kind == MEDIA_MOVIE || files[i].kind == MEDIA_MOVIE_IPU;

        j->f = files[i];
        snprintf(name, sizeof(name), "%s.%s", files[i].name, movie ? "mp4" : "ogg");
        join(dir, sizeof(dir), mods_root, "Original", movie ? "movies" : "music");
        join(j->out, sizeof(j->out), dir, name, NULL);
        j->state = lp_isfile(j->out) ? 4 : 0;
        {                       /* left over from an interrupted run */
            char part[LP_PATH + 16];

            if (j->state == 0) {
                snprintf(part, sizeof(part), "%s.part", j->out);
                lp_remove(part);
            }
            snprintf(part, sizeof(part), "%s.ads.part", j->out);
            lp_remove(part);
        }
    }
    return c;
}

int conv_missing(const Conv *c)
{
    int m = 0;

    for (int i = 0; c && i < c->n; i++)
        m += c->jobs[i].state != 4 && c->jobs[i].state != 2;
    return m;
}

int conv_total(const Conv *c) { return c ? c->n : 0; }

/* ---- running ---- */

static int convert_stream(Conv *c, Job *j, FILE *iso)
{
    const int stereo = j->f.kind == MEDIA_STREAM_STEREO;
    char part[LP_PATH + 8];
    const char *argv[24];
    int a = 0, ok = 1;
    uint8_t *data;
    int16_t pcm[2 * 28 * 64];
    AdpcmState st[2] = { { 0 } };
    LpProc *p;
    size_t pairs, done = 0;

    if (!(data = malloc(j->f.size)))
        return -1;
    if (lp_fseek(iso, (long long)j->f.offset, SEEK_SET) != 0 || fread(data, 1, j->f.size, iso) != j->f.size) {
        free(data);
        return -1;
    }
    snprintf(part, sizeof(part), "%s.part", j->out);
    argv[a++] = c->ffmpeg;
    argv[a++] = "-hide_banner";
    argv[a++] = "-v";
    argv[a++] = "error";
    argv[a++] = "-y";
    argv[a++] = "-f";
    argv[a++] = "s16le";
    argv[a++] = "-ar";
    argv[a++] = "48000";
    argv[a++] = "-ac";
    argv[a++] = stereo ? "2" : "1";
    argv[a++] = "-i";
    argv[a++] = "pipe:0";
    argv[a++] = "-c:a";
    argv[a++] = "libvorbis";
    argv[a++] = "-q:a";
    argv[a++] = "6";
    argv[a++] = "-f";
    argv[a++] = "ogg";
    argv[a++] = part;
    argv[a] = NULL;
    if (!(p = lp_spawn(argv, 1, 0, c->log[0] ? c->log : NULL))) {
        free(data);
        return -1;
    }
    /* stereo: 1024-byte blocks, left then right (rssdstrm.c); mono: one run of frames */
    pairs = stereo ? j->f.size / 2048 : j->f.size / 1024;
    for (size_t b = 0; b < pairs && ok && !SDL_AtomicGet(&c->cancel); b++) {
        int nl, nr;

        if (stereo) {
            if (st[0].ended && st[1].ended)
                break;
            nl = adpcm_decode(&st[0], data + b * 2048, 64, pcm, 2);
            nr = adpcm_decode(&st[1], data + b * 2048 + 1024, 64, pcm + 1, 2);
            for (int i = nr; i < nl; i++)       /* one channel ended inside the block: silence */
                pcm[2 * i + 1] = 0;
            for (int i = nl; i < nr; i++)
                pcm[2 * i] = 0;
            nl = nl > nr ? nl : nr;
            ok = nl == 0 || lp_proc_write(p, pcm, (size_t)nl * 4);
            done += 2048;
        } else {
            if (st[0].ended)
                break;
            nl = adpcm_decode(&st[0], data + b * 1024, 64, pcm, 1);
            ok = nl == 0 || lp_proc_write(p, pcm, (size_t)nl * 2);
            done += 1024;
        }
        SDL_LockMutex(c->lock);
        j->progress = done;
        SDL_UnlockMutex(c->lock);
    }
    free(data);
    lp_proc_close_in(p);
    if (SDL_AtomicGet(&c->cancel)) {
        lp_proc_kill(p);
        lp_proc_wait(p);
        lp_remove(part);
        return -1;
    }
    if (lp_proc_wait(p) != 0 || !ok) {
        lp_remove(part);
        return -1;
    }
    return lp_replace(part, j->out);
}

/* Copies the PS2 sound sub-stream (private stream 1, xx Ax 00 00 headers) of the PSS to out. */
static long demux_audio(FILE *iso, uint64_t start, uint32_t size, FILE *out)
{
    enum { BUF = 1 << 20 };
    uint8_t *buf = malloc(BUF + 65600);
    uint64_t pos = start, end = start + size;
    size_t len = 0, at = 0;
    long n = 0;

    if (!buf)
        return -1;
    for (;;) {
        if (len - at < 65542 && pos < end) {
            size_t k = (size_t)(end - pos < BUF ? end - pos : BUF);

            memmove(buf, buf + at, len - at);
            len -= at;
            at = 0;
            if (lp_fseek(iso, (long long)pos, SEEK_SET) != 0 || fread(buf + len, 1, k, iso) != k)
                break;
            pos += k;
            len += k;
        }
        if (len - at < 6)
            break;
        if (buf[at] || buf[at + 1] || buf[at + 2] != 1) {
            at++;
            continue;
        }
        {
            uint8_t sid = buf[at + 3];
            size_t ln;

            if (sid == 0xB9)                /* program end */
                break;
            if (sid == 0xBA) {              /* pack header + stuffing */
                if (len - at < 14)
                    break;
                at += 14 + (buf[at + 13] & 7);
                continue;
            }
            if (sid < 0xBB) {
                at += 4;
                continue;
            }
            ln = (size_t)buf[at + 4] << 8 | buf[at + 5];
            if (len - at < 6 + ln)
                break;
            if (sid == 0xBD && ln > 3) {
                size_t hl = buf[at + 8], p0 = at + 9 + hl, p1 = at + 6 + ln;

                if (p1 > p0 + 4 && (buf[p0 + 1] & 0xF0) == 0xA0) {
                    fwrite(buf + p0 + 4, 1, p1 - p0 - 4, out);
                    n += (long)(p1 - p0 - 4);
                }
            }
            at += 6 + ln;
        }
    }
    free(buf);
    return n;
}

static int convert_movie(Conv *c, Job *j, FILE *iso)
{
    char part[LP_PATH + 8], ads[LP_PATH + 8], input[LP_PATH + 96], line[256];
    const char *argv[48];
    int a = 0, rc;
    long alen;
    FILE *af;
    LpProc *p;

    int ipu = j->f.kind == MEDIA_MOVIE_IPU;

    snprintf(part, sizeof(part), "%s.part", j->out);
    snprintf(ads, sizeof(ads), "%s.ads.part", j->out);
    if (ipu) {
        alen = 0;               /* silent I-frame stream: no PSS, no sound */
    } else {
        if (!(af = fopen(ads, "wb")))
            return -1;
        alen = demux_audio(iso, j->f.offset, j->f.size, af);
        fclose(af);
    }
    snprintf(input, sizeof(input), "subfile,,start,%llu,end,%llu,,:%s", (unsigned long long)j->f.offset,
             (unsigned long long)(j->f.offset + j->f.size), c->iso);
    argv[a++] = c->ffmpeg;
    argv[a++] = "-nostdin";
    argv[a++] = "-hide_banner";
    argv[a++] = "-v";
    argv[a++] = "error";
    argv[a++] = "-y";
    argv[a++] = "-f";
    argv[a++] = ipu ? "ipu" : "mpeg";
    argv[a++] = "-i";
    argv[a++] = input;
    if (alen > 40) {
        argv[a++] = "-f";
        argv[a++] = "ads";
        argv[a++] = "-i";
        argv[a++] = ads;
        argv[a++] = "-map";
        argv[a++] = "0:v:0";
        argv[a++] = "-map";
        argv[a++] = "1:a:0";
        argv[a++] = "-c:a";
        argv[a++] = "aac";
        argv[a++] = "-b:a";
        argv[a++] = "256k";
    } else {
        argv[a++] = "-map";
        argv[a++] = "0:v:0";
    }
    argv[a++] = "-c:v";
    if (ipu) {                  /* MP4 cannot hold IPU video */
        argv[a++] = "libx264";
        argv[a++] = "-crf";
        argv[a++] = "14";
        argv[a++] = "-pix_fmt";
        argv[a++] = "yuv420p";
    } else {
        argv[a++] = "copy";
    }
    argv[a++] = "-aspect";
    argv[a++] = "4:3";
    argv[a++] = "-movflags";
    argv[a++] = "+faststart";
    argv[a++] = "-progress";
    argv[a++] = "pipe:1";
    argv[a++] = "-nostats";
    argv[a++] = "-f";
    argv[a++] = "mp4";
    argv[a++] = part;
    argv[a] = NULL;
    if (!(p = lp_spawn(argv, 0, 1, c->log[0] ? c->log : NULL))) {
        lp_remove(ads);
        return -1;
    }
    while (lp_proc_readline(p, line, sizeof(line))) {
        if (strncmp(line, "total_size=", 11) == 0) {
            uint64_t t = strtoull(line + 11, NULL, 10);

            SDL_LockMutex(c->lock);
            j->progress = t < j->f.size ? t : j->f.size;
            SDL_UnlockMutex(c->lock);
        }
        if (SDL_AtomicGet(&c->cancel)) {
            lp_proc_kill(p);
            break;
        }
    }
    rc = lp_proc_wait(p);
    lp_remove(ads);
    if (rc != 0 || SDL_AtomicGet(&c->cancel)) {
        lp_remove(part);
        return -1;
    }
    return lp_replace(part, j->out);
}

static int worker(void *arg)
{
    Conv *c = arg;
    FILE *iso = fopen(c->iso, "rb");

    if (!iso)
        return 0;
    while (!SDL_AtomicGet(&c->cancel)) {
        Job *j = NULL;
        int r;

        SDL_LockMutex(c->lock);
        while (c->next < c->n && c->jobs[c->next].state != 0)
            c->next++;
        if (c->next < c->n) {
            j = &c->jobs[c->next++];
            j->state = 1;
            j->progress = 0;
        }
        SDL_UnlockMutex(c->lock);
        if (!j)
            break;
        r = j->f.kind == MEDIA_MOVIE || j->f.kind == MEDIA_MOVIE_IPU ? convert_movie(c, j, iso)
                                                                     : convert_stream(c, j, iso);
        SDL_LockMutex(c->lock);
        j->state = SDL_AtomicGet(&c->cancel) ? 0 : r == 0 ? 2 : 3;
        SDL_UnlockMutex(c->lock);
        if (r != 0 && c->log[0] && !SDL_AtomicGet(&c->cancel)) {
            FILE *l = fopen(c->log, "a");

            if (l) {
                fprintf(l, "launcher: could not convert %s\n", j->f.name);
                fclose(l);
            }
        }
    }
    fclose(iso);
    return 0;
}

void conv_start(Conv *c, int threads)
{
    /* the longest jobs (movies, big streams) first, so the end is not one long job */
    for (int i = 1; i < c->n; i++) {
        Job t = c->jobs[i];
        int k = i - 1;

        while (k >= 0 && c->jobs[k].f.size < t.f.size) {
            c->jobs[k + 1] = c->jobs[k];
            k--;
        }
        c->jobs[k + 1] = t;
    }
    if (threads < 1)
        threads = 1;
    if (threads > 16)
        threads = 16;
    for (int i = 0; i < threads; i++)
        if ((c->threads[c->nthreads] = SDL_CreateThread(worker, "convert", c)) != NULL)
            c->nthreads++;
}

void conv_status(Conv *c, ConvStatus *s)
{
    uint64_t total = 0, done = 0;
    int biggest = -1;

    memset(s, 0, sizeof(*s));
    SDL_LockMutex(c->lock);
    for (int i = 0; i < c->n; i++) {
        Job *j = &c->jobs[i];
        int movie = j->f.kind == MEDIA_MOVIE || j->f.kind == MEDIA_MOVIE_IPU;
        int fin = j->state >= 2 && j->state != 3;

        if (j->state == 4)
            continue;           /* there before this run: not part of the progress */
        total += j->f.size;
        if (movie)
            s->movies_total++;
        else
            s->music_total++;
        if (fin) {
            done += j->f.size;
            if (movie)
                s->movies_done++;
            else
                s->music_done++;
        } else if (j->state == 3) {
            done += j->f.size;
            s->failed++;
        } else if (j->state == 1) {
            done += j->progress;
            if (biggest < 0 || j->f.size > c->jobs[biggest].f.size)
                biggest = i;
        }
    }
    s->fraction = total ? (double)done / (double)total : 1.0;
    s->finished = 1;
    for (int i = 0; i < c->n; i++)
        if (c->jobs[i].state == 0 || c->jobs[i].state == 1)
            s->finished = 0;
    if (biggest >= 0)
        snprintf(s->current, sizeof(s->current), "%s", c->jobs[biggest].f.name);
    SDL_UnlockMutex(c->lock);
}

void conv_free(Conv *c)
{
    if (!c)
        return;
    SDL_AtomicSet(&c->cancel, 1);
    for (int i = 0; i < c->nthreads; i++)
        SDL_WaitThread(c->threads[i], NULL);
    if (c->lock)
        SDL_DestroyMutex(c->lock);
    free(c->jobs);
    free(c);
}

int conv_ffmpeg_works(const char *ffmpeg)
{
    const char *argv[] = { ffmpeg, "-hide_banner", "-v", "error", "-version", NULL };
    LpProc *p = lp_spawn(argv, 0, 1, NULL);
    char line[256];
    int any = 0;

    if (!p)
        return 0;
    while (lp_proc_readline(p, line, sizeof(line)))
        any = 1;
    return lp_proc_wait(p) == 0 && any;
}
