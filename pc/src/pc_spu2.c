/*
 * PC port: SPU2 emulation behind libsd (the sceSd* calls the IOP sound driver
 * imports as iop_sceSd*), mixed at 48 kHz to an SDL audio device.
 *
 * Covered: 2 MiB sound RAM, 2 cores x 24 voices with VAG ADPCM decoding,
 * loop flags (loop start / end / repeat, ENDX), pitch with linear
 * interpolation, ADSR envelopes, voice/master/input volumes and the dry mix
 * switches, IRQA (raised when a voice fetches the block holding it), voice
 * DMA (instant copy, completion interrupt right after) and block-transfer PCM
 * input ("sound data input", the AutoDMA format of 512-byte blocks: 256 bytes
 * left then 256 bytes right) with its half-buffer interrupts.
 * noise generator and pitch modulation (no$psx rules).
 * Not yet: reverb, volume sweeps.
 *
 * All of it runs on the IOP host thread (pc_iop_kernel.c).
 */
#include <SDL2/SDL.h>
#include <time.h>

#include "pc_platform.h"
#include "pc_iop.h"
#include "pc_movie.h"

#define SPU_RAM_BYTES (2u << 20)
#define OUT_RATE 48000
#define OUT_TARGET_SAMPLES 2400         /* keep ~50 ms queued at the device */

typedef int (*SdIntrHandler)(int, void *);

enum { ENV_OFF, ENV_ATTACK, ENV_DECAY, ENV_SUSTAIN, ENV_RELEASE };

typedef struct {
    uint16_t voll, volr, pitch, adsr1, adsr2;
    uint32_t ssa, lsa, nax;             /* byte addresses in sound RAM */
    int lsa_manual;
    int phase, env, env_wait;
    uint32_t counter;                   /* 12-bit fraction of the sample position */
    int16_t block[28];
    int pos, flags;                     /* next sample in block[]; flags of the block */
    int s1, s2;                         /* ADPCM history */
    int prev, cur;                      /* last two samples, for interpolation */
    int last;                           /* last enveloped sample (XENO_PC_AUDIO_STATS) */
} Voice;

typedef struct {
    Voice v[24];
    uint32_t endx, vmixl, vmixr, vmixel, vmixer, pmon, non;
    uint16_t mmix, mvoll, mvolr, avoll, avolr, bvoll, bvolr;
    uint32_t irqa;
    int irq_enable, irq_latched, effect_enable;
    int noise_clock, noise_timer;       /* noise generator (ATTR bits 8-13) */
    int16_t noise_level;
    /* block transfer (sound data input) */
    const uint8_t *bt_mem;
    int bt_size, bt_pos, bt_active, bt_loop;
} Core;

static uint8_t spu_ram[SPU_RAM_BYTES];
static Core core[2];
static SdIntrHandler trans_handler[2];
static void *trans_data[2];
static SdIntrHandler spu2_handler;
static void *spu2_data;
static int trans_pending;               /* bit per DMA channel */
static int irq_pending;                 /* bit per core */
static struct { int mode, depth_left, depth_right, delay, feedback; } effect[2];

static SDL_AudioDeviceID audio_dev;
static struct timespec wall_base;
static uint64_t wall_base_samples;
static int16_t mixbuf[2 * 256];
static FILE *audio_dump;                /* XENO_PC_AUDIO_DUMP: raw s16le stereo 48 kHz copy of the output */
static int audio_stats;                 /* XENO_PC_AUDIO_STATS: log device underruns */
static int audio_started;               /* the device queue has been filled once */
/* XENO_PC_AUDIO_STATS: hard discontinuities a voice made, summed per second */
static struct { int steal, cut, vol, sweep, env, noise, pmod, kon, voices, peak_s, peak_raw, peak_vol, dry, wet_only, on_core[2]; uint64_t second; } dstat;
#define CLICK_LEVEL 1500                /* |sample| above which a hard cut is audible */

static int vol(uint16_t v);
static int vol16(uint16_t v);

static void dstat_flush(void)
{
    uint64_t sec = pc_iop_samples / OUT_RATE;

    if (sec == dstat.second)
        return;
    if (dstat.steal | dstat.cut | dstat.vol | dstat.sweep | dstat.env | dstat.noise | dstat.pmod | dstat.kon)
        pc_log("audio: t=%llu s: key-ons %d, voices sounding (avg) %d, loud voice stolen %d, cut at loop end %d, "
               "volume jump %d, sweep writes %d, env writes %d, noise voice-samples %d, pitch-mod voice-samples %d",
               (unsigned long long)dstat.second, dstat.kon, dstat.voices / OUT_RATE, dstat.steal, dstat.cut, dstat.vol,
               dstat.sweep, dstat.env, dstat.noise, dstat.pmod);
    if (dstat.kon)
        pc_log("audio: t=%llu s: voice-samples core0 %d core1 %d, core1 avol %d/%d, bvol %d/%d",
               (unsigned long long)dstat.second, dstat.on_core[0], dstat.on_core[1],
               vol16(core[1].avoll), vol16(core[1].avolr), vol16(core[1].bvoll), vol16(core[1].bvolr));
    if (dstat.kon)
        pc_log("audio: t=%llu s: voice-samples dry %d, wet only %d, effect depth %d/%d %d/%d (mode %d/%d) | "
               "peak voice sample %d (before envelope %d), peak voice volume %d, "
               "master core0 %d/%d core1 %d/%d, mmix %x/%x",
               (unsigned long long)dstat.second, dstat.dry, dstat.wet_only,
               effect[0].depth_left, effect[0].depth_right, effect[1].depth_left, effect[1].depth_right,
               effect[0].mode, effect[1].mode, dstat.peak_s, dstat.peak_raw, dstat.peak_vol,
               vol(core[0].mvoll), vol(core[0].mvolr), vol(core[1].mvoll), vol(core[1].mvolr), core[0].mmix, core[1].mmix);
    dstat.peak_s = dstat.peak_raw = dstat.peak_vol = dstat.dry = dstat.wet_only = 0;
    dstat.on_core[0] = dstat.on_core[1] = 0;
    dstat.steal = dstat.cut = dstat.vol = dstat.sweep = dstat.env = dstat.noise = dstat.pmod = 0;
    dstat.kon = dstat.voices = 0;
    dstat.second = sec;
}

/* ---- device ---- */

void pc_spu2_open(void)
{
    SDL_AudioSpec want, have;
    const char *off = getenv("XENO_PC_NO_AUDIO");

    clock_gettime(CLOCK_MONOTONIC, &wall_base);
    if (getenv("XENO_PC_AUDIO_DUMP") && *getenv("XENO_PC_AUDIO_DUMP")) {
        audio_dump = fopen(getenv("XENO_PC_AUDIO_DUMP"), "wb");
        pc_log("audio: writing the output to %s (raw s16le, 48 kHz stereo)", getenv("XENO_PC_AUDIO_DUMP"));
    }
    audio_stats = getenv("XENO_PC_AUDIO_STATS") && *getenv("XENO_PC_AUDIO_STATS") == '1';
    if (off && *off && *off != '0') {
        pc_log("audio: disabled (XENO_PC_NO_AUDIO); sound timing follows the wall clock");
        return;
    }
    /* Without a window nobody reads SDL events, so SDL must not turn SIGINT /
     * SIGTERM into SDL_QUIT events (the process would ignore them). */
    if (!SDL_WasInit(SDL_INIT_VIDEO))
        SDL_SetHint(SDL_HINT_NO_SIGNAL_HANDLERS, "1");
    if (SDL_InitSubSystem(SDL_INIT_AUDIO) != 0) {
        pc_log("audio: SDL audio init failed (%s); running silent on the wall clock", SDL_GetError());
        return;
    }
    memset(&want, 0, sizeof(want));
    want.freq = OUT_RATE;
    want.format = AUDIO_S16SYS;
    want.channels = 2;
    want.samples = 512;
    audio_dev = SDL_OpenAudioDevice(NULL, 0, &want, &have, 0);
    if (!audio_dev) {
        pc_log("audio: no output device (%s); running silent on the wall clock", SDL_GetError());
        return;
    }
    SDL_PauseAudioDevice(audio_dev, 0);
    pc_log("audio: %d Hz stereo on \"%s\"", have.freq, SDL_GetCurrentAudioDriver());
}

int iop_pc_audio_stats_on(void) { return audio_stats; }
unsigned int iop_pc_audio_now_ms(void) { return (unsigned int)(pc_iop_samples / (OUT_RATE / 1000)); }

int pc_spu2_wanted(void)
{
    if (audio_dev) {
        int queued = (int)(SDL_GetQueuedAudioSize(audio_dev) / 4);

        return queued < OUT_TARGET_SAMPLES ? OUT_TARGET_SAMPLES - queued : 0;
    } else {
        struct timespec now;
        int64_t due, want;

        clock_gettime(CLOCK_MONOTONIC, &now);
        due = (int64_t)(now.tv_sec - wall_base.tv_sec) * OUT_RATE +
              (int64_t)(now.tv_nsec - wall_base.tv_nsec) * OUT_RATE / 1000000000 + (int64_t)wall_base_samples;
        want = due - (int64_t)pc_iop_samples;
        if (want > OUT_RATE / 4) {          /* far behind (debugger, stall): don't race to catch up */
            wall_base = now;
            wall_base_samples = pc_iop_samples;
            want = OUT_TARGET_SAMPLES;
        }
        return want > 0 ? (int)want : 0;
    }
}

/* ---- voices ---- */

static const int adpcm_filter[5][2] = { { 0, 0 }, { 60, 0 }, { 115, -52 }, { 98, -55 }, { 122, -60 } };

static void check_irq(uint32_t addr, uint32_t len)
{
    int c;

    for (c = 0; c < 2; c++)
        if (core[c].irq_enable && !core[c].irq_latched && core[c].irqa >= addr && core[c].irqa < addr + len) {
            core[c].irq_latched = 1;
            irq_pending |= 1 << c;
        }
}

static void decode_block(Voice *v)
{
    const uint8_t *b = &spu_ram[v->nax & (SPU_RAM_BYTES - 1) & ~15u];
    int shift = b[0] & 15, filter = (b[0] >> 4) & 7, i;

    if (shift > 12)
        shift = 9;
    if (filter > 4)
        filter = 4;
    v->flags = b[1];
    if ((v->flags & 4) && !v->lsa_manual)
        v->lsa = v->nax & ~15u;
    check_irq(v->nax & ~15u, 16);
    for (i = 0; i < 28; i++) {
        int nib = (b[2 + i / 2] >> ((i & 1) * 4)) & 15;
        int s = (int16_t)(nib << 12) >> shift;

        s += (v->s1 * adpcm_filter[filter][0] + v->s2 * adpcm_filter[filter][1] + 32) >> 6;
        if (s > 32767) s = 32767;
        if (s < -32768) s = -32768;
        v->s2 = v->s1;
        v->s1 = s;
        v->block[i] = (int16_t)s;
    }
    v->pos = 0;
}

static int next_sample(Core *c, int n)
{
    Voice *v = &c->v[n];

    if (v->pos >= 28) {
        if (v->flags & 1) {             /* loop end */
            c->endx |= 1u << n;
            v->nax = v->lsa;
            if (!(v->flags & 2)) {      /* without repeat: the voice is cut */
                if (audio_stats && abs(v->last) > CLICK_LEVEL)
                    dstat.cut++;
                v->phase = ENV_OFF;
                v->env = 0;
            }
        } else {
            v->nax += 16;
        }
        decode_block(v);
    }
    return v->block[v->pos++];
}

static void key_on(Core *c, int n)
{
    Voice *v = &c->v[n];

    if (audio_stats && v->phase != ENV_OFF && abs(v->last) > CLICK_LEVEL)
        dstat.steal++;
    if (audio_stats)
        dstat.kon++;
    v->nax = v->ssa;
    v->lsa_manual = 0;
    v->s1 = v->s2 = 0;
    v->prev = v->cur = 0;
    v->counter = 0;
    v->env = 0;
    v->env_wait = 0;
    v->phase = ENV_ATTACK;
    c->endx &= ~(1u << n);
    decode_block(v);
    v->cur = next_sample(c, n);
}

/* One ADSR tick (no$psx / PCSX2 envelope rules). */
static void env_tick(Voice *v, int shift, int step, int exp, int decrease)
{
    int cycles = 1 << (shift > 11 ? shift - 11 : 0);
    int s = step << (shift < 11 ? 11 - shift : 0);

    if (exp && !decrease && v->env > 0x6000)
        cycles *= 4;
    if (exp && decrease)
        s = s * v->env >> 15;
    if (decrease && s == 0)
        s = -1;
    if (--v->env_wait > 0)
        return;
    v->env_wait = cycles;
    v->env += s;
    if (v->env > 0x7fff) v->env = 0x7fff;
    if (v->env < 0) v->env = 0;
}

static void env_update(Voice *v)
{
    switch (v->phase) {
    case ENV_ATTACK:
        env_tick(v, (v->adsr1 >> 10) & 31, 7 - ((v->adsr1 >> 8) & 3), v->adsr1 >> 15, 0);
        if (v->env >= 0x7fff) {
            v->phase = ENV_DECAY;
            v->env_wait = 0;
        }
        break;
    case ENV_DECAY:
        env_tick(v, (v->adsr1 >> 4) & 15, -8, 1, 1);
        if (v->env <= (((v->adsr1 & 15) + 1) << 11)) {
            v->phase = ENV_SUSTAIN;
            v->env_wait = 0;
        }
        break;
    case ENV_SUSTAIN: {
        int dec = (v->adsr2 >> 14) & 1, st = (v->adsr2 >> 6) & 3;

        env_tick(v, (v->adsr2 >> 8) & 31, dec ? -8 + st : 7 - st, v->adsr2 >> 15, dec);
        break;
    }
    case ENV_RELEASE:
        env_tick(v, v->adsr2 & 31, -8, (v->adsr2 >> 5) & 1, 1);
        if (v->env <= 0)
            v->phase = ENV_OFF;
        break;
    }
}

/* Fixed volume (sweep modes are approximated by their last fixed level). */
static int vol(uint16_t v)
{
    if (v & 0x8000)
        return 0x3fff;
    return (int16_t)(v << 1);
}

/* AVOL / BVOL (external and sound-data input volumes) are plain signed
 * 16-bit levels, not the voice / master format: 0x7fff is full volume. */
static int vol16(uint16_t v)
{
    return (int16_t)v;
}

static inline int clamp16(int x)
{
    return x > 32767 ? 32767 : x < -32768 ? -32768 : x;
}

/* Next stereo frame of a core's sound data input. */
static void block_input(Core *c, int ch, int *l, int *r)
{
    int blk, off, half;

    *l = *r = 0;
    if (!c->bt_active || c->bt_size <= 0)
        return;
    blk = c->bt_pos & ~0x1ff;
    off = (c->bt_pos & 0x1ff) >> 1;    /* sample within the 512-byte block, 0..127 per side x 2 bytes */
    off &= ~1;
    *l = *(const int16_t *)(c->bt_mem + blk + off);
    *r = *(const int16_t *)(c->bt_mem + blk + 0x100 + off);
    half = c->bt_size / 2;
    c->bt_pos += 4;
    if (c->bt_pos == half || c->bt_pos >= c->bt_size) {
        trans_pending |= 1 << ch;
        if (c->bt_pos >= c->bt_size) {
            c->bt_pos = 0;
            if (!c->bt_loop)
                c->bt_active = 0;
        }
    }
}

/* One output sample of a core's noise generator (no$psx "SPU Noise Generator"). */
static void noise_tick(Core *c)
{
    int shift = c->noise_clock >> 2, step = (c->noise_clock & 3) + 4;
    uint16_t lv = (uint16_t)c->noise_level;
    int parity = ((lv >> 15) ^ (lv >> 12) ^ (lv >> 11) ^ (lv >> 10) ^ 1) & 1;

    c->noise_timer -= step;
    if (c->noise_timer < 0) {
        c->noise_level = (int16_t)(lv * 2 + parity);
        c->noise_timer += 0x20000 >> shift;
        if (c->noise_timer < 0)
            c->noise_timer += 0x20000 >> shift;
    }
}

extern void iop_SsdPcMusicPoll(void);  /* src/audio/ssd/ssd_musc.c */
extern void iop_SsdPcStreamPoll(void); /* src/audio/ssd/ssd_vag.c */
void pc_music_mix(int16_t *buf, int n);
static uint32_t voice_muted[2];         /* voices replaced by pc_audio_mods.c: run, but not heard */

/* Mutes count voices from first (0..47 = core * 24 + voice); count 0 unmutes all. */
void iop_pc_spu2_mute(int first, int count)
{
    voice_muted[0] = voice_muted[1] = 0;
    for (int i = first; i < first + count && i < 48; i++)
        voice_muted[i / 24] |= 1u << (i % 24);
}

void pc_spu2_run(int samples)
{
    while (samples > 0) {
        int n = samples > 256 ? 256 : samples, i;

        iop_SsdPcMusicPoll();
        iop_SsdPcStreamPoll();

        for (i = 0; i < n; i++) {
            int outl = 0, outr = 0, cn;

            for (cn = 0; cn < 2; cn++) {
                Core *c = &core[cn];
                int dl = 0, dr = 0, k, sl, sr, prev_out = 0;

                noise_tick(c);
                for (k = 0; k < 24; k++) {
                    Voice *v = &c->v[k];
                    int s, a;

                    if (v->phase == ENV_OFF) {
                        prev_out = 0;
                        continue;
                    }
                    if (c->non & (1u << k)) {   /* noise replaces the sample; ADPCM still runs for the flags */
                        s = c->noise_level;
                        if (audio_stats)
                            dstat.noise++;
                    } else {
                        s = v->prev + (((v->cur - v->prev) * (int)(v->counter & 0xfff)) >> 12);
                    }
                    s = s * v->env >> 15;
                    v->last = s;
                    if (audio_stats && v->env) {
                        int raw = v->prev, vv = vol(v->voll) > vol(v->volr) ? vol(v->voll) : vol(v->volr);

                        dstat.voices++;
                        dstat.on_core[cn]++;
                        if (abs(s) > dstat.peak_s) dstat.peak_s = abs(s);
                        if (abs(raw) > dstat.peak_raw) dstat.peak_raw = abs(raw);
                        if (vv > dstat.peak_vol) dstat.peak_vol = vv;
                        if ((c->vmixl | c->vmixr) & (1u << k))
                            dstat.dry++;
                        else if ((c->vmixel | c->vmixer) & (1u << k))
                            dstat.wet_only++;
                    }
                    a = v->pitch;
                    if (k > 0 && (c->pmon & (1u << k))) {   /* modulated by the previous voice's output */
                        a = (int)(((int64_t)(int16_t)a * (prev_out + 0x8000)) >> 15) & 0xffff;
                        if (audio_stats)
                            dstat.pmod++;
                    }
                    prev_out = s;
                    a = a > 0x3fff ? 0x3fff : a;
                    v->counter += a;
                    while (v->counter >= 0x1000 && v->phase != ENV_OFF) {
                        v->counter -= 0x1000;
                        v->prev = v->cur;
                        v->cur = next_sample(c, k);
                    }
                    env_update(v);
                    if (voice_muted[cn] & (1u << k))
                        continue;
                    if (c->vmixl & (1u << k))
                        dl += s * vol(v->voll) >> 15;
                    if (c->vmixr & (1u << k))
                        dr += s * vol(v->volr) >> 15;
                }
                block_input(c, cn, &sl, &sr);
                if (c->mmix & (1 << 3)) dl += sl * vol16(c->bvoll) >> 15;
                if (c->mmix & (1 << 2)) dr += sr * vol16(c->bvolr) >> 15;
                if (cn == 1) {                  /* core 0's output is core 1's external input */
                    if (c->mmix & (1 << 7)) dl += outl * vol16(c->avoll) >> 15;
                    if (c->mmix & (1 << 6)) dr += outr * vol16(c->avolr) >> 15;
                }
                outl = clamp16(clamp16(dl) * vol(c->mvoll) >> 15);
                outr = clamp16(clamp16(dr) * vol(c->mvolr) >> 15);
            }
            if (audio_stats)
                dstat_flush();
            mixbuf[2 * i] = (int16_t)outl;
            mixbuf[2 * i + 1] = (int16_t)outr;
        }
        pc_music_mix(mixbuf, n);        /* replacement music (pc_audio_mods.c) */
        pc_movie_mix(mixbuf, n);        /* full-screen movie sound (pc_movie.c) */
        if (audio_dev) {
            if (audio_stats) {
                Uint32 q = SDL_GetQueuedAudioSize(audio_dev);

                if (q == 0 && audio_started)
                    pc_log("audio: device underrun at sample %llu (%.2f s)",
                           (unsigned long long)pc_iop_samples, pc_iop_samples / (double)OUT_RATE);
                if (q >= OUT_TARGET_SAMPLES * 2)
                    audio_started = 1;
            }
            SDL_QueueAudio(audio_dev, mixbuf, n * 4);
        }
        if (audio_dump)
            fwrite(mixbuf, 4, n, audio_dump);
        samples -= n;
    }
}

int pc_spu2_interrupt_pending(void) { return trans_pending || (irq_pending && spu2_handler); }

void pc_spu2_interrupts(void)
{
    int ch;

    for (ch = 0; ch < 2; ch++)
        if (trans_pending & (1 << ch)) {
            trans_pending &= ~(1 << ch);
            if (trans_handler[ch])
                trans_handler[ch](ch, trans_data[ch]);
        }
    for (ch = 0; ch < 2; ch++)
        if (irq_pending & (1 << ch)) {
            irq_pending &= ~(1 << ch);
            if (spu2_handler)
                spu2_handler(1 << ch, spu2_data);
        }
}

/* ---- libsd ---- */

int iop_sceSdInit(int flag)
{
    (void)flag;
    memset(core, 0, sizeof(core));
    core[0].mmix = core[1].mmix = 0xffc;    /* every dry path on (wet ones are reverb) */
    trans_pending = irq_pending = 0;
    return 0;
}

static int is_voice_param(unsigned int entry) { return !(entry & 0x80) && (entry >> 8) <= 7; }

void iop_sceSdSetParam(unsigned short entry, unsigned short value)
{
    Core *c = &core[entry & 1];

    if (is_voice_param(entry)) {
        Voice *v = &c->v[((entry >> 1) & 31) % 24];

        if (audio_stats && (entry >> 8) <= 1) {
            int old = vol((entry >> 8) ? v->volr : v->voll);

            if (value & 0x8000)
                dstat.sweep++;
            if (v->phase != ENV_OFF && abs(v->last) * abs(vol(value) - old) / 0x3fff > CLICK_LEVEL)
                dstat.vol++;
        }
        if (audio_stats && (entry >> 8) == 5 && v->phase != ENV_OFF)
            dstat.env++;
        switch (entry >> 8) {
        case 0: v->voll = value; break;
        case 1: v->volr = value; break;
        case 2: v->pitch = value; break;
        case 3: v->adsr1 = value; break;
        case 4: v->adsr2 = value; break;
        case 5: v->env = value & 0x7fff; break;
        }
        return;
    }
    switch (entry & ~1u) {
    case 0x0800: c->mmix = value; break;
    case 0x0980: c->mvoll = value; break;
    case 0x0a80: c->mvolr = value; break;
    case 0x0d80: c->avoll = value; break;
    case 0x0e80: c->avolr = value; break;
    case 0x0f80: c->bvoll = value; break;
    case 0x1080: c->bvolr = value; break;
    }
}

unsigned short iop_sceSdGetParam(unsigned short entry)
{
    Core *c = &core[entry & 1];

    if (is_voice_param(entry)) {
        Voice *v = &c->v[((entry >> 1) & 31) % 24];

        switch (entry >> 8) {
        case 0: return v->voll;
        case 1: return v->volr;
        case 2: return v->pitch;
        case 3: return v->adsr1;
        case 4: return v->adsr2;
        case 5: return (unsigned short)v->env;
        }
        return 0;
    }
    switch (entry & ~1u) {
    case 0x0800: return c->mmix;
    case 0x0980: return c->mvoll;
    case 0x0a80: return c->mvolr;
    case 0x0d80: return c->avoll;
    case 0x0e80: return c->avolr;
    case 0x0f80: return c->bvoll;
    case 0x1080: return c->bvolr;
    }
    return 0;
}

void iop_sceSdSetSwitch(unsigned short entry, unsigned int bits)
{
    Core *c = &core[entry & 1];
    int k;

    bits &= 0xffffff;
    switch (entry & 0xff00) {
    case 0x1300: c->pmon = bits; break;
    case 0x1400: c->non = bits; break;
    case 0x1500:
        for (k = 0; k < 24; k++)
            if (bits & (1u << k))
                key_on(c, k);
        break;
    case 0x1600:
        for (k = 0; k < 24; k++)
            if ((bits & (1u << k)) && c->v[k].phase != ENV_OFF) {
                c->v[k].phase = ENV_RELEASE;
                c->v[k].env_wait = 0;
            }
        break;
    case 0x1800: c->vmixl = bits; break;
    case 0x1900: c->vmixel = bits; break;
    case 0x1a00: c->vmixr = bits; break;
    case 0x1b00: c->vmixer = bits; break;
    }
}

void iop_sceSdSetAddr(unsigned short entry, unsigned int address)
{
    Core *c = &core[entry & 1];

    address &= SPU_RAM_BYTES - 1;
    if (entry & 0x40) {
        Voice *v = &c->v[((entry >> 1) & 31) % 24];

        switch (entry >> 8) {
        case 0x20: v->ssa = address; break;
        case 0x21: v->lsa = address & ~15u; v->lsa_manual = 1; break;
        case 0x22: v->nax = address; break;
        }
        return;
    }
    switch (entry & 0xff00) {
    case 0x1f00: c->irqa = address; break;
    }
}

void iop_sceSdSetCoreAttr(unsigned short entry, unsigned short value)
{
    Core *c = &core[entry & 1];

    switch (entry & ~1u) {
    case 2: c->effect_enable = value; break;
    case 8:                             /* SD_C_NOISE_CLK */
        c->noise_clock = value & 0x3f;
        break;
    case 4:
        c->irq_enable = value;
        if (!value)
            c->irq_latched = 0;
        break;
    }
}

typedef struct { unsigned int core; int mode; short depth_left, depth_right; int delay, feedback; } SdEffectAttr;

void iop_sceSdSetEffectAttr(int c, SdEffectAttr *a)
{
    c &= 1;
    effect[c].mode = a->mode;
    effect[c].depth_left = a->depth_left;
    effect[c].depth_right = a->depth_right;
    effect[c].delay = a->delay;
    effect[c].feedback = a->feedback;
}

void iop_sceSdGetEffectAttr(int c, SdEffectAttr *a)
{
    c &= 1;
    a->core = c;
    a->mode = effect[c].mode;
    a->depth_left = effect[c].depth_left;
    a->depth_right = effect[c].depth_right;
    a->delay = effect[c].delay;
    a->feedback = effect[c].feedback;
}

void iop_sceSdClearEffectWorkArea(int c, int channel, int mode) { (void)c; (void)channel; (void)mode; }

int iop_sceSdVoiceTrans(int channel, int mode, void *memory, unsigned int spu_address, unsigned int size)
{
    channel &= 1;
    spu_address &= SPU_RAM_BYTES - 1;
    if (spu_address + size > SPU_RAM_BYTES)
        size = SPU_RAM_BYTES - spu_address;
    switch (mode & 3) {
    case 0: memcpy(&spu_ram[spu_address], memory, size); break;
    case 1: memcpy(memory, &spu_ram[spu_address], size); break;
    default: return 0;
    }
    trans_pending |= 1 << channel;
    return (int)size;
}

int iop_sceSdVoiceTransStatus(short channel, short wait) { (void)channel; (void)wait; return 1; }

int iop_sceSdBlockTrans(int channel, int mode, void *memory, int size)
{
    Core *c = &core[channel & 1];

    if ((mode & 3) == 2) {          /* stop */
        c->bt_active = 0;
        return 0;
    }
    if ((mode & 3) != 0)
        return -1;
    c->bt_mem = memory;
    c->bt_size = size & ~0x3ff;     /* whole 512-byte blocks in each half */
    c->bt_pos = 0;
    c->bt_loop = (mode & 0x10) != 0;
    c->bt_active = c->bt_size > 0;
    return 0;
}

int iop_sceSdBlockTransStatus(int channel, int wait)
{
    Core *c = &core[channel & 1];

    (void)wait;
    if (!c->bt_active)
        return 0;
    return ((c->bt_pos >= c->bt_size / 2) << 24) | ((uintptr_t)(c->bt_mem + c->bt_pos) & 0xffffff);
}

SdIntrHandler iop_sceSdSetSpu2IntrHandler(SdIntrHandler handler, void *data)
{
    SdIntrHandler old = spu2_handler;

    spu2_handler = handler;
    spu2_data = data;
    return old;
}

SdIntrHandler iop_sceSdSetTransIntrHandler(int channel, SdIntrHandler handler, void *data)
{
    SdIntrHandler old = trans_handler[channel & 1];

    trans_handler[channel & 1] = handler;
    trans_data[channel & 1] = data;
    return old;
}
