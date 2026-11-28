/*
 * PC port: the window, the displayed frame and the controller.
 *
 * At every vsync the frame buffer the GS display circuit points at (PMODE,
 * DISPFB1/2, DISPLAY1/2) is read out of GS local memory and shown in an SDL
 * window scaled to keep the 4:3 picture. The keyboard and the first game
 * controller drive the PS2 pad in port 1.
 *
 * Environment:
 *   XENO_PC_HEADLESS=1      no window (frames are still produced)
 *   XENO_PC_SHOT_DIR=<dir>  write every XENO_PC_SHOT_EVERY-th frame (default
 *                           60) there as frame_NNNNN.ppm
 *   XENO_PC_SHOT_FROM/_TO   only dump frames in this range
 *   XENO_PC_SCALE=<n>       initial window scale (default 2)
 *   XENO_PC_WIDESCREEN=1    Hor+ 16:9: the camera widens its field of view and
 *                           draws squeezed into the 4:3 frame buffer, the GS
 *                           squeezes 2D to match (pc_gs.c), and the frame is
 *                           shown (and dumped) stretched to 16:9
 *
 *   XENO_PC_AUTOPAD=<script> scripted pad input for unattended runs:
 *                           "frame:BUTTON[+BUTTON...][/frames],..." e.g.
 *                           "2100:START,2400:CROSS/10" (default hold 6 frames);
 *                           LSUP/LSDOWN/LSLEFT/LSRIGHT push the left stick
 *
 *   XENO_PC_FULLSCREEN=1    start fullscreen (F11 or Alt+Enter toggles it;
 *                           Escape leaves it; closing the window quits)
 *
 * Keyboard: arrows = d-pad, Enter = Start, Backspace = Select, Z/X/A/S =
 * Cross/Circle/Square/Triangle, Q/W = L1/R1, 1/2 = L2/R2, I/J/K/L = left
 * stick.
 */
#include <SDL2/SDL.h>

#include "pc_movie.h"
#include <pthread.h>
#include <time.h>
#ifndef _WIN32
#include <semaphore.h>
#include <signal.h>
#include <unistd.h>
#endif

#include "pc_platform.h"
#include "pc_fbimg.h"
#include "pc_gs.h"

#define REG64(a) (*(volatile uint64_t *)(uintptr_t)(a))

static SDL_Window *win;
static SDL_Renderer *ren;
static SDL_Texture *tex;
static int tex_w, tex_h;
static int headless;
static const char *shot_dir;
static int shot_every = 60;
static unsigned int shot_from, shot_to = ~0u;    /* XENO_PC_SHOT_FROM / XENO_PC_SHOT_TO: frame range */
static unsigned int frame_no;
static uint32_t *pixels;
static SDL_GameController *pad;
extern int pc_widescreen;               /* pc_gs.c */
int gsgl_wanted(void);                  /* pc_gs_gl.inc: XENO_PC_RENDERER=gl */
int gsgl_context(void);
void gsgl_release(void);
void gsgl_set_windowed(int on);
int gsgl_present_init(SDL_Window *win, int snapshots);
void gsgl_present_snapshot(const uint32_t *rgba, int w, int h);
void gsgl_present_draw(double aspect);
int pc_timing_log_on(void);
static int glpresent;                   /* the window shows the GPU GS's frames itself */
void gs_ws_note_display(uint32_t fbp_pages, uint32_t fbw, uint32_t height);
/* logical output size: 4:3 (640x480) or 16:9 (854x480); SDL letterboxes a
 * window of another shape */
#define OUT_W (pc_widescreen ? 854 : 640)
#define OUT_H 480

/* pad state shared with scePadRead (game threads) */
static volatile uint16_t pc_buttons;    /* active-high PS2 bit order (byte2 | byte3 << 8) */
static volatile uint8_t pc_sticks[4] = { 0x80, 0x80, 0x80, 0x80 };   /* RX RY LX LY */

void pc_video_init(void)
{
    const char *s = getenv("XENO_PC_SHOT_DIR");
    int scale = getenv("XENO_PC_SCALE") ? atoi(getenv("XENO_PC_SCALE")) : 2;

    headless = getenv("XENO_PC_HEADLESS") && *getenv("XENO_PC_HEADLESS") == '1';
    shot_dir = s && *s ? s : NULL;
    if (getenv("XENO_PC_SHOT_EVERY"))
        shot_every = atoi(getenv("XENO_PC_SHOT_EVERY")) > 0 ? atoi(getenv("XENO_PC_SHOT_EVERY")) : 60;
    if (getenv("XENO_PC_SHOT_FROM"))
        shot_from = (unsigned int)atoi(getenv("XENO_PC_SHOT_FROM"));
    if (getenv("XENO_PC_SHOT_TO"))
        shot_to = (unsigned int)atoi(getenv("XENO_PC_SHOT_TO"));
    pixels = calloc(1024 * 1024, 4);
    if (headless) {
        if (gsgl_wanted()) {    /* the GPU GS still needs its (hidden) GL context */
            SDL_SetHint(SDL_HINT_NO_SIGNAL_HANDLERS, "1");
            if (gsgl_context())
                gsgl_release();
        }
        return;
    }
    /* SDL must not turn Ctrl+C / SIGTERM into SDL_QUIT events (nobody reads
     * them while no frame is presented): install_quit_signals handles them;
     * the pad keeps working while another window has the focus. */
    SDL_SetHint(SDL_HINT_NO_SIGNAL_HANDLERS, "1");
    SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
    /* Keep the compositor running under a fullscreen window. SDL asks it to step
     * aside by default (_NET_WM_BYPASS_COMPOSITOR); on KDE X11 with NVIDIA PRIME
     * (the GTX 1050 Ti laptop) KWin's teardown then crashed nvidia_drv.so inside
     * FreeResource and took the X server down within seconds of going fullscreen. */
    SDL_SetHint(SDL_HINT_VIDEO_X11_NET_WM_BYPASS_COMPOSITOR, "0");
    /* XENO_PC_RENDERER=gl: the GS's GL context is made here and handed to
     * the GIF thread (pc_gs_gl.inc). The window then gets a GL context of its
     * own sharing the GS's objects and draws the GPU's frames (at
     * XENO_PC_GL_SCALE) itself, with no SDL renderer; without one it falls
     * back to the readback and the renderer. */
    {
        int glctx = 0;

        if (gsgl_wanted()) {
            gsgl_set_windowed(!getenv("XENO_PC_GL_READBACK"));
            glctx = gsgl_context();
        }
        /* Nintendo pads report A as the button labelled A (SDL2's default,
         * set here so the controller layout mapping can rely on it) */
        SDL_SetHint("SDL_GAMECONTROLLER_USE_BUTTON_LABELS", "1");
        if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMECONTROLLER) != 0) {
            pc_log("SDL_Init failed (%s): running headless", SDL_GetError());
            if (glctx)
                gsgl_release();
            headless = 1;
            return;
        }
        if (scale < 1)
            scale = 1;
        win = SDL_CreateWindow("Xenosaga Episode I", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
                               OUT_W * scale, OUT_H * scale, SDL_WINDOW_RESIZABLE | (glctx ? SDL_WINDOW_OPENGL : 0));
        if (win && glctx && !getenv("XENO_PC_GL_READBACK") &&
            gsgl_present_init(win, shot_dir != NULL)) {
            glpresent = 1;
            return;
        }
        if (glctx) {
            gsgl_set_windowed(0);
            gsgl_release();
        }
    }
    ren = win ? SDL_CreateRenderer(win, -1, SDL_RENDERER_ACCELERATED) : NULL;
    if (!ren && win)
        ren = SDL_CreateRenderer(win, -1, 0);
    if (!win || !ren) {
        pc_log("cannot open a window (%s): running headless", SDL_GetError());
        headless = 1;
        return;
    }
    SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, "linear");
    SDL_RenderSetLogicalSize(ren, OUT_W, OUT_H);
}

static void write_ppm_to(const char *path, int w, int h);

static void write_ppm(int w, int h)
{
    char path[1024];

    snprintf(path, sizeof(path), "%s/frame_%05u.ppm", shot_dir, frame_no);
    write_ppm_to(path, w, h);
}

/* ---- XENO_PC_CONTROL=<file>: drive a running game from outside ----
 * Lines appended to the file are read once per frame:
 *   CIRCLE  /  START+TRIANGLE/6  /  LSUP/120   buttons (autopad names), held
 *                                               for /N frames (default 6)
 *   shot NAME                                  writes NAME.ppm (the shown
 *                                               frame) next to the file
 *   trace [N]                                  logs the next N GS draws
 *   fight                                      starts a battle with a field enemy
 *   gameover                                   opens the battle-lost menu (test)
 *   event N                                    starts event script N (as the debug menu's
 *                                               "Run event"; game.c GameDrawSync)
 *   record NAME [frames]                       records the GIF stream (gsreplay)
 *                                               from the next frame to NAME.gif
 * <file>.frame holds the current frame number. */
volatile int pc_jump_event;            /* "event N": read by GameDrawSync */
volatile int pc_test_fight_request;    /* "fight": read by GameDrawSync */
static char ctl_shot[256];
static int ctl_shot_pending;
static uint32_t ctl_bits;
static unsigned int ctl_until;

static uint32_t autopad_parse_bits(const char *p, size_t n);
void pc_buttons_pad_map(uint16_t *a, uint16_t *b, uint16_t *x, uint16_t *y);  /* pc_buttons.c */

static void control_poll(void)
{
    static FILE *f;
    static const char *path;
    static char line[512];
    static size_t len;
    int c;

    if (!path) {
        path = getenv("XENO_PC_CONTROL");
        if (!path)
            path = "";
    }
    if (!*path)
        return;
    if (!f) {
        f = fopen(path, "r");
        if (!f)
            return;
    }
    clearerr(f);
    while ((c = fgetc(f)) != EOF) {
        if (c != '\n') {
            if (len < sizeof(line) - 1)
                line[len++] = (char)c;
            continue;
        }
        line[len] = 0;
        len = 0;
        if (strncmp(line, "shot ", 5) == 0) {
            const char *slash = strrchr(path, '/');
            int dl = slash ? (int)(slash - path) : 1;

            snprintf(ctl_shot, sizeof(ctl_shot), "%.*s/%s.ppm", dl, slash ? path : ".", line + 5);
            ctl_shot_pending = 1;
        } else if (strncmp(line, "record ", 7) == 0) {
            /* record NAME [frames]: GIF stream for gsreplay, next to the file */
            extern void gs_record_start(const char *path, unsigned int frames);
            const char *slash = strrchr(path, '/');
            int dl = slash ? (int)(slash - path) : 1;
            char name[256], out[1024];
            unsigned int frames = 0;

            if (sscanf(line + 7, "%255s %u", name, &frames) >= 1) {
                snprintf(out, sizeof(out), "%.*s/%s.gif", dl, slash ? path : ".", name);
                gs_record_start(out, frames);
            }
        } else if (strncmp(line, "event ", 6) == 0) {
            extern volatile int pc_jump_event;  /* src/main/game.c GameDrawSync */

            pc_jump_event = atoi(line + 6);
            pc_log("control: starting event %d", pc_jump_event);
        } else if (strcmp(line, "gameover") == 0) {
            extern volatile int pc_test_fight_request;

            pc_test_fight_request = 2;
        } else if (strcmp(line, "fight") == 0) {
            extern volatile int pc_test_fight_request;  /* src/main/game.c GameDrawSync */

            pc_test_fight_request = 1;
            pc_log("control: encounter with a field enemy");
        } else if (strncmp(line, "trace", 5) == 0) {
            extern int gs_trace_draws;      /* log the next frames' draws (pc_gs.c) */

            gs_trace_draws = line[5] ? atoi(line + 6) : 3000;
            pc_log("control: tracing draws from frame %u", frame_no);
        } else if (line[0]) {
            char *sl = strchr(line, '/');
            unsigned int hold = sl ? (unsigned int)atoi(sl + 1) : 6;

            ctl_bits = autopad_parse_bits(line, sl ? (size_t)(sl - line) : strlen(line));
            ctl_until = frame_no + hold;
        }
    }
    if (frame_no % 30 == 0) {
        char fp[1100];
        FILE *o;

        snprintf(fp, sizeof(fp), "%s.frame", path);
        if ((o = fopen(fp, "w")) != NULL) {
            fprintf(o, "%u\n", frame_no);
            fclose(o);
        }
    }
}

static void write_ppm_to(const char *path, int w, int h)
{
    FILE *f;
    int i;

    f = fopen(path, "wb");
    if (!f)
        return;
    if (pc_widescreen) {
        /* as displayed: the anamorphic buffer stretched to 16:9 (854x480),
         * bilinear horizontally, nearest vertically */
        int ow = OUT_W, oh = OUT_H, x, y;

        fprintf(f, "P6 %d %d 255\n", ow, oh);
        for (y = 0; y < oh; y++) {
            const uint32_t *row = pixels + (size_t)(y * h / oh) * w;

            for (x = 0; x < ow; x++) {
                float sx = (x + 0.5f) * w / ow - 0.5f;
                int x0 = sx < 0 ? 0 : (int)sx, x1 = x0 + 1 < w ? x0 + 1 : w - 1, k;
                float fr = sx < 0 ? 0 : sx - x0;
                unsigned char rgb[3];

                for (k = 0; k < 3; k++)
                    rgb[k] = (unsigned char)(((row[x0] >> (8 * k)) & 255) * (1 - fr) + ((row[x1] >> (8 * k)) & 255) * fr + 0.5f);
                fwrite(rgb, 1, 3, f);
            }
        }
        fclose(f);
        return;
    }
    fprintf(f, "P6 %d %d 255\n", w, h);
    for (i = 0; i < w * h; i++) {
        uint32_t c = pixels[i];
        unsigned char rgb[3] = { (unsigned char)c, (unsigned char)(c >> 8), (unsigned char)(c >> 16) };
        fwrite(rgb, 1, 3, f);
    }
    fclose(f);
}

static uint16_t autopad_buttons(unsigned int frame);
static int autopad_lx = 0x80, autopad_ly = 0x80;   /* left stick from XENO_PC_AUTOPAD (LSUP ...) */

static void set_fullscreen(int on)
{
    SDL_SetWindowFullscreen(win, on ? SDL_WINDOW_FULLSCREEN_DESKTOP : 0);
    SDL_ShowCursor(on ? SDL_DISABLE : SDL_ENABLE);
}

/*
 * Called before the process exits.
 * Closing a fullscreen OpenGL window crashed the X server on the Pop!_OS
 * laptop (KDE X11, NVIDIA PRIME, driver 580): nvidia_drv.so faults in
 * FreeResource when the window is freed while still fullscreen. Leave
 * fullscreen and unmap it first, and give X a moment before it goes.
 */
static void close_window_safely(void)
{
    Uint32 t0;
    SDL_Event e;

    if (!win)
        return;
    if (SDL_GetWindowFlags(win) & SDL_WINDOW_FULLSCREEN)
        SDL_SetWindowFullscreen(win, 0);
    SDL_HideWindow(win);
    for (t0 = SDL_GetTicks(); SDL_GetTicks() - t0 < 300;) {
        while (SDL_PollEvent(&e))
            ;
        SDL_Delay(10);
    }
}

#ifndef _WIN32
/*
 * SIGTERM / SIGINT / SIGHUP (kill, Ctrl+C, Steam's Stop, a closed terminal)
 * used to end the process at once, skipping close_window_safely, and on the
 * Pop!_OS laptop the X server then crashed freeing the fullscreen GL window.
 * The handler only records the signal; the device thread, which owns the
 * window, closes it safely at its next vsync and exits. A watchdog ends the
 * process anyway after 3 s if that thread is stuck, and a second signal ends
 * it at once.
 */
static volatile sig_atomic_t quit_signal;
static sem_t quit_sem;

static void quit_signal_handler(int sig)
{
    if (quit_signal)
        _exit(128 + sig);
    quit_signal = sig;
    sem_post(&quit_sem);
}

static void *quit_watchdog(void *arg)
{
    struct timespec t = { 3, 0 };

    (void)arg;
    while (sem_wait(&quit_sem) != 0)
        ;
    while (nanosleep(&t, &t) != 0)
        ;
    _exit(128 + quit_signal);
    return NULL;
}

static void install_quit_signals(void)
{
    struct sigaction sa;
    pthread_t t;

    if (sem_init(&quit_sem, 0, 0) != 0 || pthread_create(&t, NULL, quit_watchdog, NULL) != 0)
        return;
    pthread_detach(t);
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = quit_signal_handler;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGHUP, &sa, NULL);
}

static void check_quit_signal(void)
{
    if (quit_signal) {
        int sig = quit_signal;

        pc_log("signal %d: closing the window", sig);
        close_window_safely();
        exit(128 + sig);
    }
}
#else
static void install_quit_signals(void) {}
static void check_quit_signal(void) {}
#endif

static void handle_events(void)
{
    SDL_Event e;
    const Uint8 *k;
    uint16_t b = 0;
    int lx = 0x80, ly = 0x80, rx = 0x80, ry = 0x80;

    while (SDL_PollEvent(&e)) {
        if (e.type == SDL_QUIT) {
            pc_log("window closed");
            close_window_safely();
            exit(0);
        }
        /* F11 or Alt+Enter: fullscreen on/off; Escape only leaves it (it
         * used to quit, which a stray key press did) */
        if (e.type == SDL_KEYDOWN && !e.key.repeat &&
            (e.key.keysym.sym == SDLK_F11 || e.key.keysym.sym == SDLK_ESCAPE ||
             (e.key.keysym.sym == SDLK_RETURN && (e.key.keysym.mod & KMOD_ALT)))) {
            int fs = (SDL_GetWindowFlags(win) & SDL_WINDOW_FULLSCREEN) != 0;

            if (e.key.keysym.sym != SDLK_ESCAPE || fs)
                set_fullscreen(!fs);
        }
        if (e.type == SDL_CONTROLLERDEVICEADDED && !pad) {
            pad = SDL_GameControllerOpen(e.cdevice.which);
            if (pad)
                pc_log("controller: %s", SDL_GameControllerName(pad));
        }
        if (e.type == SDL_CONTROLLERDEVICEREMOVED && pad &&
            e.cdevice.which == SDL_JoystickInstanceID(SDL_GameControllerGetJoystick(pad))) {
            pc_log("controller disconnected");
            SDL_GameControllerClose(pad);
            pad = NULL;
            /* another one may still be plugged in */
            for (int i = 0; i < SDL_NumJoysticks() && !pad; i++)
                if (SDL_IsGameController(i))
                    pad = SDL_GameControllerOpen(i);
        }
    }
    k = SDL_GetKeyboardState(NULL);
    if (k[SDL_SCANCODE_BACKSPACE]) b |= 0x0001;    /* SELECT */
    if (k[SDL_SCANCODE_RETURN]) b |= 0x0008;       /* START */
    if (k[SDL_SCANCODE_UP]) b |= 0x0010;
    if (k[SDL_SCANCODE_RIGHT]) b |= 0x0020;
    if (k[SDL_SCANCODE_DOWN]) b |= 0x0040;
    if (k[SDL_SCANCODE_LEFT]) b |= 0x0080;
    if (k[SDL_SCANCODE_1]) b |= 0x0100;            /* L2 */
    if (k[SDL_SCANCODE_2]) b |= 0x0200;            /* R2 */
    if (k[SDL_SCANCODE_Q]) b |= 0x0400;            /* L1 */
    if (k[SDL_SCANCODE_W]) b |= 0x0800;            /* R1 */
    if (k[SDL_SCANCODE_S]) b |= 0x1000;            /* TRIANGLE */
    if (k[SDL_SCANCODE_X]) b |= 0x2000;            /* CIRCLE */
    if (k[SDL_SCANCODE_Z]) b |= 0x4000;            /* CROSS */
    if (k[SDL_SCANCODE_A]) b |= 0x8000;            /* SQUARE */
    if (k[SDL_SCANCODE_J]) lx = 0x00;
    if (k[SDL_SCANCODE_L]) lx = 0xFF;
    if (k[SDL_SCANCODE_I]) ly = 0x00;
    if (k[SDL_SCANCODE_K]) ly = 0xFF;
    if (pad) {
        static const struct { int btn; uint16_t bit; } map[] = {
            { SDL_CONTROLLER_BUTTON_BACK, 0x0001 }, { SDL_CONTROLLER_BUTTON_LEFTSTICK, 0x0002 },
            { SDL_CONTROLLER_BUTTON_RIGHTSTICK, 0x0004 }, { SDL_CONTROLLER_BUTTON_START, 0x0008 },
            { SDL_CONTROLLER_BUTTON_DPAD_UP, 0x0010 }, { SDL_CONTROLLER_BUTTON_DPAD_RIGHT, 0x0020 },
            { SDL_CONTROLLER_BUTTON_DPAD_DOWN, 0x0040 }, { SDL_CONTROLLER_BUTTON_DPAD_LEFT, 0x0080 },
            { SDL_CONTROLLER_BUTTON_LEFTSHOULDER, 0x0400 }, { SDL_CONTROLLER_BUTTON_RIGHTSHOULDER, 0x0800 },
        };
        size_t i;
        uint16_t fa, fb, fx, fy;

        for (i = 0; i < sizeof(map) / sizeof(map[0]); i++)
            if (SDL_GameControllerGetButton(pad, map[i].btn))
                b |= map[i].bit;
        /* face buttons by controller layout (pc_buttons.c) */
        pc_buttons_pad_map(&fa, &fb, &fx, &fy);
        if (SDL_GameControllerGetButton(pad, SDL_CONTROLLER_BUTTON_A)) b |= fa;
        if (SDL_GameControllerGetButton(pad, SDL_CONTROLLER_BUTTON_B)) b |= fb;
        if (SDL_GameControllerGetButton(pad, SDL_CONTROLLER_BUTTON_X)) b |= fx;
        if (SDL_GameControllerGetButton(pad, SDL_CONTROLLER_BUTTON_Y)) b |= fy;
        if (SDL_GameControllerGetAxis(pad, SDL_CONTROLLER_AXIS_TRIGGERLEFT) > 16000) b |= 0x0100;
        if (SDL_GameControllerGetAxis(pad, SDL_CONTROLLER_AXIS_TRIGGERRIGHT) > 16000) b |= 0x0200;
#define AX(a) ((SDL_GameControllerGetAxis(pad, a) + 32768) >> 8)
        lx = AX(SDL_CONTROLLER_AXIS_LEFTX);
        ly = AX(SDL_CONTROLLER_AXIS_LEFTY);
        rx = AX(SDL_CONTROLLER_AXIS_RIGHTX);
        ry = AX(SDL_CONTROLLER_AXIS_RIGHTY);
#undef AX
    }
    pc_sticks[0] = (uint8_t)rx;
    pc_sticks[1] = (uint8_t)ry;
    pc_sticks[2] = (uint8_t)lx;
    pc_sticks[3] = (uint8_t)ly;
    pc_buttons = b | autopad_buttons(frame_no);     /* may override the left stick */
}

static uint32_t autopad_parse_bits(const char *p, size_t len)
{
    static const char *const names[20] = {
        "SELECT", "L3", "R3", "START", "UP", "RIGHT", "DOWN", "LEFT", "L2", "R2", "L1", "R1",
        "TRIANGLE", "CIRCLE", "CROSS", "SQUARE", "LSUP", "LSDOWN", "LSLEFT", "LSRIGHT",
    };
    const char *end = p + len;
    uint32_t bits = 0;

    while (p < end) {
        size_t n = 0, i;

        while (p + n < end && p[n] != '+')
            n++;
        for (i = 0; i < 20; i++)
            if (strlen(names[i]) == n && strncasecmp(p, names[i], n) == 0)
                bits |= 1u << i;
        p += n;
        if (p < end)
            p++;
    }
    return bits;
}

static uint16_t autopad_buttons(unsigned int frame)
{
    static const struct { const char *name; uint16_t bit; } names[] = {
        { "SELECT", 0x0001 }, { "L3", 0x0002 }, { "R3", 0x0004 }, { "START", 0x0008 },
        { "UP", 0x0010 }, { "RIGHT", 0x0020 }, { "DOWN", 0x0040 }, { "LEFT", 0x0080 },
        { "L2", 0x0100 }, { "R2", 0x0200 }, { "L1", 0x0400 }, { "R1", 0x0800 },
        { "TRIANGLE", 0x1000 }, { "CIRCLE", 0x2000 }, { "CROSS", 0x4000 }, { "SQUARE", 0x8000 },
    };
    /* left stick pushed fully: bits above the 16 buttons */
    static const struct { const char *name; uint32_t bit; } sticks[] = {
        { "LSUP", 0x10000 }, { "LSDOWN", 0x20000 }, { "LSLEFT", 0x40000 }, { "LSRIGHT", 0x80000 },
    };
    const char *p = getenv("XENO_PC_AUTOPAD");
    uint16_t out = 0;
    uint32_t stick_out = 0;

    while (p && *p) {
        unsigned int at = (unsigned int)strtoul(p, (char **)&p, 10), hold = 6;
        uint32_t bits = 0;

        if (*p != ':')
            break;
        p++;
        while (*p && *p != ',' && *p != '/') {
            size_t i, n = strcspn(p, "+,/");

            for (i = 0; i < sizeof(names) / sizeof(names[0]); i++)
                if (strlen(names[i].name) == n && strncasecmp(p, names[i].name, n) == 0)
                    bits |= names[i].bit;
            for (i = 0; i < sizeof(sticks) / sizeof(sticks[0]); i++)
                if (strlen(sticks[i].name) == n && strncasecmp(p, sticks[i].name, n) == 0)
                    bits |= sticks[i].bit;
            p += n;
            if (*p == '+')
                p++;
        }
        if (*p == '/')
            hold = (unsigned int)strtoul(p + 1, (char **)&p, 10);
        if (frame >= at && frame < at + hold) {
            out |= (uint16_t)bits;
            stick_out |= bits >> 16;
        }
        if (*p == ',')
            p++;
    }
    control_poll();
    if (frame < ctl_until) {
        out |= (uint16_t)ctl_bits;
        stick_out |= ctl_bits >> 16;
    }
    autopad_lx = stick_out & 4 ? 0x00 : stick_out & 8 ? 0xFF : 0x80;
    autopad_ly = stick_out & 1 ? 0x00 : stick_out & 2 ? 0xFF : 0x80;
    if (stick_out) {
        pc_sticks[2] = (uint8_t)autopad_lx;
        pc_sticks[3] = (uint8_t)autopad_ly;
    } else if (headless) {
        pc_sticks[2] = pc_sticks[3] = 0x80;
    }
    return out;
}

void gs_flush(void);

/* "Quit Game" (Game Options, title SELECT): the game thread asks, the device
 * thread that owns the window closes it safely at its next present. */
static volatile int quit_request;

void pc_request_quit(void)
{
    pc_log("quit requested by the game");
    if (!win)
        exit(0);
    quit_request = 1;
}

void pc_video_present(void)
{
    static int fs_done;

    if (quit_request) {
        close_window_safely();
        exit(0);
    }

    if (!fs_done && win) {      /* XENO_PC_FULLSCREEN=1: start fullscreen */
        fs_done = 1;
        install_quit_signals();
        if (getenv("XENO_PC_FULLSCREEN") && *getenv("XENO_PC_FULLSCREEN") == '1')
            set_fullscreen(1);
    }
    check_quit_signal();
    uint64_t pmode = REG64(0x12000000);
    int circuit2 = (pmode >> 1) & 1;
    uint64_t dispfb = REG64(circuit2 ? 0x12000090 : 0x12000070);
    uint64_t display = REG64(circuit2 ? 0x120000A0 : 0x12000080);
    uint32_t fbp = getenv("XENO_PC_SHOW_FBP") ? (uint32_t)atoi(getenv("XENO_PC_SHOW_FBP")) * 32 : (uint32_t)(dispfb & 0x1FF) * 32;
    uint32_t fbw = (uint32_t)((dispfb >> 9) & 0x3F);
    uint32_t psm = (uint32_t)((dispfb >> 15) & 0x1F);
    int dbx = (int)((dispfb >> 32) & 0x7FF), dby = (int)((dispfb >> 43) & 0x7FF);
    int magh = (int)((display >> 23) & 0xF) + 1, magv = (int)((display >> 27) & 3) + 1;
    int dw = (int)((display >> 32) & 0xFFF) + 1, dh = (int)((display >> 44) & 0x7FF) + 1;
    int w = dw / magh, h = dh / magv, x, y;

    frame_no++;
    if (getenv("XENO_PC_LOG_DISPLAY")) {
        static uint64_t last[4];
        uint64_t now[4] = { pmode, REG64(0x12000020), dispfb, display };
        static int logged;

        if (memcmp(now, last, sizeof(now)) && logged++ < 400) {
            pc_log("display frame %u: pmode %llx smode2 %llx dispfb %llx (fbp %u fbw %u dbx %d dby %d) display %llx (dw %d dh %d magh %d magv %d)",
                   frame_no, (unsigned long long)pmode, (unsigned long long)now[1], (unsigned long long)dispfb, fbp, fbw, dbx, dby,
                   (unsigned long long)display, dw, dh, magh, magv);
            memcpy(last, now, sizeof(now));
        }
    }
    {
        extern void gs_record_frame(unsigned int frame_no);

        gs_record_frame(frame_no);
    }
    {
        extern int gs_trace_draws;

        if (gs_trace_draws > 0)
            pc_log("present frame %u: dispfb fbp %u (draw fbp %u)", frame_no, fbp, gs_draw_fbp() * 32);
    }
    if ((pc_widescreen || pc_fbimg_any()) && (pmode & 3))   /* (pc_fbimg.c needs the display buffers too) */
        gs_ws_note_display((uint32_t)(dispfb & 0x1FF), fbw, (uint32_t)(h > 0 ? h : 448));
    if (getenv("XENO_PC_TRACE_FRAME") && frame_no == (unsigned)atoi(getenv("XENO_PC_TRACE_FRAME"))) {
        extern int gs_trace_draws;
        gs_trace_draws = getenv("XENO_PC_TRACE_DRAWS") ? atoi(getenv("XENO_PC_TRACE_DRAWS")) : 100000;
    }
    if (getenv("XENO_PC_GSSTAT") && frame_no % 60 == 0) {
        extern unsigned int pc_stat_dma[3], pc_stat_vu1, pc_stat_xgkick;
        static struct timespec last;
        struct timespec now;
        double secs;

        clock_gettime(CLOCK_MONOTONIC, &now);
        secs = last.tv_sec ? (now.tv_sec - last.tv_sec) + (now.tv_nsec - last.tv_nsec) / 1e9 : 0;
        last = now;
        {
            extern unsigned long long pc_tsc_vu1, pc_tsc_kick, pc_tsc_dma, pc_tsc_present, pc_stat_pairs;
            extern unsigned int FrameCount;     /* game: frames rendered (xglRenderMove) */
            static unsigned int last_game_frames;

            pc_log("gs: %.1fs/60 frames | game %u fps | dma total %.2f Gcyc: vu1 %.2f (xgkick %.2f) | present %.2f | vu1 pairs %.1fM",
                   secs, FrameCount - last_game_frames, pc_tsc_dma / 1e9, pc_tsc_vu1 / 1e9, pc_tsc_kick / 1e9, pc_tsc_present / 1e9, pc_stat_pairs / 1e6);
            last_game_frames = FrameCount;
            { extern void pc_vu1_prog_report(void); pc_vu1_prog_report(); }
            {
                extern unsigned long long pc_tsc_vifcat[4];
                pc_log("  vif: unpack %.2f direct %.2f mpg %.2f other(incl. vu1) %.2f Gcyc",
                       pc_tsc_vifcat[0] / 1e9, pc_tsc_vifcat[1] / 1e9, pc_tsc_vifcat[2] / 1e9, pc_tsc_vifcat[3] / 1e9);
                memset(pc_tsc_vifcat, 0, sizeof(pc_tsc_vifcat));
            }
            {
                extern unsigned int pc_stat_flush[3];
                extern unsigned long long pc_tsc_flush, pc_tsc_ringfull, pc_tsc_gqfull;
                pc_log("  gs drains: transfer %u; dependencies: render-to-texture %u, clut %u; drain waiting %.2f Gcyc | gif thread on full ring %.2f, device on full gif queue %.2f Gcyc",
                       pc_stat_flush[0], pc_stat_flush[1], pc_stat_flush[2], pc_tsc_flush / 1e9, pc_tsc_ringfull / 1e9, pc_tsc_gqfull / 1e9);
                pc_tsc_ringfull = pc_tsc_gqfull = 0;
                memset(pc_stat_flush, 0, sizeof(pc_stat_flush));
                pc_tsc_flush = 0;
            }
            {
                int k, n = gs_workers();
                unsigned long long t[5] = { 0 };

                for (k = 0; k < n; k++) {
                    t[0] += gs_wstat[k].idle; t[1] += gs_wstat[k].dep; t[2] += gs_wstat[k].barrier;
                    t[3] += gs_wstat[k].feedback; t[4] += gs_wstat[k].ndep;
                }
                if (n)
                    pc_log("  gs workers (average Gcyc each): idle %.2f, dependency waits %.2f (%llu), transfer barriers %.2f, self-feedback draws %.2f",
                           t[0] / 1e9 / n, t[1] / 1e9 / n, t[4] / n, t[2] / 1e9 / n, t[3] / 1e9 / n);
                memset(gs_wstat, 0, sizeof(gs_wstat));
            }
            pc_tsc_vu1 = pc_tsc_kick = pc_tsc_dma = pc_tsc_present = pc_stat_pairs = 0;
        }
        pc_log("gs: frame %u pmode %llx dispfb %llx display %llx | dma vif1 %u gif %u mfifo %u | vu1 %u xgkick %u | prims %u kicks %u pixels %u",
               frame_no, (unsigned long long)pmode, (unsigned long long)dispfb, (unsigned long long)display,
               pc_stat_dma[0], pc_stat_dma[1], pc_stat_dma[2], pc_stat_vu1, pc_stat_xgkick,
               gs_stat_prims, gs_stat_kicks, gs_stat_pixels);
        pc_stat_dma[0] = pc_stat_dma[1] = pc_stat_dma[2] = pc_stat_vu1 = pc_stat_xgkick = 0;
        gs_stat_prims = gs_stat_kicks = gs_stat_pixels = 0;
    }
    /* The displayed buffer is normally the finished one of a double buffer:
     * wait for the renderer only when the display shows the buffer being drawn. */
    {
        static uint64_t last_dispfb, last_display;
        int drawing_here = (dispfb & 0x1FF) == gs_draw_fbp();

        /* A newly displayed buffer is read by the GS itself, in order with
         * the drawing (gs_capture_request): the game flips once the DMA is
         * done while the GIF thread and the workers may still be drawing,
         * and reading it from here then showed half-drawn frames. Each flip
         * gets its own snapshot and the window shows the newest one; it never
         * waits, so the vsync clock (and the game's timing) stays real-time.
         * Frame dumps use the snapshots too; the first windowed frame
         * flushes. */
        extern void gs_capture_request(uint64_t, uint64_t, uint64_t);
        extern int gs_capture_take(const uint32_t **, int *, int *);
        int new_frame = dispfb != last_dispfb || display != last_display;

        /* XENO_PC_GSSTAT: log every gap between two flips of the displayed
         * buffer over 50 ms (a 30 fps game flips every 33 ms), to find
         * short hitches the per-second line averages away */
        static int hitch_log = -1;

        if (hitch_log < 0)
            hitch_log = getenv("XENO_PC_GSSTAT") != NULL || pc_timing_log_on();
        if (new_frame && hitch_log) {
            static struct timespec last_flip;
            struct timespec now;

            clock_gettime(CLOCK_MONOTONIC, &now);
            if (last_flip.tv_sec) {
                double ms = (now.tv_sec - last_flip.tv_sec) * 1e3 + (now.tv_nsec - last_flip.tv_nsec) / 1e6;

                if (ms > 50 && ms < 2000)
                    pc_log("hitch: %.0f ms between flips at vsync %u", ms, frame_no);
            }
            last_flip = now;
        }

        if (getenv("XENO_PC_SHOW_FBP") || (!headless && !tex && !glpresent)) {
            gs_flush();
        } else {
            static int snap_w, snap_h;
            const uint32_t *snap;
            int sw, sh;

            /* drawing_here (a single-buffered display, or the GIF thread just
             * behind the flip: gs_draw_fbp is its current FRAME) only asks for
             * a snapshot at every vsync: a drain here would stall the device
             * thread, which also runs VU1, whenever the GS lags */
            if (new_frame || drawing_here) {
                gs_capture_request(pmode, dispfb, display);
                last_dispfb = dispfb;
                last_display = display;
            }
            if (gs_capture_take(&snap, &sw, &sh)) {
                memcpy(pixels, snap, (size_t)sw * sh * 4);
                snap_w = sw;
                snap_h = sh;
                if (glpresent) {
                    gsgl_present_snapshot(snap, sw, sh);
                } else if (!headless) {
                    if (tex_w != sw || tex_h != sh) {
                        SDL_DestroyTexture(tex);
                        tex = SDL_CreateTexture(ren, SDL_PIXELFORMAT_ABGR8888, SDL_TEXTUREACCESS_STREAMING, sw, sh);
                        tex_w = sw;
                        tex_h = sh;
                    }
                    SDL_UpdateTexture(tex, NULL, snap, sw * 4);
                }
            }
            if (shot_dir && snap_w && frame_no % shot_every == 0 && frame_no >= shot_from && frame_no <= shot_to)
                write_ppm(snap_w, snap_h);
            if (ctl_shot_pending && snap_w) {
                write_ppm_to(ctl_shot, snap_w, snap_h);
                ctl_shot_pending = 0;
            }
            if (headless) {
                pc_buttons = autopad_buttons(frame_no);
                return;
            }
            if (glpresent) {
                gsgl_present_draw((double)OUT_W / OUT_H);
                handle_events();
                return;
            }
            if (!pc_movie_present(ren)) {
                SDL_RenderClear(ren);
                SDL_RenderCopy(ren, tex, NULL, NULL);
            }
            SDL_RenderPresent(ren);
            handle_events();
            return;
        }
        last_dispfb = dispfb;
        last_display = display;
    }
    if (!(pmode & 3) || fbw == 0 || w <= 0 || h <= 0) {
        w = 640;
        h = 448;
        memset(pixels, 0, (size_t)w * h * 4);
    } else {
        if (w > 1024) w = 1024;
        if (h > 1024) h = 1024;
        gs_read_rect32(fbp, fbw, psm, dbx, dby, w, h, pixels);
    }
    if (shot_dir && frame_no % shot_every == 0 && frame_no >= shot_from && frame_no <= shot_to)
        write_ppm(w, h);
    if (headless) {
        pc_buttons = autopad_buttons(frame_no);
        return;
    }
    if (glpresent) {        /* XENO_PC_SHOW_FBP with the GL window: this 1x readout */
        gsgl_present_snapshot(pixels, w, h);
        gsgl_present_draw((double)OUT_W / OUT_H);
        handle_events();
        return;
    }
    if (!tex || tex_w != w || tex_h != h) {
        if (tex)
            SDL_DestroyTexture(tex);
        tex = SDL_CreateTexture(ren, SDL_PIXELFORMAT_ABGR8888, SDL_TEXTUREACCESS_STREAMING, w, h);
        tex_w = w;
        tex_h = h;
    }
    SDL_UpdateTexture(tex, NULL, pixels, w * 4);
    if (!pc_movie_present(ren)) {       /* a full-screen movie is drawn instead (pc_movie.c) */
        SDL_RenderClear(ren);
        SDL_RenderCopy(ren, tex, NULL, NULL);
    }
    SDL_RenderPresent(ren);
    handle_events();
}

/* For scePadRead (pc_input_mc.c): active-high buttons and RX RY LX LY. */
uint16_t pc_pad_buttons(void) { return pc_buttons; }
void pc_pad_sticks(uint8_t out[4]) { memcpy(out, (const void *)pc_sticks, 4); }
