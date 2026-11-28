/*
 * PC port: plays a GIF stream recorded with XENO_PC_GIF_RECORD through the
 * software GS (pc/src/pc_gs.c, included whole) without the game.
 *
 *   gsreplay <file>            time the GS: wall time for the whole stream
 *   gsreplay <file> --hash     drain at every recorded present and print a
 *                              hash of all of local memory (bit-exactness)
 *   gsreplay <file> --gl [--hash]
 *                              the GPU GS alone (pc_gs_gl.inc); --hash hashes
 *                              the GPU's local memory
 *   gsreplay <file> --both     software and GPU GS from the same stream; at
 *                              every present compare GPU memory with the
 *                              software's on the pages no draw touched, the
 *                              CLUT loads and a display decode
 * --gl and --both need XENO_PC_GS_THREADS=0 (everything on this thread).
 *
 * XENO_PC_GS_THREADS works as in the game; XENO_REPLAY_DUMP_AT=<n> with
 * XENO_REPLAY_DUMP=<file> writes local memory after the n-th present and
 * stops; XENO_PC_PROFILE=<file> samples (ip, thread) pairs (pc/tools/
 * profsum.py). A watchdog dumps the worker state if nothing moves for 5 s.
 * XENO_REPLAY_WIDESCREEN=<fbp0>,<fbp1> replays with the widescreen 2D squeeze
 * (pc_widescreen; the two display buffers, in 2048-word pages);
 * XENO_REPLAY_SHOT_AT=<n>[,<n>...] with XENO_REPLAY_SHOT=<prefix> writes
 * <prefix><n>.ppm after those presents: the buffer context 1 drew last
 * (software GS).
 * Build: see pc/README.md ("Software GS").
 */
#define _GNU_SOURCE
#include <stdarg.h>
#include <sys/mman.h>
#include <time.h>

#include "../src/pc_gs.c"

int pc_trace;

/* pc_platform.h routes pthread_create through pc_fpu.c (not linked here) */
#undef pthread_create
int pc_pthread_create(pthread_t *restrict t, const pthread_attr_t *restrict attr,
                      void *(*fn)(void *), void *restrict arg)
{
    return pthread_create(t, attr, fn, arg);
}

void pc_vif_dump(const char *why) { (void)why; }     /* pc_vu1.c, for gif_xgkick */

/* XENO_PC_PROFILE=<file>: like the game's profiler (pc_core.c), with the
 * thread: pairs of (instruction pointer, thread id). */
#include <signal.h>
#include <sys/time.h>
#include <ucontext.h>
static uint32_t *prof_buf;
static volatile unsigned int prof_n;
#define PROF_MAX (4u << 20)

static void prof_handler(int sig, siginfo_t *si, void *uc)
{
    unsigned int n = __atomic_fetch_add(&prof_n, 1, __ATOMIC_RELAXED);

    if (n < PROF_MAX) {
        prof_buf[n * 2] = (uint32_t)((ucontext_t *)uc)->uc_mcontext.gregs[REG_EIP];
        prof_buf[n * 2 + 1] = (uint32_t)syscall(SYS_gettid);
    }
}

static void prof_write(void)
{
    FILE *f = fopen(getenv("XENO_PC_PROFILE"), "wb");
    unsigned int n = prof_n < PROF_MAX ? prof_n : PROF_MAX;

    if (f) {
        fwrite(prof_buf, 8, n, f);
        fclose(f);
    }
}

static void prof_start(void)
{
    struct sigaction sa;
    struct itimerval it = { { 0, 1000 }, { 0, 1000 } };

    if (!getenv("XENO_PC_PROFILE"))
        return;
    prof_buf = malloc(PROF_MAX * 8);
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = prof_handler;
    sa.sa_flags = SA_SIGINFO | SA_RESTART;
    sigaction(SIGPROF, &sa, NULL);
    setitimer(ITIMER_PROF, &it, NULL);
    atexit(prof_write);
}

void pc_log(const char *fmt, ...)
{
    va_list ap;

    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
}

/* watchdog: no progress for 5 s -> dump the rasterizer state and exit */
static volatile unsigned int progress;

static void *watchdog(void *arg)
{
    unsigned int last = ~0u;
    int still = 0, k;

    (void)arg;
    for (;;) {
        sleep(1);
        if (progress != last) {
            last = progress;
            still = 0;
            continue;
        }
        if (++still < 5)
            continue;
        fprintf(stderr, "watchdog: stuck; ring_w %u gq_r %u gq_w %u\n", ring_w, gq_r, gq_w);
        for (k = 0; k < nworkers; k++) {
            unsigned int r = ring_r(k);
            const GsCmd *c = &ring[r % RING];
            fprintf(stderr, "  worker %d: r %u kind %d type %d dep %u ymin %d ymax %d\n", k, r, c->kind, c->type, c->dep, c->ymin, c->ymax);
        }
        _exit(3);
    }
    return NULL;
}

static uint64_t hash_mem(void)
{
    uint64_t h = 0xcbf29ce484222325ull;
    uint32_t i;

    for (i = 0; i < GS_MEM_WORDS; i++)
        h = (h ^ gs_mem[i]) * 0x100000001b3ull;
    return h;
}

/* --both with XENO_REPLAY_SELFTEST=1: uploads in every format, local copies
 * between formats and a widescreen frame-buffer upload, fed through the GS
 * registers to both GSes, then compared (what the recordings do not cover). */
static uint32_t st_rng = 12345;
static uint32_t st_rand(void) { st_rng = st_rng * 1103515245u + 12345u; return st_rng >> 8 ^ st_rng << 13; }

static void st_upload(uint32_t bp, uint32_t bw, uint32_t psm, uint32_t x, uint32_t y, uint32_t w, uint32_t h, int partial)
{
    uint64_t bytes = (uint64_t)w * h * psm_bits_trx(psm) / 8, i;

    gs_write_reg(0x50, (uint64_t)bp << 32 | (uint64_t)bw << 48 | (uint64_t)psm << 56);
    gs_write_reg(0x51, (uint64_t)x << 32 | (uint64_t)y << 48);
    gs_write_reg(0x52, (uint64_t)w | (uint64_t)h << 32);
    gs_write_reg(0x53, 0);
    if (partial)
        bytes /= 3;
    for (i = 0; i < (bytes + 7) / 8; i++)
        gs_write_reg(0x54, (uint64_t)st_rand() | (uint64_t)st_rand() << 32);
}

static void st_copy(uint32_t sbp, uint32_t sbw, uint32_t spsm, uint32_t sx, uint32_t sy,
                    uint32_t dbp, uint32_t dbw, uint32_t dpsm, uint32_t dx, uint32_t dy, uint32_t w, uint32_t h)
{
    gs_write_reg(0x50, sbp | (uint64_t)sbw << 16 | (uint64_t)spsm << 24 | (uint64_t)dbp << 32 | (uint64_t)dbw << 48 | (uint64_t)dpsm << 56);
    gs_write_reg(0x51, sx | (uint64_t)sy << 16 | (uint64_t)dx << 32 | (uint64_t)dy << 48);
    gs_write_reg(0x52, (uint64_t)w | (uint64_t)h << 32);
    gs_write_reg(0x53, 2);
}

static int selftest(void)
{
    static const uint32_t psms[] = { PSMCT32, PSMCT24, PSMCT16, PSMCT16S, PSMT8, PSMT4, PSMT8H, PSMT4HL, PSMT4HH,
                                     PSMZ32, PSMZ24, PSMZ16, PSMZ16S };
    unsigned int k, j, pages, rows, rows_bad, bad, total = 0;

    memset(gs_mem, 0, sizeof(gs_mem));      /* both start from zeros */
    gsgl_compare_begin();
    {
        static uint32_t z[GS_MEM_WORDS];
        GL(glBindBuffer)(GL_SHADER_STORAGE_BUFFER, gl_mem);
        GL(glBufferSubData)(GL_SHADER_STORAGE_BUFFER, 0, sizeof(z), z);
    }
    for (k = 0; k < sizeof(psms) / sizeof(psms[0]); k++) {
        uint32_t bp = 2048 + k * 1024;      /* 32 pages each */

        st_upload(bp, 4, psms[k], 3, 5, 200, 61, 0);       /* odd offsets and sizes */
        st_upload(bp, 4, psms[k], 250, 70, 7, 3, 0);
        st_upload(bp, 4, psms[k], 100, 90, 33, 17, 1);     /* cut short, then a new one */
        st_upload(bp, 2, psms[k], 2040, 2045, 20, 9, 0);   /* wraps at 2048 */
    }
    bad = gsgl_compare(&pages, &rows, &rows_bad);
    printf("selftest uploads: %u words differ (%u pages)\n", bad, pages);
    total += bad;
    for (k = 0; k < sizeof(psms) / sizeof(psms[0]); k++)
        for (j = 0; j < sizeof(psms) / sizeof(psms[0]); j += 3)
            st_copy(2048 + k * 1024, 4, psms[k], 1 + j, 2, 2048 + j * 1024, 4, psms[j], 40 + k, 3 + k, 70, 33);
    st_copy(2048, 4, PSMCT32, 0, 0, 2048, 4, PSMCT32, 5, 3, 64, 40);   /* overlapping */
    bad = gsgl_compare(&pages, &rows, &rows_bad);
    printf("selftest copies: %u words differ (%u pages)\n", bad, pages);
    total += bad;
    for (k = 0; k < 40; k++) {              /* CLUT loads: CSM1/CSM2, CT32/CT16, T8/T4, CSA */
        uint32_t psm = k & 1 ? PSMT4 : PSMT8, cpsm = k & 2 ? PSMCT16 : PSMCT32, csm = (k >> 2) & 1;
        uint64_t tex0 = (uint64_t)psm << 20 | (uint64_t)(2048 + (k % 8) * 4) << 37 | (uint64_t)cpsm << 51 |
                        (uint64_t)csm << 55 | (uint64_t)((k * 7) & 31) << 56 | (uint64_t)1 << 61;

        gs_write_reg(0x1C, (uint64_t)4 | (uint64_t)(k & 3) << 6 | (uint64_t)(k % 5) << 12);    /* TEXCLUT */
        gs_write_reg(0x06, tex0);
    }
    bad = gsgl_compare(&pages, &rows, &rows_bad);
    printf("selftest clut: %u rows, %u differ\n", rows, rows_bad);
    total += rows_bad + (rows != 40);
    pc_widescreen = 1;                      /* full-width upload into a displayed buffer */
    gs_ws_note_display(64, 8, 448);
    st_upload(64 * 32, 8, PSMCT32, 0, 0, 512, 448, 0);
    pc_widescreen = 0;
    bad = gsgl_compare(&pages, &rows, &rows_bad);
    printf("selftest widescreen upload (squeezes %u): %u words differ\n", gsgl_stat[3], bad);
    total += bad + (gsgl_stat[3] != 1);
    printf("selftest: %s\n", total ? "FAILED" : "ok");
    return total != 0;
}

static double now(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}

int main(int argc, char **argv)
{
    FILE *f;
    uint32_t h[3], cap = 0;
    void *buf = NULL;
    int do_hash = 0, mode_gl = 0, k;
    unsigned long long cmp_bad = 0, cmp_clut = 0, cmp_clut_bad = 0, cmp_dec_bad = 0;
    unsigned int cmp_min_pages = ~0u;
    double cmp_psnr = 99;
    unsigned long long cmp_px = 0, cmp_bad8 = 0, cmp_frames = 0;
    unsigned int presents = 0, first = 0;
    unsigned int dump_at = getenv("XENO_REPLAY_DUMP_AT") ? (unsigned)atoi(getenv("XENO_REPLAY_DUMP_AT")) : 0;
    double t0;

    for (k = 2; k < argc; k++) {
        if (!strcmp(argv[k], "--hash"))
            do_hash = 1;
        else if (!strcmp(argv[k], "--gl"))
            mode_gl = 1;
        else if (!strcmp(argv[k], "--both"))
            mode_gl = 2;
        else
            argc = 0;
    }
    if (argc < 2) {
        fprintf(stderr, "usage: gsreplay <file> [--hash] [--gl | --both]\n");
        return 2;
    }
    if (mode_gl && (nworkers || gif_threaded)) {
        fprintf(stderr, "gsreplay: --gl / --both need XENO_PC_GS_THREADS=0\n");
        return 2;
    }
    /* GS privileged registers (FINISH writes CSR) */
    if (mmap((void *)0x12000000, 0x2000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == MAP_FAILED) {
        perror("mmap");
        return 1;
    }
    f = fopen(argv[1], "rb");
    if (!f || fread(h, 4, 3, f) != 3 || h[0] != 0x47535231u) {
        fprintf(stderr, "%s: not a GIF recording\n", argv[1]);
        return 1;
    }
    first = h[1];
    rec_state(f, 0);
    if (mode_gl) {
        if (!gsgl_init(NULL))
            return 1;
        gs_gl = mode_gl;
        gs_sw_off = mode_gl == 1;
        if (mode_gl == 2 && getenv("XENO_REPLAY_SELFTEST"))
            return selftest();
        if (mode_gl == 2)
            gsgl_compare_begin();
    }
    setvbuf(f, NULL, _IOFBF, 1 << 20);
    prof_start();
    {
        pthread_t wd;
        pthread_create(&wd, NULL, watchdog, NULL);
    }
    if (getenv("XENO_REPLAY_WIDESCREEN")) {
        unsigned int p0 = 0, p1 = 0;

        sscanf(getenv("XENO_REPLAY_WIDESCREEN"), "%u,%u", &p0, &p1);
        pc_widescreen = 1;
        gs_ws_note_display(p1, 8, 448);
        gs_ws_note_display(p0, 8, 448);
    }
    t0 = now();
    while (fread(h, 4, 3, f) == 3) {
        if (h[0] == REC_GIF) {
            uint32_t n = h[2];

            if (n > cap) {
                cap = n;
                buf = realloc(buf, (size_t)cap * 16);
            }
            if (fread(buf, 16, n, f) != n)
                break;
            gif_transfer((int)h[1], buf, n);
            progress++;
        } else if (h[0] == REC_RESET) {
            gif_reset_paths();
        } else if (h[0] == REC_PRESENT) {
            presents++;
            gsgl_present_no = presents;
            progress++;
            if (gs_gl == 1)
                gsgl_hdtex_frame();     /* HD texture pack (XENO_PC_TEXTURE_DIR): uploads, evictions */
            if (getenv("XENO_REPLAY_SPLITS") && presents % 60 == 0) {   /* time per 60 presents */
                static double last;
                double t = now();

                static unsigned long long ld, lw;
                static unsigned int lf;
                unsigned long long d = 0, wn = 0;
                int k;

                for (k = 0; k < nworkers; k++) {
                    d += gs_wstat[k].dep;
                    wn += gs_wstat[k].ndep;
                }
                fprintf(stderr, "presents %u-%u: %.3f s | feedback %u | dep waits %llu, %.2f Gcyc/worker | prims %u\n", presents - 59, presents,
                        t - (last ? last : t0), pc_stat_feedback[0] + pc_stat_feedback[1] + pc_stat_feedback[2] - lf,
                        nworkers ? (wn - lw) / nworkers : 0, nworkers ? (d - ld) / 1e9 / nworkers : 0, gs_stat_prims);
                gs_stat_prims = 0;
                lf = pc_stat_feedback[0] + pc_stat_feedback[1] + pc_stat_feedback[2];
                ld = d;
                lw = wn;
                last = t;
            }
            if (mode_gl == 2) {
                unsigned int pages, rows, rows_bad, bad = gsgl_compare(&pages, &rows, &rows_bad);
                unsigned int dec = gsgl_check_decode();

                cmp_bad += bad;
                cmp_clut += rows;
                cmp_clut_bad += rows_bad;
                cmp_dec_bad += dec;
                if (pages < cmp_min_pages)
                    cmp_min_pages = pages;
                cmp_frames += gsgl_compare_frames(presents, &cmp_psnr, &cmp_px, &cmp_bad8);
                if (bad || rows_bad || dec || presents % 60 == 0)
                    printf("present %u (frame %u): %u pages compared, %u words differ | clut rows %u, %u differ | decode %u differ\n",
                           presents, h[1], pages, bad, rows, rows_bad, dec);
            }
            if (do_hash && mode_gl == 1) {
                static uint32_t *m;
                uint64_t hh = 0xcbf29ce484222325ull;
                uint32_t i;

                if (!m)
                    m = malloc(sizeof(gs_mem));
                gsgl_read_mem(m);
                for (i = 0; i < GS_MEM_WORDS; i++)
                    hh = (hh ^ m[i]) * 0x100000001b3ull;
                printf("%u %016llx\n", h[1], (unsigned long long)hh);
            } else if (do_hash) {
                gs_flush();
                printf("%u %016llx\n", h[1], (unsigned long long)hash_mem());
            }
            if (getenv("XENO_REPLAY_TRACE_AT"))     /* log every draw of present n */
                gs_trace_draws = (unsigned)atoi(getenv("XENO_REPLAY_TRACE_AT")) == presents + 1 ? 1 << 30 : 0;
            if (getenv("XENO_REPLAY_SHOT_AT")) {   /* frame dumps (see the header) */
                const char *l = getenv("XENO_REPLAY_SHOT_AT");

                while (*l) {
                    if ((unsigned)atoi(l) == presents) {
                        char name[512];
                        uint32_t fbp = gs_draw_fbp();
                        FILE *o;
                        int x, y;

                        gs_flush();
                        if (mode_gl == 1)           /* the GPU's memory (software GS off) */
                            gsgl_read_mem(gs_mem);
                        snprintf(name, sizeof name, "%s%u.ppm", getenv("XENO_REPLAY_SHOT"), presents);
                        o = fopen(name, "wb");
                        fprintf(o, "P6\n512 448\n255\n");
                        for (y = 0; y < 448; y++)
                            for (x = 0; x < 512; x++) {
                                uint32_t c = gs_read_pixel32(fbp * 32, 8, PSMCT32, x, y);

                                fputc(c & 255, o);
                                fputc((c >> 8) & 255, o);
                                fputc((c >> 16) & 255, o);
                            }
                        fclose(o);
                        fprintf(stderr, "shot %s (fbp %u)\n", name, fbp);
                    }
                    while (*l && *l != ',')
                        l++;
                    if (*l)
                        l++;
                }
            }
            if (dump_at == presents) {     /* XENO_REPLAY_DUMP_AT=<n> XENO_REPLAY_DUMP=<file>: local memory after the n-th present */
                FILE *o = fopen(getenv("XENO_REPLAY_DUMP"), "wb");

                gs_flush();
                fwrite(gs_mem, 4, GS_MEM_WORDS, o);
                fclose(o);
                break;
            }
        } else {
            break;
        }
    }
    gs_flush();
    if (mode_gl)
        GL(glFinish)();
    if (mode_gl == 2)
        printf("compare: %llu words differ (at least %u of %u pages compared per present), clut rows %llu compared, %llu differ, decode %llu differ\n",
               cmp_bad, cmp_min_pages, NPAGES, cmp_clut, cmp_clut_bad, cmp_dec_bad);
    if (mode_gl == 2)
        printf("frames: %llu target frames compared, %.4f%% of pixels off by more than 8, worst PSNR %.1f dB\n",
               cmp_frames, cmp_px ? 100.0 * cmp_bad8 / cmp_px : 0, cmp_psnr);
    if (mode_gl)
        gsgl_report();
    if (mode_gl)
        fprintf(stderr, "gsgl: uploads %u, copies %u, clut rows %u, squeezes %u\n", gsgl_stat[0], gsgl_stat[1], gsgl_stat[2], gsgl_stat[3]);
    {
        double t = now() - t0;

        {
            int k;
            for (k = 0; k < nworkers; k++)
                fprintf(stderr, "worker %2d: idle %.2f, dependency waits %.2f (%llu), transfer barriers %.2f, self-feedback draws %.2f Gcyc\n", k,
                        gs_wstat[k].idle / 1e9, gs_wstat[k].dep / 1e9, gs_wstat[k].ndep, gs_wstat[k].barrier / 1e9, gs_wstat[k].feedback / 1e9);
        }
        fprintf(stderr, "feedback draws: bands %u, strips %u, alone %u\n", pc_stat_feedback[0], pc_stat_feedback[1], pc_stat_feedback[2]);
        fprintf(stderr, "%u presents from frame %u in %.3f s: %.1f presents/s (real time = 60), workers %d, final %016llx\n",
                presents, first, t, presents / t, nworkers, (unsigned long long)hash_mem());
    }
    return 0;
}
