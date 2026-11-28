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
#include "pc_buttons_glyphs.inc"

enum { LAYOUT_PS, LAYOUT_XBOX, LAYOUT_SWITCH };
static const char *const layout_names[3] = { "ps", "xbox", "switch" };

static int layout = -1;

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
    settings_path(path, sizeof(path));
    if ((f = fopen(path, "w")) != NULL) {
        fprintf(f, "%s\n", layout_names[value]);
        fclose(f);
    }
}

/* ---- pad ---- */

/* PS2 pad bits of SDL's A, B, X and Y buttons (pc_video.c). */
void pc_buttons_pad_map(uint16_t *a, uint16_t *b, uint16_t *x, uint16_t *y)
{
    switch (pc_buttons_layout()) {
    case LAYOUT_XBOX:
        *a = 0x2000, *b = 0x4000, *x = 0x8000, *y = 0x1000;
        break;
    case LAYOUT_SWITCH:
        *a = 0x2000, *b = 0x4000, *x = 0x1000, *y = 0x8000;
        break;
    default:
        *a = 0x4000, *b = 0x2000, *x = 0x8000, *y = 0x1000;
        break;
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

/* PS2 controls in a fixed order, and their glyph in each layout. */
enum { B_CIRCLE, B_CROSS, B_TRIANGLE, B_SQUARE, B_L1, B_R1, B_L2, B_R2, B_START, B_SELECT };
static const unsigned char glyph_of[2][10] = {
    { G_XA, G_XB, G_XY, G_XX, G_XLB, G_XRB, G_XLT, G_XRT, G_XMENU, G_XVIEW },
    { G_SA, G_SB, G_SX, G_SY, G_SL, G_SR, G_SZL, G_SZR, G_SPLUS, G_SMINUS },
};

/* Letter colours of the Xbox face buttons (text colour scale, 0x80 = 1.0). */
static const unsigned char xbox_rgb[4][3] = {
    /* at most 0x80 per channel, so the dark body stays dark */
    { 0x30, 0x80, 0x24 }, { 0x80, 0x24, 0x20 }, { 0x24, 0x58, 0x80 }, { 0x80, 0x6C, 0x10 },
};

static int glyph_code(int b)
{
    return EUC_GLYPH0 + glyph_of[pc_buttons_layout() - 1][b];
}

/*
 * The font calls this for every EUC character it draws: for the four
 * controller symbols it returns the code of the layout's glyph and sets rgb
 * to the colour to draw it in; else 0.
 */
int pc_buttons_glyph(int code, unsigned char *rgb)
{
    int b, g;

    if (pc_buttons_layout() == LAYOUT_PS)
        return 0;
    switch (code) {
    case EUC_CIRCLE: b = B_CIRCLE; break;
    case EUC_CROSS: b = B_CROSS; break;
    case EUC_TRIANGLE: b = B_TRIANGLE; break;
    case EUC_SQUARE: b = B_SQUARE; break;
    default: return 0;
    }
    g = glyph_of[layout - 1][b];
    {
        /* text colour 0x404040 marks a dimmed icon (battle key guide) */
        int dim = rgb[0] == 0x40 && rgb[1] == 0x40 && rgb[2] == 0x40;

        if (g <= G_XY)
            memcpy(rgb, xbox_rgb[g - G_XA], 3);
        else
            rgb[0] = rgb[1] = rgb[2] = 0x80;
        if (dim)
            rgb[0] >>= 1, rgb[1] >>= 1, rgb[2] >>= 1;
    }
    return EUC_GLYPH0 + g;
}

/* A font string drawing the layout's glyph of PS2 control b (B_* order:
 * Circle, Cross, Triangle, Square, L1, R1, L2, R2, Start, Select) at
 * scale/16, for draw sites that showed a texture icon. */
const char *pc_buttons_glyph_text(int b, int scale)
{
    static char text[4][16];
    static int next;
    char *t = text[next];
    int code;

    next = (next + 1) & 3;
    if (pc_buttons_layout() == LAYOUT_PS || b < 0 || b > B_SELECT)
        return "";
    code = glyph_code(b);
    t[0] = 0x0B;
    t[1] = 0x19, t[2] = 0x00;
    t[3] = 0x0D, t[4] = 0x00;          /* effect 0: transparent texels stay transparent */
    t[5] = 0x12, t[6] = (char)scale, t[7] = (char)scale;
    t[8] = (char)(code >> 8), t[9] = (char)code;
    t[10] = 0;
    return t;
}

/* EUC code of the font symbol for an end-print button sprite id (the window
 * texture's small icons 0x200-0x203 and boxed icons 0x1600-0x1603, both in
 * the order Circle, Square, Triangle, Cross), or 0. */
int pc_buttons_sprite_code(int id)
{
    static const unsigned short sym[4] = { EUC_CIRCLE, EUC_SQUARE, EUC_TRIANGLE, EUC_CROSS };

    if (pc_buttons_layout() == LAYOUT_PS)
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

    if (pc_buttons_layout() == LAYOUT_PS)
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
    int prev = 0;
    Unit u;

    if (!text || pc_buttons_layout() == LAYOUT_PS)
        return text;
    while (unit_at(p, &u)) {
        const unsigned char *end = NULL;
        int i, code = 0;

        if (u.ch && !is_alnum(prev)) {
            for (i = 0; i < (int)(sizeof(words) / sizeof(words[0])); i++) {
                const unsigned char *e = match_word(p, words[i].word, 0);
                Unit n;

                if (!e || (unit_at(e, &n) && is_alnum(n.ch)))
                    continue;
                if (words[i].kind == 0 ? !button_follows(e, 24) : !button_next(e))
                    continue;
                end = e;
                if (words[i].button <= B_SQUARE) {
                    static const unsigned short sym[4] = { EUC_CIRCLE, EUC_CROSS, EUC_TRIANGLE, EUC_SQUARE };
                    code = sym[words[i].button];
                } else {
                    code = glyph_code(words[i].button);
                }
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
                if ((size_t)(q - (const unsigned char *)text) >= sizeof(ring[0]))
                    return text;
                out = ring[next];
                next = (next + 1) & 7;
                memcpy(out, text, done);
                o = out + done;
            }
            *o++ = (unsigned char)(code >> 8);
            *o++ = (unsigned char)code;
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

/*
 * Plain-text button names for text drawn where glyphs do not suit (the
 * PC title hints use a caption style that draws every glyph in one dark
 * colour): returns fmt with {CIRCLE} {CROSS} {TRIANGLE} {SQUARE} {L1} {R1}
 * {L2} {R2} {START} {SELECT} replaced by the layout's names.
 */
const char *pc_buttons_hint(const char *fmt)
{
    static const char *const keys[10] = { "CIRCLE", "CROSS", "TRIANGLE", "SQUARE", "L1", "R1", "L2", "R2", "START", "SELECT" };
    static const char *const names[3][10] = {
        { "Circle", "Cross", "Triangle", "Square", "L1", "R1", "L2", "R2", "START", "SELECT" },
        { "A", "B", "Y", "X", "LB", "RB", "LT", "RT", "Menu", "View" },
        { "A", "B", "X", "Y", "L", "R", "ZL", "ZR", "+", "-" },
    };
    static char ring[4][256];
    static int next;
    char *out = ring[next], *o = out;
    const char *const *nm = names[pc_buttons_layout()];

    next = (next + 1) & 3;
    while (*fmt && o < out + sizeof(ring[0]) - 16) {
        if (*fmt == '{') {
            const char *end = strchr(fmt, '}');
            int k;

            for (k = 0; end && k < 10; k++)
                if ((size_t)(end - fmt - 1) == strlen(keys[k]) && !strncmp(fmt + 1, keys[k], (size_t)(end - fmt - 1)))
                    break;
            if (end && k < 10) {
                size_t n = strlen(nm[k]);

                memcpy(o, nm[k], n);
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

