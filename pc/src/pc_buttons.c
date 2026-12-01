/*
 * PC port: controller layout (button prompts and face-button mapping).
 *
 * Three layouts: PlayStation (the original), Xbox and Nintendo Switch. The
 * setting is global, not per save: the title screen, the memory card screens
 * and the pad mapping all need it before any save is loaded, and it describes
 * the player's controller, not a playthrough. It is stored in
 * controller.txt next to the memory card folder (the launcher's data folder,
 * ~/.local/share/xenosaga-pc/), written by the Mod Options page and the
 * launcher; XENO_PC_BUTTONS=ps|xbox|switch overrides it.
 *
 * What a layout changes:
 *
 *  - the pad (pc_video.c, pc_buttons_pad_map): Xbox and Switch confirm with
 *    the button labelled A and cancel with B, which the game reads as Circle
 *    and Cross. SDL reports Nintendo pads by label (A = east), Xbox pads by
 *    position (A = south), so in both cases SDL's A is Circle and B is Cross.
 *    The top/left buttons follow the labels too: Xbox Y/X = Triangle/Square,
 *    Switch X/Y = Triangle/Square. PlayStation keeps positions (south =
 *    Cross), as the port always did.
 *  - the glyphs: the font's controller symbols (EUC ○ × △ □, used by menu
 *    strings, battle help and scene text) are drawn as the layout's buttons
 *    (xgl_font.c calls pc_buttons_glyph), from 20 cells this file writes into
 *    the font's free placeholder cells (pc_buttons_patch_font, art in
 *    pc_buttons_glyphs.inc from pc/tools/button_glyphs.py). The patch is the
 *    same for every layout, so the font's HD sheets match whatever is chosen.
 *  - text (pc_buttons_text): "L1/R1/L2/R2 ... Button", "START/SELECT Button"
 *    and "Triangle/Circle/Cross/Square Button" become the layout's glyphs.
 *  - sprites that show buttons (e_message.c icons, battle command icons) are
 *    drawn as those glyphs too (pc_buttons_layout() checks at those sites).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

#include "pc_platform.h"
#include <SDL2/SDL.h>
#include "pc_buttons_glyphs.inc"

enum { LAYOUT_PS, LAYOUT_XBOX, LAYOUT_SWITCH };
static const char *const layout_names[3] = { "ps", "xbox", "switch" };

static int layout = -1;
static int map_ready;                          /* the button mapping is loaded */

extern const char *pc_mc_root(void);           /* pc_input_mc.c */

static void settings_path(char *out, size_t n)
{
    const char *root = pc_mc_root();
    const char *slash = strrchr(root, '/');

    if (slash)
        snprintf(out, n, "%.*s/controller.txt", (int)(slash - root), root);
    else
        snprintf(out, n, "controller.txt");
}

static int parse_layout(const char *s)
{
    int i;

    for (i = 0; i < 3; i++)
        if (!strncmp(s, layout_names[i], strlen(layout_names[i])))
            return i;
    if (!strncmp(s, "playstation", 11))
        return LAYOUT_PS;
    if (!strncmp(s, "nintendo", 8))
        return LAYOUT_SWITCH;
    return -1;
}

int pc_buttons_layout(void)
{
    if (layout < 0) {
        const char *e = getenv("XENO_PC_BUTTONS");
        char path[1100], line[64] = "";
        FILE *f;

        layout = LAYOUT_PS;
        if (e && *e && parse_layout(e) >= 0) {
            layout = parse_layout(e);
        } else {
            settings_path(path, sizeof(path));
            if ((f = fopen(path, "r")) != NULL) {
                if (fgets(line, sizeof(line), f) && parse_layout(line) >= 0)
                    layout = parse_layout(line);
                fclose(f);
            }
        }
        pc_log("controller layout: %s", layout_names[layout]);
    }
    return layout;
}

void pc_buttons_set_layout(int value)
{
    char path[1100];
    FILE *f;

    if (value < 0 || value > 2)
        return;
    layout = value;
    map_ready = 0;                      /* the defaults follow the layout */
    settings_path(path, sizeof(path));
    if ((f = fopen(path, "w")) != NULL) {
        fprintf(f, "%s\n", layout_names[value]);
        fclose(f);
    }
}

/* ---- pad: the button mapping ----
 *
 * Every PS2 button (bit i of the pad word, in the order of PS2_NAMES) is fed
 * by one controller control and one key. Defaults: the controller layout's
 * face buttons (Xbox and Switch confirm with A, cancel with B), the other
 * buttons in the PS2 positions, and the port's keyboard keys. The launcher's
 * Controls screen writes a controls file (XENO_PC_CONTROLS, else
 * controls.txt next to the memory card folder) with one line per button:
 *
 *   CROSS pad=b key=Z
 *
 * pad= is an SDL game controller button name (or lefttrigger/righttrigger,
 * or none), key= an SDL scancode name (or none) and runs to the line end.
 * A button without a line, or without one of the two, keeps its default.
 */
#define PAD_NONE (-1)
#define PAD_LT 100
#define PAD_RT 101
#define PS2_COUNT 16

static const char *const PS2_NAMES[PS2_COUNT] = {
    "SELECT", "L3", "R3", "START", "UP", "RIGHT", "DOWN", "LEFT",
    "L2", "R2", "L1", "R1", "TRIANGLE", "CIRCLE", "CROSS", "SQUARE",
};
enum { P_SELECT, P_L3, P_R3, P_START, P_UP, P_RIGHT, P_DOWN, P_LEFT,
       P_L2, P_R2, P_L1, P_R1, P_TRIANGLE, P_CIRCLE, P_CROSS, P_SQUARE };

static int pad_of[PS2_COUNT];                  /* SDL_GameControllerButton or PAD_LT/RT/NONE */
static int key_of[PS2_COUNT];                  /* SDL_Scancode or 0 */

static void default_pad(int *out)
{
    static const int common[PS2_COUNT] = {
        SDL_CONTROLLER_BUTTON_BACK, SDL_CONTROLLER_BUTTON_LEFTSTICK, SDL_CONTROLLER_BUTTON_RIGHTSTICK,
        SDL_CONTROLLER_BUTTON_START, SDL_CONTROLLER_BUTTON_DPAD_UP, SDL_CONTROLLER_BUTTON_DPAD_RIGHT,
        SDL_CONTROLLER_BUTTON_DPAD_DOWN, SDL_CONTROLLER_BUTTON_DPAD_LEFT, PAD_LT, PAD_RT,
        SDL_CONTROLLER_BUTTON_LEFTSHOULDER, SDL_CONTROLLER_BUTTON_RIGHTSHOULDER,
        SDL_CONTROLLER_BUTTON_Y, SDL_CONTROLLER_BUTTON_B, SDL_CONTROLLER_BUTTON_A, SDL_CONTROLLER_BUTTON_X,
    };

    memcpy(out, common, sizeof(common));
    switch (pc_buttons_layout()) {
    case LAYOUT_XBOX:       /* A confirms (Circle), B cancels (Cross) */
        out[P_CIRCLE] = SDL_CONTROLLER_BUTTON_A, out[P_CROSS] = SDL_CONTROLLER_BUTTON_B;
        break;
    case LAYOUT_SWITCH:     /* also X on top (Triangle), Y on the left (Square), by label */
        out[P_CIRCLE] = SDL_CONTROLLER_BUTTON_A, out[P_CROSS] = SDL_CONTROLLER_BUTTON_B;
        out[P_TRIANGLE] = SDL_CONTROLLER_BUTTON_X, out[P_SQUARE] = SDL_CONTROLLER_BUTTON_Y;
        break;
    }
}

static void default_keys(int *out)
{
    static const int keys[PS2_COUNT] = {
        SDL_SCANCODE_BACKSPACE, 0, 0, SDL_SCANCODE_RETURN, SDL_SCANCODE_UP, SDL_SCANCODE_RIGHT,
        SDL_SCANCODE_DOWN, SDL_SCANCODE_LEFT, SDL_SCANCODE_1, SDL_SCANCODE_2, SDL_SCANCODE_Q, SDL_SCANCODE_W,
        SDL_SCANCODE_S, SDL_SCANCODE_X, SDL_SCANCODE_Z, SDL_SCANCODE_A,
    };

    memcpy(out, keys, sizeof(keys));
}

static int parse_pad(const char *s)
{
    if (!strcmp(s, "none"))
        return PAD_NONE;
    if (!strcmp(s, "lefttrigger"))
        return PAD_LT;
    if (!strcmp(s, "righttrigger"))
        return PAD_RT;
    return SDL_GameControllerGetButtonFromString(s) == SDL_CONTROLLER_BUTTON_INVALID ? -2
         : (int)SDL_GameControllerGetButtonFromString(s);
}

static void controls_path(char *out, size_t n)
{
    const char *e = getenv("XENO_PC_CONTROLS");
    const char *root, *slash;

    if (e && *e) {
        snprintf(out, n, "%s", e);
        return;
    }
    root = pc_mc_root();
    slash = strrchr(root, '/');
    if (slash)
        snprintf(out, n, "%.*s/controls.txt", (int)(slash - root), root);
    else
        snprintf(out, n, "controls.txt");
}

static void load_map(void)
{
    char path[1100], line[256];
    FILE *f;
    int custom = 0;

    map_ready = 1;
    default_pad(pad_of);
    default_keys(key_of);
    controls_path(path, sizeof(path));
    if (!(f = fopen(path, "r")))
        return;
    while (fgets(line, sizeof(line), f)) {
        char name[32], *p, *q;
        int i;

        line[strcspn(line, "\r\n")] = 0;
        if (line[0] == '#' || sscanf(line, "%31s", name) != 1)
            continue;
        for (i = 0; i < PS2_COUNT && strcmp(name, PS2_NAMES[i]); i++)
            ;
        if (i == PS2_COUNT)
            continue;
        if ((p = strstr(line, "pad="))) {
            char v[32];
            int pv;

            if (sscanf(p + 4, "%31s", v) == 1 && (pv = parse_pad(v)) != -2)
                pad_of[i] = pv, custom = 1;
        }
        if ((q = strstr(line, "key="))) {
            q += 4;
            if (!strcmp(q, "none"))
                key_of[i] = 0, custom = 1;
            else if (SDL_GetScancodeFromName(q) != SDL_SCANCODE_UNKNOWN)
                key_of[i] = SDL_GetScancodeFromName(q), custom = 1;
        }
    }
    fclose(f);
    if (custom)
        pc_log("controls: custom mapping from %s", path);
}

/* The PS2 pad word from a controller (may be NULL) and the keyboard. */
uint16_t pc_buttons_read(SDL_GameController *pad, const Uint8 *keys)
{
    uint16_t b = 0;
    int i;

    if (!map_ready)
        load_map();
    for (i = 0; i < PS2_COUNT; i++) {
        int on = 0;

        if (keys && key_of[i] && keys[key_of[i]])
            on = 1;
        if (pad && !on) {
            if (pad_of[i] == PAD_LT)
                on = SDL_GameControllerGetAxis(pad, SDL_CONTROLLER_AXIS_TRIGGERLEFT) > 16000;
            else if (pad_of[i] == PAD_RT)
                on = SDL_GameControllerGetAxis(pad, SDL_CONTROLLER_AXIS_TRIGGERRIGHT) > 16000;
            else if (pad_of[i] >= 0)
                on = SDL_GameControllerGetButton(pad, (SDL_GameControllerButton)pad_of[i]);
        }
        if (on)
            b |= (uint16_t)(1u << i);
    }
    return b;
}

/* Kept for older callers: the PS2 bits of SDL's A, B, X and Y. */
void pc_buttons_pad_map(uint16_t *a, uint16_t *b, uint16_t *x, uint16_t *y)
{
    int i;

    if (!map_ready)
        load_map();
    *a = *b = *x = *y = 0;
    for (i = 0; i < PS2_COUNT; i++) {
        if (pad_of[i] == SDL_CONTROLLER_BUTTON_A) *a |= (uint16_t)(1u << i);
        if (pad_of[i] == SDL_CONTROLLER_BUTTON_B) *b |= (uint16_t)(1u << i);
        if (pad_of[i] == SDL_CONTROLLER_BUTTON_X) *x |= (uint16_t)(1u << i);
        if (pad_of[i] == SDL_CONTROLLER_BUTTON_Y) *y |= (uint16_t)(1u << i);
    }
}

/* ---- glyphs ---- */

enum {
    G_XA, G_XB, G_XX, G_XY, G_XLB, G_XRB, G_XLT, G_XRT, G_XMENU, G_XVIEW,
    G_SA, G_SB, G_SX, G_SY, G_SL, G_SR, G_SZL, G_SZR, G_SPLUS, G_SMINUS,
};

#define EUC_CIRCLE 0xA1FB
#define EUC_CROSS 0xA1DF
#define EUC_TRIANGLE 0xA2A4
#define EUC_SQUARE 0xA2A2
#define EUC_GLYPH0 0xCFD4               /* cell 3717 */

/* PS2 controls the prompts name, in a fixed order, and their pad bit. */
enum { B_CIRCLE, B_CROSS, B_TRIANGLE, B_SQUARE, B_L1, B_R1, B_L2, B_R2, B_START, B_SELECT };
static const unsigned char ps2_of_b[10] = { P_CIRCLE, P_CROSS, P_TRIANGLE, P_SQUARE, P_L1, P_R1, P_L2, P_R2, P_START, P_SELECT };

/* Letter colours of the Xbox face buttons (text colour scale, 0x80 = 1.0). */
static const unsigned char xbox_rgb[4][3] = {
    /* at most 0x80 per channel, so the dark body stays dark */
    { 0x30, 0x80, 0x24 }, { 0x80, 0x24, 0x20 }, { 0x24, 0x58, 0x80 }, { 0x80, 0x6C, 0x10 },
};
/* The PlayStation symbols' own colours, for a symbol swapped by a remap. */
static const unsigned char ps_rgb[4][3] = {     /* Circle, Cross, Triangle, Square */
    { 0x80, 0x30, 0x30 }, { 0x40, 0x50, 0x80 }, { 0x30, 0x80, 0x60 }, { 0x80, 0x48, 0x70 },
};

/* The controller control that feeds PS2 control b. */
static int phys_of(int b)
{
    if (!map_ready)
        load_map();
    return pad_of[ps2_of_b[b]];
}

/* Has PS2 control b been moved away from its default control? */
static int remapped(int b)
{
    int def[PS2_COUNT];

    if (!map_ready)
        load_map();
    default_pad(def);
    return pad_of[ps2_of_b[b]] != def[ps2_of_b[b]];
}

/* Whether prompts differ from the original PlayStation look at all. */
int pc_buttons_active(void)
{
    int b;

    if (pc_buttons_layout() != LAYOUT_PS)
        return 1;
    for (b = 0; b <= B_SELECT; b++)
        if (remapped(b))
            return 1;
    return 0;
}

/* Glyph index of a controller control in the Xbox / Switch style, or -1. */
static int glyph_of_phys(int phys)
{
    static const signed char xb[] = { G_XA, G_XB, G_XX, G_XY, G_XVIEW, -1, G_XMENU, -1, -1, G_XLB, G_XRB };
    static const signed char ns[] = { G_SA, G_SB, G_SX, G_SY, G_SMINUS, -1, G_SPLUS, -1, -1, G_SL, G_SR };
    int sw = pc_buttons_layout() == LAYOUT_SWITCH;

    if (phys == PAD_LT)
        return sw ? G_SZL : G_XLT;
    if (phys == PAD_RT)
        return sw ? G_SZR : G_XRT;
    if (phys >= 0 && phys <= SDL_CONTROLLER_BUTTON_RIGHTSHOULDER)
        return sw ? ns[phys] : xb[phys];
    return -1;
}

/* PlayStation symbol (face controls) of a controller control, or 0. */
static int ps_symbol_of_phys(int phys)
{
    switch (phys) {
    case SDL_CONTROLLER_BUTTON_A: return EUC_CROSS;
    case SDL_CONTROLLER_BUTTON_B: return EUC_CIRCLE;
    case SDL_CONTROLLER_BUTTON_X: return EUC_SQUARE;
    case SDL_CONTROLLER_BUTTON_Y: return EUC_TRIANGLE;
    }
    return 0;
}

/* PlayStation name of a controller control (PS layout text), or NULL. */
static const char *ps_name_of_phys(int phys)
{
    switch (phys) {
    case SDL_CONTROLLER_BUTTON_LEFTSHOULDER: return "L1";
    case SDL_CONTROLLER_BUTTON_RIGHTSHOULDER: return "R1";
    case PAD_LT: return "L2";
    case PAD_RT: return "R2";
    case SDL_CONTROLLER_BUTTON_LEFTSTICK: return "L3";
    case SDL_CONTROLLER_BUTTON_RIGHTSTICK: return "R3";
    case SDL_CONTROLLER_BUTTON_START: return "START";
    case SDL_CONTROLLER_BUTTON_BACK: return "SELECT";
    }
    return NULL;
}

/* EUC glyph code (Xbox / Switch) for PS2 control b as mapped, or 0. */
static int glyph_code(int b)
{
    int g = glyph_of_phys(phys_of(b));

    return pc_buttons_layout() == LAYOUT_PS || g < 0 ? 0 : EUC_GLYPH0 + g;
}

/*
 * The font calls this for every EUC character it draws: for the four
 * controller symbols it returns the code to draw instead (the layout's glyph
 * of the control mapped to that PS2 button, or another PlayStation symbol
 * after a remap) and sets rgb to its colour; else 0.
 */
int pc_buttons_glyph(int code, unsigned char *rgb)
{
    int b, g, alt, dim;

    switch (code) {
    case EUC_CIRCLE: b = B_CIRCLE; break;
    case EUC_CROSS: b = B_CROSS; break;
    case EUC_TRIANGLE: b = B_TRIANGLE; break;
    case EUC_SQUARE: b = B_SQUARE; break;
    default: return 0;
    }
    /* text colour 0x404040 marks a dimmed icon (battle key guide) */
    dim = rgb[0] == 0x40 && rgb[1] == 0x40 && rgb[2] == 0x40;
    if (pc_buttons_layout() == LAYOUT_PS) {
        if (!remapped(b) || !(alt = ps_symbol_of_phys(phys_of(b))) || alt == code)
            return 0;
        memcpy(rgb, ps_rgb[alt == EUC_CIRCLE ? 0 : alt == EUC_CROSS ? 1 : alt == EUC_TRIANGLE ? 2 : 3], 3);
    } else {
        if ((g = glyph_of_phys(phys_of(b))) < 0)
            return 0;
        alt = EUC_GLYPH0 + g;
        if (g <= G_XY)
            memcpy(rgb, xbox_rgb[g - G_XA], 3);
        else
            rgb[0] = rgb[1] = rgb[2] = 0x80;
    }
    if (dim)
        rgb[0] >>= 1, rgb[1] >>= 1, rgb[2] >>= 1;
    return alt;
}

/* A font string drawing the glyph of PS2 control b (B_* order: Circle,
 * Cross, Triangle, Square, L1, R1, L2, R2, Start, Select) at scale/16, for
 * draw sites that showed a texture icon; in the PlayStation layout the
 * mapped control's name. */
const char *pc_buttons_glyph_text(int b, int scale)
{
    static char text[4][24];
    static int next;
    char *t = text[next];
    int code, n = 0;

    next = (next + 1) & 3;
    if (b < 0 || b > B_SELECT)
        return "";
    t[n++] = 0x0B;
    t[n++] = 0x19, t[n++] = 0x00;
    t[n++] = 0x0D, t[n++] = 0x00;      /* effect 0: transparent texels stay transparent */
    t[n++] = 0x12, t[n++] = (char)scale, t[n++] = (char)scale;
    if ((code = glyph_code(b)) != 0) {
        t[n++] = (char)(code >> 8), t[n++] = (char)code;
    } else {
        const char *name = ps_name_of_phys(phys_of(b));
        int sym = ps_symbol_of_phys(phys_of(b));

        if (sym)
            t[n++] = (char)(sym >> 8), t[n++] = (char)sym;
        else
            while (name && *name && n < 22)
                t[n++] = *name++;
    }
    t[n] = 0;
    return t;
}

/* EUC code of the font symbol for an end-print button sprite id (the window
 * texture's small icons 0x200-0x203 and boxed icons 0x1600-0x1603, both in
 * the order Circle, Square, Triangle, Cross), or 0 to keep the sprite. */
int pc_buttons_sprite_code(int id)
{
    static const unsigned short sym[4] = { EUC_CIRCLE, EUC_SQUARE, EUC_TRIANGLE, EUC_CROSS };

    if (!pc_buttons_active())
        return 0;
    if (id >= 0x200 && id <= 0x203)
        return sym[id - 0x200];
    if (id >= 0x1600 && id <= 0x1603)
        return sym[id - 0x1600];
    return 0;
}

/* EUC code of the font symbol for e_message.c's button icons, or 0. */
int pc_buttons_icon_code(int icon)
{
    static const unsigned short small[4] = { EUC_SQUARE, EUC_CIRCLE, EUC_TRIANGLE, EUC_CROSS };
    static const unsigned short boxed[4] = { EUC_CIRCLE, EUC_SQUARE, EUC_TRIANGLE, EUC_CROSS };

    if (!pc_buttons_active())
        return 0;
    if (icon >= 0 && icon < 4)
        return small[icon];
    if (icon >= 27 && icon <= 30)
        return boxed[icon - 27];
    return 0;
}

/*
 * Writes the glyph cells into a loaded font's second texture block (the
 * 320x192 PSMCT32 image the GS reads as a 640x768 PSMT4 texture; sheet 3 is
 * the high two bits of each texel). Called before every upload: the font may
 * still have been loading the first time.
 */
extern uint32_t gs_addr32_ct(uint32_t bp, uint32_t bw, int x, int y);   /* pc_gs.c */
extern uint32_t gs_addr4_t4(uint32_t bp, uint32_t bw, int x, int y);

void pc_buttons_patch_font(unsigned char *block1)
{
    static uint16_t *inv;              /* GS word (from block 0x3C00) -> image word */
    static int ready;
    uint32_t *img = (uint32_t *)block1;
    int i, x, y;

    if (!ready) {
        ready = 1;
        inv = malloc(320 * 192 * sizeof(*inv));
        if (!inv)
            return;
        for (y = 0; y < 192; y++)
            for (x = 0; x < 320; x++)
                inv[(gs_addr32_ct(0x3C00, 5, x, y) - 0x3C00 * 64) % (320 * 192)] = (uint16_t)(y * 320 + x);
    }
    if (!inv)
        return;
    for (i = 0; i < PC_BUTTON_GLYPH_COUNT; i++) {
        int cell = PC_BUTTON_GLYPH_FIRST_CELL + i;
        int x0 = (cell & 31) * 20, y0 = ((cell >> 5) & 31) * 24;
        const char *art = pc_button_glyph_art[i];

        for (y = 0; y < 24; y++)
            for (x = 0; x < 20; x++) {
                uint32_t n = gs_addr4_t4(0x3C00, 10, x0 + x, y0 + y) - 0x3C00 * 512;
                uint32_t *w = &img[inv[(n >> 3) % (320 * 192)]];
                int shift = (int)(n & 7) * 4;
                uint32_t level = (uint32_t)(strchr(".:+#", art[y * 20 + x]) - ".:+#") & 3;
                uint32_t nib = ((*w >> shift) & 3) | (level << 2);

                *w = (*w & ~(15u << shift)) | (nib << shift);
            }
    }
}

/* ---- text ---- */

extern int xglFontGetSPcodeSize(int code, const unsigned char *text);

/* One character of a font string: its ASCII meaning (0 for none), byte length. */
typedef struct { const unsigned char *p; int len; int ch; int euc; } Unit;

static int unit_at(const unsigned char *p, Unit *u)
{
    unsigned char c = *p;

    u->p = p;
    u->euc = 0;
    u->ch = 0;
    if (!c)
        return 0;
    if (c < 0x20) {
        u->len = 1 + xglFontGetSPcodeSize(c, p);
        if (u->len < 1)
            u->len = 1;
        if (c == '\n')
            u->ch = ' ';
        return 1;
    }
    if (c < 0x80) {
        u->len = 1;
        u->ch = c;
        if (c == '#' && p[1] && p[2])  /* #xx escape: opaque */
            u->len = 3, u->ch = 0;
        return 1;
    }
    if (!p[1]) {
        u->len = 1;
        return 1;
    }
    u->len = 2;
    u->euc = 1;
    {
        int code = (c << 8) | p[1];

        if (code == 0xA1A1)
            u->ch = ' ';
        else if (c == 0xA3 && p[1] >= 0xB0 && p[1] <= 0xB9)
            u->ch = '0' + p[1] - 0xB0;
        else if (c == 0xA3 && p[1] >= 0xC1 && p[1] <= 0xDA)
            u->ch = 'A' + p[1] - 0xC1;
        else if (c == 0xA3 && p[1] >= 0xE1 && p[1] <= 0xFA)
            u->ch = 'a' + p[1] - 0xE1;
        else if (code == 0xD1D4)
            u->ch = '/';
    }
    return 1;
}

static int is_alnum(int ch)
{
    return (ch >= '0' && ch <= '9') || (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z');
}

/* Does the word w (ASCII) start at text, in either encoding? Returns its end. */
static const unsigned char *match_word(const unsigned char *p, const char *w, int nocase)
{
    Unit u;

    while (*w) {
        int a, b;

        if (!unit_at(p, &u))
            return NULL;
        a = u.ch, b = (unsigned char)*w;
        if (nocase && a >= 'A' && a <= 'Z')
            a += 32;
        if (nocase && b >= 'A' && b <= 'Z')
            b += 32;
        if (a != b)
            return NULL;
        p += u.len;
        w++;
    }
    return p;
}

/* "Button" within the next few characters (spaces, slashes, other names). */
static int button_follows(const unsigned char *p, int reach)
{
    Unit u;

    while (reach-- > 0 && unit_at(p, &u)) {
        if ((u.ch == 'B' || u.ch == 'b') && match_word(p, "button", 1))
            return 1;
        p += u.len;
    }
    return 0;
}

/* "Button" or a colon right after spaces / control codes. */
static int button_next(const unsigned char *p)
{
    Unit u;

    while (unit_at(p, &u) && (u.ch == ' ' || (!u.ch && !u.euc && *p < 0x20 && *p != '\n')))
        p += u.len;
    if (unit_at(p, &u) && u.ch == ':')       /* "SELECT: Quit Game" */
        return 1;
    return match_word(p, "button", 1) != NULL;
}

static const struct { const char *word; int button; int kind; } words[] = {
    /* kind 0: short name, "Button" somewhere after; 1: "Button" or ":" right after */
    { "L1", B_L1, 0 }, { "R1", B_R1, 0 }, { "L2", B_L2, 0 }, { "R2", B_R2, 0 },
    { "START", B_START, 1 }, { "SELECT", B_SELECT, 1 },
    { "Triangle", B_TRIANGLE, 1 }, { "Circle", B_CIRCLE, 1 }, { "Cross", B_CROSS, 1 },
    { "Square", B_SQUARE, 1 },
};

/*
 * Returns text with the button names of the layout put in, or text itself
 * when nothing changes. Replacements are never longer than what they
 * replace, so layout computed on the original string still fits.
 */
const char *pc_buttons_text(const char *text)
{
    static unsigned char ring[8][1024];
    static int next;
    const unsigned char *p = (const unsigned char *)text;
    unsigned char *out = NULL, *o = NULL;
    size_t total = 0;
    int prev = 0;
    Unit u;

    if (!text || !pc_buttons_active())
        return text;
    while (unit_at(p, &u)) {
        const unsigned char *end = NULL;
        const char *name = NULL;
        int i, code = 0;

        if (u.ch && !is_alnum(prev)) {
            for (i = 0; i < (int)(sizeof(words) / sizeof(words[0])); i++) {
                const unsigned char *e = match_word(p, words[i].word, 0);
                Unit n;

                if (!e || (unit_at(e, &n) && is_alnum(n.ch)))
                    continue;
                if (words[i].kind == 0 ? !button_follows(e, 24) : !button_next(e))
                    continue;
                if (words[i].button <= B_SQUARE) {
                    static const unsigned short sym[4] = { EUC_CIRCLE, EUC_CROSS, EUC_TRIANGLE, EUC_SQUARE };
                    code = sym[words[i].button];   /* pc_buttons_glyph maps it */
                } else if (!(code = glyph_code(words[i].button))) {
                    /* PlayStation layout (or a control without a glyph):
                     * the name of the control it was remapped to */
                    if (!remapped(words[i].button) || !(name = ps_name_of_phys(phys_of(words[i].button))))
                        continue;
                    if (ps_symbol_of_phys(phys_of(words[i].button)))
                        code = ps_symbol_of_phys(phys_of(words[i].button)), name = NULL;
                }
                end = e;
                break;
            }
            /* full-width X before "Button" (a minigame help): the Cross button */
            if (!end && u.euc && p[0] == 0xA3 && p[1] == 0xD8 && !is_alnum(prev) && button_next(p + 2)) {
                end = p + 2;
                code = EUC_CROSS;
            }
        }
        if (end) {
            if (!out) {
                size_t done = (size_t)(p - (const unsigned char *)text);

                const unsigned char *q = (const unsigned char *)text;
                Unit t;

                /* operands may hold zeros: measure by whole codes */
                while (unit_at(q, &t))
                    q += t.len;
                total = (size_t)(q - (const unsigned char *)text);
                if (total >= sizeof(ring[0]))
                    return text;
                out = ring[next];
                next = (next + 1) & 7;
                memcpy(out, text, done);
                o = out + done;
            }
            if (name) {
                size_t n = strlen(name);

                if ((size_t)(o - out) + n + (total - (size_t)(end - (const unsigned char *)text)) + 1 > sizeof(ring[0]))
                    n = 0;                  /* (no room: drop the name rather than overflow) */
                memcpy(o, name, n);
                o += n;
            } else {
                *o++ = (unsigned char)(code >> 8);
                *o++ = (unsigned char)code;
            }
            p = end;
            prev = 'x';
            continue;
        }
        if (out) {
            memcpy(o, p, (size_t)u.len);
            o += u.len;
        }
        prev = u.ch ? u.ch : (u.euc ? 'x' : prev);
        p += u.len;
    }
    if (!out)
        return text;
    *o = 0;
    return (const char *)out;
}

/* Text for the Mod Options page and other PC-only strings. */
const char *pc_buttons_layout_name(int value)
{
    static const char *const names[3] = { "PlayStation", "Xbox", "Nintendo Switch" };

    return names[value < 0 || value > 2 ? 0 : value];
}

/* Name of a controller control in the layout's own words. */
static const char *phys_label(int phys)
{
    static const char *const names[3][15] = {
        { "Cross", "Circle", "Square", "Triangle", "SELECT", "PS", "START", "L3", "R3", "L1", "R1",
          "Up", "Down", "Left", "Right" },
        { "A", "B", "X", "Y", "View", "Guide", "Menu", "LS", "RS", "LB", "RB", "Up", "Down", "Left", "Right" },
        { "A", "B", "X", "Y", "-", "Home", "+", "LS", "RS", "L", "R", "Up", "Down", "Left", "Right" },
    };
    int l = pc_buttons_layout();

    if (phys == PAD_LT)
        return l == LAYOUT_PS ? "L2" : l == LAYOUT_XBOX ? "LT" : "ZL";
    if (phys == PAD_RT)
        return l == LAYOUT_PS ? "R2" : l == LAYOUT_XBOX ? "RT" : "ZR";
    if (phys >= 0 && phys < 15)
        return names[l][phys];
    return "-";
}

/*
 * Plain-text button names for text drawn where glyphs do not suit (the
 * PC title hints use a caption style that draws every glyph in one dark
 * colour): returns fmt with {CIRCLE} {CROSS} {TRIANGLE} {SQUARE} {L1} {R1}
 * {L2} {R2} {START} {SELECT} replaced by the names of the controls they are
 * mapped to, in the layout's words.
 */
const char *pc_buttons_hint(const char *fmt)
{
    static const char *const keys[10] = { "CIRCLE", "CROSS", "TRIANGLE", "SQUARE", "L1", "R1", "L2", "R2", "START", "SELECT" };
    static char ring[4][256];
    static int next;
    char *out = ring[next], *o = out;

    next = (next + 1) & 3;
    while (*fmt && o < out + sizeof(ring[0]) - 16) {
        if (*fmt == '{') {
            const char *end = strchr(fmt, '}');
            int k;

            for (k = 0; end && k < 10; k++)
                if ((size_t)(end - fmt - 1) == strlen(keys[k]) && !strncmp(fmt + 1, keys[k], (size_t)(end - fmt - 1)))
                    break;
            if (end && k < 10) {
                const char *nm = phys_label(phys_of(k));
                size_t n = strlen(nm);

                memcpy(o, nm, n);
                o += n;
                fmt = end + 1;
                continue;
            }
        }
        *o++ = *fmt++;
    }
    *o = 0;
    return out;
}
