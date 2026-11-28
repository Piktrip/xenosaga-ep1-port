/*
 * PC port: optional replacement music.
 *
 * The game's music is sequenced (SMD sequence + SWD wave bank played by the
 * SSD driver on the SPU2). When the mods folders hold an audio file named
 * after a sequence, that file is played instead:
 *
 *   mods/Replacements/music/<NAME>.flac   (or .wav .ogg .opus .mp3 .m4a)
 *
 * looked up there, then in mods/music/; XENO_PC_MUSIC_DIR searches one
 * folder instead (pc_mods.c). mods/Original/music/ (the launcher's Ogg
 * conversions of the disc's streams) is not played unless
 * XENO_PC_ORIGINAL_MUSIC=1: it is the disc's own audio, which the game's
 * sound driver plays in step with the scene, while a replacement only starts,
 * fades and stops with the muted original and runs on its own clock. Played
 * from Original, the voices of real-time cutscenes drifted from the picture
 * on the laptop (a 37 s scene stream decoded by ffmpeg as the scene began).
 *
 * <NAME> is the SMD file name without its extension (BATTLE1, ...); a
 * sequence the game loads out of a packed archive has no file name and is
 * named seq<id> (its SSD file id, decimal). Every music load is logged once
 * ("music: ..."), with the name to use. The sequence keeps running with its
 * notes muted, so its timing, volume ramps, pauses and stops still drive the
 * replacement: it restarts when the game starts the sequence, follows its
 * master volume (fades) and holds while the sequence is paused or stopped.
 *
 * Streamed audio (event music and voices: data\sound\vda\s<id>.vds stereo,
 * .vdm mono, and the game-over stream) is replaced the same way, by the
 * stream file's name (s1000123, ...): the original stream keeps running
 * with its voices muted, and the replacement starts, fades and stops with
 * it. Streams play once by default (voice lines must not repeat).
 *
 * Looping: the whole file of a sequence loops by default. <NAME>.loop next to it may hold
 * "<start> [<end>]" in seconds (loop back to start when end or the file end
 * is reached), "once" (no loop) or "loop" (whole file; makes a stream loop). XENO_PC_MUSIC_VOLUME scales the
 * replacements (default 0.5: mastered soundtracks are much louder than the
 * game's own mix). Files are decoded by an ffmpeg process into memory as
 * 48 kHz stereo, in the background, when the sequence is loaded.
 *
 * Threads: pc_audio_note_file runs on EE threads; everything else runs on
 * the IOP host thread except the decoders.
 */
#include <dirent.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <strings.h>
#include <sys/wait.h>
#include <unistd.h>

#include "pc_platform.h"
#include "pc_mods.h"

#define RATE 48000
#define CHUNK_FRAMES RATE               /* one second of stereo s16 per chunk */
#define MAX_CHUNKS 3600                 /* one hour */
#define MAX_TRACKS 8
#define NOTE_SLOTS 32
#define STREAM_ID (-1000)               /* the one VAG/PCM stream (stream 0) */

typedef struct Track {
    int seq_id;
    char name[40];
    /* decoder output: chunks[] filled in order, frames published last */
    int16_t *chunks[MAX_CHUNKS];
    int frames;                         /* frames decoded (atomic) */
    int done;                           /* decoder finished (atomic) */
    int cancel;                         /* owner gone: decoder frees the track (atomic) */
    char path[512];
    /* playback (IOP thread) */
    int loop_start, loop_end, once;     /* frames; loop_end 0 = file end */
    int pos, playing, ended;
    float gain, cur;
    float scale;                        /* XENO_PC_MUSIC_VOLUME, or 1 for mods/Original */
    int original;                       /* from mods/Original: follows the stream's pitch */
    unsigned int step, frac;            /* 16.16 frames per output frame */
} Track;

static Track *tracks[MAX_TRACKS];
static pthread_mutex_t own_lock = PTHREAD_MUTEX_INITIALIZER;
static float music_volume = -1;

/* ---- SMD names seen by the file layer (EE threads) ---- */

static struct { const void *buffer; char name[40]; } notes[NOTE_SLOTS];
static int note_next;
static pthread_mutex_t note_lock = PTHREAD_MUTEX_INITIALIZER;

/* Called for every file read: remembers where .SMD files are read to. */
void pc_audio_note_file(const char *path, const void *buffer)
{
    const char *base, *dot;
    size_t n;

    if (!path || !buffer)
        return;
    dot = strrchr(path, '.');
    if (!dot || strncasecmp(dot, ".SMD", 4) != 0)
        return;
    base = path;
    for (const char *p = path; *p; p++)
        if (*p == '\\' || *p == '/' || *p == ':')
            base = p + 1;
    n = (size_t)(dot - base);
    if (n == 0 || n >= sizeof(notes[0].name))
        return;
    pthread_mutex_lock(&note_lock);
    notes[note_next].buffer = buffer;
    memcpy(notes[note_next].name, base, n);
    notes[note_next].name[n] = 0;
    for (size_t i = 0; i < n; i++)
        if (notes[note_next].name[i] >= 'a' && notes[note_next].name[i] <= 'z')
            notes[note_next].name[i] -= 32;
    note_next = (note_next + 1) % NOTE_SLOTS;
    pthread_mutex_unlock(&note_lock);
}

static char stream_name[40];            /* file name of the stream being opened (EE side) */

/* The game opens stream 0 from path (EE thread, before the driver starts it). */
void pc_audio_note_stream(const char *path)
{
    const char *base = path, *dot;
    size_t n;

    for (const char *p = path; p && *p; p++)
        if (*p == '\\' || *p == '/' || *p == ':')
            base = p + 1;
    dot = path ? strrchr(base, '.') : NULL;
    n = dot ? (size_t)(dot - base) : (path ? strlen(base) : 0);
    if (n >= sizeof(stream_name))
        n = sizeof(stream_name) - 1;
    pthread_mutex_lock(&note_lock);
    memcpy(stream_name, base, n);
    stream_name[n] = 0;
    pthread_mutex_unlock(&note_lock);
}

/* Name of the file whose read buffer now holds the same SMD header as data. */
static int smd_name(const void *data, char *out, size_t size)
{
    int i, found = 0;

    pthread_mutex_lock(&note_lock);
    for (i = 1; i <= NOTE_SLOTS && !found; i++) {
        int k = (note_next - i + NOTE_SLOTS) % NOTE_SLOTS;

        if (notes[k].buffer && memcmp(notes[k].buffer, data, 32) == 0) {
            snprintf(out, size, "%s", notes[k].name);
            found = 1;
        }
    }
    pthread_mutex_unlock(&note_lock);
    return found;
}

/* ---- finding and decoding replacement files ---- */

/* Finds <name>.<ext> ignoring case in the mods folders, Replacements first
 * (pc_mods.c); *original is set for a file from mods/Original. */
static int find_file(const char *name, char *out, size_t size, int *original)
{
    static const char *const ext[] = { "flac", "wav", "ogg", "opus", "mp3", "m4a" };
    PcModDir dirs[PC_MOD_DIRS_MAX];
    int nd = pc_mod_dirs("music", "XENO_PC_MUSIC_DIR", dirs, PC_MOD_DIRS_MAX);
    size_t n = strlen(name);

    const char *use_orig = getenv("XENO_PC_ORIGINAL_MUSIC");

    for (int k = 0; k < nd; k++) {
        DIR *dir;
        struct dirent *e;
        int best = -1;

        if (dirs[k].original && !(use_orig && use_orig[0] == '1'))
            continue;               /* the disc's own audio: let the game play it */
        dir = opendir(dirs[k].path);
        if (!dir)
            continue;
        while ((e = readdir(dir)) != NULL) {
            if (strncasecmp(e->d_name, name, n) != 0 || e->d_name[n] != '.')
                continue;
            for (int i = 0; i < (int)(sizeof(ext) / sizeof(ext[0])); i++)
                if (strcasecmp(e->d_name + n + 1, ext[i]) == 0 && (best < 0 || i < best)) {
                    best = i;
                    snprintf(out, size, "%s/%s", dirs[k].path, e->d_name);
                }
        }
        closedir(dir);
        if (best >= 0) {
            *original = dirs[k].original;
            return 1;
        }
    }
    return 0;
}

/* Where a new replacement for name would go (for the log). */
static const char *replacement_dir(void)
{
    static PcModDir d[PC_MOD_DIRS_MAX];

    return pc_mod_dirs("music", "XENO_PC_MUSIC_DIR", d, PC_MOD_DIRS_MAX) > 0 ? d[0].path : "mods/music";
}

/* <NAME>.loop next to the track's file. */
static void read_loop(Track *t)
{
    char dirpath[512], path[512], text[128];
    FILE *f;
    double a = -1, b = -1;
    DIR *dir;
    struct dirent *e;
    size_t n = strlen(t->name);
    char *slash;

    snprintf(dirpath, sizeof(dirpath), "%s", t->path);
    slash = strrchr(dirpath, '/');
    if (slash)
        *slash = 0;
    else
        snprintf(dirpath, sizeof(dirpath), ".");
    path[0] = 0;
    if ((dir = opendir(dirpath)) != NULL) {
        while ((e = readdir(dir)) != NULL)
            if (strncasecmp(e->d_name, t->name, n) == 0 && strcasecmp(e->d_name + n, ".loop") == 0)
                snprintf(path, sizeof(path), "%s/%s", dirpath, e->d_name);
        closedir(dir);
    }
    if (!path[0] || !(f = fopen(path, "r")))
        return;
    if (fgets(text, sizeof(text), f)) {
        if (strncasecmp(text, "once", 4) == 0)
            t->once = 1;
        else if (strncasecmp(text, "loop", 4) == 0)
            t->once = 0;
        else if (sscanf(text, "%lf %lf", &a, &b) >= 1) {
            t->once = 0;
            t->loop_start = a > 0 ? (int)(a * RATE) : 0;
            t->loop_end = b > a ? (int)(b * RATE) : 0;
        }
    }
    fclose(f);
}

static void free_track(Track *t)
{
    for (int i = 0; i < MAX_CHUNKS && t->chunks[i]; i++)
        free(t->chunks[i]);
    free(t);
}

static void *decoder(void *arg)
{
    Track *t = arg;
    int p[2], status, frames = 0, gone;
    size_t bytes = 0;
    pid_t pid;
    char *argv[] = { "ffmpeg", "-nostdin", "-v", "error", "-i", t->path, "-f", "s16le", "-ac", "2",
                     "-ar", "48000", "-", NULL };

    if (pipe(p) == 0 && (pid = fork()) >= 0) {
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
            /* chunks are whole frames, so a partial frame read stays in its chunk until completed */
            int c = (int)(bytes / (CHUNK_FRAMES * 4)), off = (int)(bytes % (CHUNK_FRAMES * 4));
            ssize_t r;

            if (__atomic_load_n(&t->cancel, __ATOMIC_ACQUIRE) || c >= MAX_CHUNKS)
                break;
            if (!t->chunks[c] && !(t->chunks[c] = malloc(CHUNK_FRAMES * 4)))
                break;
            r = read(p[0], (char *)t->chunks[c] + off, (size_t)(CHUNK_FRAMES * 4 - off));
            if (r <= 0)
                break;
            bytes += (size_t)r;
            frames = (int)(bytes / 4);
            __atomic_store_n(&t->frames, frames, __ATOMIC_RELEASE);
        }
        close(p[0]);
        kill(pid, SIGTERM);
        waitpid(pid, &status, 0);
    }
    pthread_mutex_lock(&own_lock);
    gone = t->cancel;
    __atomic_store_n(&t->done, 1, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&own_lock);
    if (gone)
        free_track(t);
    else if (frames == 0)
        pc_log("music: %s: ffmpeg could not decode %s (is ffmpeg installed?)", t->name, t->path);
    else
        pc_log("music: %s: %.1f s decoded from %s", t->name, frames / (double)RATE, t->path);
    return NULL;
}

/* ---- called from the SSD driver (iop_ prefix: src/audio symbols are renamed) ---- */

static Track *find_track(int id)
{
    for (int i = 0; i < MAX_TRACKS; i++)
        if (tracks[i] && tracks[i]->seq_id == id)
            return tracks[i];
    return NULL;
}

static void drop_track(int i)
{
    Track *t = tracks[i];

    tracks[i] = NULL;
    pthread_mutex_lock(&own_lock);
    if (__atomic_load_n(&t->done, __ATOMIC_ACQUIRE)) {
        pthread_mutex_unlock(&own_lock);
        free_track(t);
    } else {
        __atomic_store_n(&t->cancel, 1, __ATOMIC_RELEASE);
        pthread_mutex_unlock(&own_lock);
    }
}

void iop_pc_music_start(int seq_id);
void iop_pc_music_disposed(int seq_id);

/* Sets up the replacement of id from <name>; returns 1 when there is one. */
static int add_track(int seq_id, const char *name, const char *what, int once)
{
    char path[512];
    Track *t;
    pthread_t th;
    int i, original = 0;

    if (music_volume < 0) {
        const char *v = getenv("XENO_PC_MUSIC_VOLUME");

        music_volume = v && *v ? (float)atof(v) : 0.5f;
    }
    for (i = 0; i < MAX_TRACKS; i++)
        if (tracks[i] && tracks[i]->seq_id == seq_id)
            drop_track(i);
    if (!find_file(name, path, sizeof(path), &original)) {
        if (getenv("XENO_PC_MUSIC_LOG") || seq_id != STREAM_ID)
            pc_log("music: %s %s; replace it with %s/%s.flac", what, name, replacement_dir(), name);
        return 0;
    }
    for (i = 0; i < MAX_TRACKS && tracks[i]; i++)
        ;
    if (i == MAX_TRACKS || !(t = calloc(1, sizeof(*t)))) {
        pc_log("music: %s: too many replacement tracks loaded at once; using the original", name);
        return 0;
    }
    t->seq_id = seq_id;
    t->once = once;
    t->scale = original ? 1.0f : music_volume;
    t->original = original;
    t->step = 0x10000;
    snprintf(t->name, sizeof(t->name), "%s", name);
    snprintf(t->path, sizeof(t->path), "%s", path);
    read_loop(t);
    if (pthread_create(&th, NULL, decoder, t) != 0) {
        free(t);
        return 0;
    }
    pthread_detach(th);
    tracks[i] = t;
    if (original && seq_id == STREAM_ID && !getenv("XENO_PC_MUSIC_LOG"))
        ;                               /* converted originals: one line per stream would flood the log */
    else
        pc_log("music: %s %s %s %s", what, name, original ? "plays the converted" : "replaced by", path);
    return 1;
}

/* A music sequence was added from data; returns 1 when a replacement plays instead. */
int iop_pc_music_added(int seq_id, const void *data)
{
    char name[40];

    if (!smd_name(data, name, sizeof(name)))
        snprintf(name, sizeof(name), "seq%d", seq_id);
    return add_track(seq_id, name, "sequence", 0);
}

/* The driver started stream 0; returns 1 when a replacement plays instead. */
int iop_pc_stream_started(void)
{
    char name[40];

    pthread_mutex_lock(&note_lock);
    snprintf(name, sizeof(name), "%s", stream_name);
    pthread_mutex_unlock(&note_lock);
    if (!name[0])
        return 0;
    if (!add_track(STREAM_ID, name, "stream", 1))
        return 0;
    iop_pc_music_start(STREAM_ID);
    return 1;
}

void iop_pc_stream_stopped(void) { iop_pc_music_disposed(STREAM_ID); }

/* The stream's pitch (4.12, 4096 = the driver's 48 kHz), every mix block.
 * A converted original (raw 48 kHz-based samples) plays at the same rate as
 * the stream would; files you add play at their own speed. */
void iop_pc_stream_pitch(int pitch)
{
    Track *t = find_track(STREAM_ID);
    static int logged;

    if (!t || !t->original || pitch <= 0)
        return;
    t->step = (unsigned int)pitch << 4;
    if (pitch != 4096 && logged != pitch) {
        logged = pitch;
        pc_log("music: stream %s plays at pitch %d (%d Hz)", t->name, pitch, pitch * 48000 / 4096);
    }
}

int iop_pc_music_replaced(int seq_id) { return find_track(seq_id) != NULL; }

void iop_pc_music_start(int seq_id)
{
    Track *t = find_track(seq_id);

    if (t) {
        t->pos = 0;
        t->ended = 0;
        t->cur = 0;
    }
}

void iop_pc_music_disposed(int seq_id)
{
    for (int i = 0; i < MAX_TRACKS; i++)
        if (tracks[i] && tracks[i]->seq_id == seq_id)
            drop_track(i);
}

/* State of a replaced sequence, polled every mix block: playing, and its volume 0..1. */
void iop_pc_music_state(int seq_id, int playing, int volume_q15)
{
    Track *t = find_track(seq_id);

    if (t) {
        t->playing = playing;
        t->gain = volume_q15 / 32768.0f;
    }
}

/* Adds the replacement tracks to n stereo frames of the output (IOP thread). */
void pc_music_mix(int16_t *buf, int n)
{
    for (int k = 0; k < MAX_TRACKS; k++) {
        Track *t = tracks[k];
        int frames, done, end;

        if (!t || t->ended || (!t->playing && t->cur < 1e-4f))
            continue;
        frames = __atomic_load_n(&t->frames, __ATOMIC_ACQUIRE);
        done = __atomic_load_n(&t->done, __ATOMIC_ACQUIRE);
        end = t->loop_end > 0 && t->loop_end < frames ? t->loop_end : frames;
        for (int i = 0; i < n; i++) {
            float target = t->playing ? t->gain * t->scale : 0;
            const int16_t *s;
            int l, r;

            t->cur += (target - t->cur) * (1.0f / 480);     /* ~10 ms ramp: no zipper or click */
            if (t->seq_id == STREAM_ID && t->pos >= frames && !done) {
                t->pos++;               /* stream not decoded this far yet: keep in step with the */
                continue;               /* game's timeline (voices, lips) rather than start late */
            }
            if (t->pos >= end) {
                if (!done && (t->loop_end == 0 || frames < t->loop_end))
                    break;                                  /* still decoding: wait */
                if (t->once) {
                    t->ended = 1;
                    break;
                }
                t->pos = t->loop_start < end ? t->loop_start : 0;
            }
            s = t->chunks[t->pos / CHUNK_FRAMES] + (t->pos % CHUNK_FRAMES) * 2;
            l = buf[2 * i] + (int)(s[0] * t->cur);
            r = buf[2 * i + 1] + (int)(s[1] * t->cur);
            buf[2 * i] = (int16_t)(l > 32767 ? 32767 : l < -32768 ? -32768 : l);
            buf[2 * i + 1] = (int16_t)(r > 32767 ? 32767 : r < -32768 ? -32768 : r);
            if (t->step == 0x10000) {
                t->pos++;
            } else {
                t->frac += t->step;
                t->pos += (int)(t->frac >> 16);
                t->frac &= 0xFFFF;
            }
        }
    }
}
