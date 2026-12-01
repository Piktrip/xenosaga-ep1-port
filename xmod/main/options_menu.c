/*
 * "Mod Options" page of the main menu's Configuration screen (MAIN).
 *
 * subMenuSystemMain (src/main/menu_system.c) runs the Configuration screen
 * one frame at a time from MenuWork.state. This hook runs it unchanged, then:
 *
 *   - in the option list (MENU_SYSTEM_STATE_LIST), Triangle switches to the
 *     page by setting MenuWork.nextState to MOD_STATE. No original state
 *     uses that value, so the original panel, message bar and option window
 *     all take their "default" branch and slide off screen by themselves.
 *   - in MOD_STATE it reads the pad for this page; Cross or Triangle go back
 *     to the list, and the original windows slide back in.
 *   - every frame it draws this page's window, which slides in for
 *     MOD_STATE and out otherwise, the same way the original windows move.
 *
 * Up/down picks a row, left/right (or Circle) changes the value. Values are
 * written straight into the options in SaveData, so the next save keeps them.
 */
#include "common.h"
#include "shared.h"
#include "main/e_battle_win_open.h"
#include "main/e_message.h"
#include "main/window_tex_load.h"
#include "main/xgl_sound.h"
#include "xmod.h"

#define MOD_STATE 0x80
#define LIST_STATE 0x10
#define DELAY_CHOICE 8
#define WINDOW_STYLE 0xfffff0
#define ROW_HEIGHT 24
#define WIN_X_ON 40
#define WIN_X_OFF 528
#define WIN_Y 92
#define WIN_W 432
#define VALUE_X 268

enum {
    ROW_DIFFICULTY,
    ROW_BONUS,
    ROW_BATTLE_SPEED,
    ROW_MASH,
    ROW_INF_HP,
    ROW_INF_EP,
    ROW_ONE_HIT,
    ROW_AUTOSAVE,
#ifdef XENO_PC
    ROW_CONTROLLER,             /* global, not per save: pc/src/pc_buttons.c */
#endif
    ROW_COUNT
};

#ifdef XENO_PC
extern int pc_buttons_layout(void);
extern void pc_buttons_set_layout(int value);
extern const char *pc_buttons_layout_name(int value);
extern const char *pc_buttons_hint(const char *fmt);
#endif

/* The fields of MenuWork (MenuSystemWork in src/main/menu_system.c) used here. */
typedef struct ModMenuWork {
    unsigned char unmodeled_00[0x10];
    unsigned char flags;      /* +0x10 */
    unsigned char state;      /* +0x11 */
    unsigned char nextState;  /* +0x12 */
    unsigned char inputDelay; /* +0x13 */
} ModMenuWork;

typedef struct ModPad {
    unsigned char unmodeled_00[0x2a];
    unsigned short pressed;            /* +0x2A */
    unsigned char unmodeled_2c[0x34 - 0x2c];
    unsigned short direction_repeated; /* +0x34 */
} ModPad;

extern ModMenuWork MenuWork;
extern ModPad PadData;

typedef struct ModPage {
    int ready;
    int row;
    WindowDX window;
    EMessageParam label[ROW_COUNT];
    EMessageParam value[ROW_COUNT];
    EMessageParam help;
    EMessageParam hint;
    ECursolMainData cursor;
} ModPage;

static ModPage page;

static const char titleText[] = "Mod Options";
#ifdef XENO_PC
static const char hintText[] = "\xa2\xa4: Mod Options   \xa2\xa2: Load / Title / Quit"; /* the font draws the layout's buttons */
#else
static const char hintText[] = "\xa2\xa4: Mod Options";
#endif

static const char *const labels[ROW_COUNT] = {
    "Difficulty", "Bonus Rewards", "Battle Speed", "Mash to Fast-Forward",
    "Infinite HP", "Infinite EP", "One-Hit Kill", "Autosave at Doorways",
#ifdef XENO_PC
    "Controller",
#endif
};

static const char *const difficultyNames[4] = { "Original", "Easy", "Normal", "Hard" };
static const char *const offOn[2] = { "Off", "On" };
static const char *const speedNames[2] = { "1x", "2x" };

static const char *const difficultyHelp[4] = {
    "Original rewards and damage.",
    "x4 EXP, T.Pts, E.Pts, S.Pts; x6 money.",
    "x2 EXP, T.Pts, E.Pts, S.Pts; x4 money.",
    "Original rewards; enemies deal double damage.",
};

static const char *const rowHelp[ROW_COUNT] = {
    0,
    "With Original: x2 points, x3 money.",
    "Battles run twice as fast.",
    "Hold or mash confirm/cancel during attacks.",
    "Enemies can't lower the party's HP.",
    "Enemies can't drain the party's EP.",
    "Party attacks defeat enemies in one hit.",
    "Saves to the Autosaves list at map changes.",
#ifdef XENO_PC
    "Icons and A/B for your pad; remap in the launcher.",
#endif
};

/* Number of values of a row, and pointers to its byte or cheat bit. */
static int rowValue(XmodOptions *o, int row)
{
    switch (row) {
    case ROW_DIFFICULTY:
        return o->difficulty;
    case ROW_BONUS:
        return o->bonusRewards != 0;
    case ROW_BATTLE_SPEED:
        return o->battleSpeed != 0;
    case ROW_MASH:
        return o->mashSkip != 0;
    case ROW_INF_HP:
        return (o->cheats & XMOD_CHEAT_INF_HP) != 0;
    case ROW_INF_EP:
        return (o->cheats & XMOD_CHEAT_INF_EP) != 0;
    case ROW_ONE_HIT:
        return (o->cheats & XMOD_CHEAT_ONE_HIT_KILL) != 0;
    case ROW_AUTOSAVE:
        return o->noAutosave == 0;
#ifdef XENO_PC
    case ROW_CONTROLLER:
        return pc_buttons_layout();
#endif
    }
    return 0;
}

static void setCheat(XmodOptions *o, int bit, int on)
{
    if (on)
        o->cheats |= bit;
    else
        o->cheats &= ~bit;
}

static void rowStep(XmodOptions *o, int row, int dir)
{
    int count = row == ROW_DIFFICULTY ? 4 : 2;
#ifdef XENO_PC
    if (row == ROW_CONTROLLER)
        count = 3;
#endif
    int v = (rowValue(o, row) + dir + count) % count;

    switch (row) {
    case ROW_DIFFICULTY:
        o->difficulty = v;
        break;
    case ROW_BONUS:
        o->bonusRewards = v;
        break;
    case ROW_BATTLE_SPEED:
        o->battleSpeed = v;
        break;
    case ROW_MASH:
        o->mashSkip = v;
        break;
    case ROW_INF_HP:
        setCheat(o, XMOD_CHEAT_INF_HP, v);
        break;
    case ROW_INF_EP:
        setCheat(o, XMOD_CHEAT_INF_EP, v);
        break;
    case ROW_ONE_HIT:
        setCheat(o, XMOD_CHEAT_ONE_HIT_KILL, v);
        break;
    case ROW_AUTOSAVE:
        o->noAutosave = !v;
        break;
#ifdef XENO_PC
    case ROW_CONTROLLER:
        pc_buttons_set_layout(v);
        break;
#endif
    }
}

static const char *rowText(XmodOptions *o, int row)
{
    int v = rowValue(o, row);

    if (row == ROW_DIFFICULTY)
        return difficultyNames[v];
    if (row == ROW_BATTLE_SPEED)
        return speedNames[v];
#ifdef XENO_PC
    if (row == ROW_CONTROLLER)
        return pc_buttons_layout_name(v);
#endif
    return offOn[v];
}

static void textInit(EMessageParam *m, const char *text)
{
    eMessageSet(m, text);
    m->mode = E_MODE_SHOW_START;
    m->draw_parameter = WINDOW_STYLE + 2;
}

static void pageInit(void)
{
    int row;

    WindowDXSet(&page.window);
    page.window.x = WIN_X_OFF;
    page.window.y = WIN_Y;
    page.window.style = WINDOW_STYLE;
    page.window.width = WIN_W;
    page.window.height = (ROW_COUNT + 1) * ROW_HEIGHT + 12;
    page.window.tag_id = titleText;
    page.window.state = WINDOWDX_STATE_OPEN;
    WindowDXMain(&page.window);
    page.window.state = WINDOWDX_STATE_READY;
    for (row = 0; row < ROW_COUNT; row++) {
        textInit(&page.label[row], labels[row]);
        textInit(&page.value[row], 0);
    }
    textInit(&page.help, 0);
    textInit(&page.hint, hintText);
    page.hint.x = WIN_X_OFF;
    eCursolSet(&page.cursor, 0);
    page.cursor.work = WINDOW_STYLE + 2;
    page.cursor.state = E_MODE_SHOW_START;
    page.ready = 1;
}

static void pageInput(XmodOptions *o)
{
    int dir = 0;

    if ((MenuWork.flags & MENU_FLAG_ENTER) || MenuWork.inputDelay != 0)
        return;
    page.row = MenuSelectMove(page.row, ROW_COUNT, 0);
    if (PadData.direction_repeated == PAD_LEFT)
        dir = -1;
    else if (PadData.direction_repeated == PAD_RIGHT || (PadData.pressed & PAD_CIRCLE))
        dir = 1;
    if (dir != 0) {
        rowStep(o, page.row, dir);
        xglSoundEffectNormalID(SE_CURSOR, 0);
    }
    if (PadData.pressed & (PAD_CROSS | PAD_TRIANGLE)) {
        MenuWork.nextState = LIST_STATE;
        MenuWork.inputDelay = DELAY_CHOICE;
        xglSoundEffectNormalID(SE_CANCEL, 0);
    }
}

static void pageDraw(XmodOptions *o)
{
    short target = MenuWork.state == MOD_STATE ? WIN_X_ON : WIN_X_OFF;
    short hintTarget = MenuWork.state == LIST_STATE ? 64 : WIN_X_OFF;
    int row;

    MoveSlide(&page.window.x, &target, 3.0f);
    WindowDXMain(&page.window);
    for (row = 0; row < ROW_COUNT; row++) {
        int y = page.window.y + row * ROW_HEIGHT + 3;

        page.label[row].x = page.window.x + 19;
        page.label[row].y = y;
        eMessageMain(&page.label[row]);
        page.value[row].text = rowText(o, row);
        page.value[row].x = page.window.x + VALUE_X;
        page.value[row].y = y;
        eMessageMain(&page.value[row]);
    }
    page.help.text = page.row == ROW_DIFFICULTY ? difficultyHelp[o->difficulty] : rowHelp[page.row];
    page.help.x = page.window.x + 19;
    page.help.y = page.window.y + ROW_COUNT * ROW_HEIGHT + 9;
    eMessageMain(&page.help);
    page.cursor.x = page.window.x + 3;
    page.cursor.y = page.window.y + page.row * ROW_HEIGHT + 7;
    eCursolMain(&page.cursor);

    /* Hint under the Configuration window while the option list is shown. */
    MoveSlide(&page.hint.x, &hintTarget, 3.0f);
    page.hint.y = 300;
    if (page.hint.x < 512)
        eMessageMain(&page.hint);
}

#ifdef XENO_PC
/*
 * PC: "System" page, Square in the Configuration list: Load Save, Return To
 * Title, Quit Game. Circle asks for confirmation, a second Circle carries it
 * out. Load and Title close the menus and leave the game loop
 * (xmodRequestAction, src/main/window_tex_load.c); Quit closes the app.
 */
#define SYS_STATE 0x81
#define SYS_CLOSE_STATE 0xf0
#define SYS_Y 140

enum { SYS_LOAD, SYS_TITLE, SYS_QUIT, SYS_COUNT };

typedef struct SysPage {
    int ready;
    int row;
    int confirm;
    WindowDX window;
    EMessageParam label[SYS_COUNT];
    EMessageParam help;
    ECursolMainData cursor;
} SysPage;

static SysPage sys;

static const char sysTitleText[] = "System";
static const char *const sysLabels[SYS_COUNT] = { "Load Save", "Return To Title", "Quit Game" };
static const char *const sysHelp[SYS_COUNT] = {
    "Load a memory card save or an autosave.",
    "Back to the title screen. Unsaved progress is lost.",
    "Close the game. Unsaved progress is lost.",
};
static const char sysConfirmText[] = "Press \xa1\xfb again to confirm, \xa1\xdf to cancel.";

static void sysInit(void)
{
    int row;

    WindowDXSet(&sys.window);
    sys.window.x = WIN_X_OFF;
    sys.window.y = SYS_Y;
    sys.window.style = WINDOW_STYLE;
    sys.window.width = WIN_W;
    sys.window.height = (SYS_COUNT + 1) * ROW_HEIGHT + 12;
    sys.window.tag_id = sysTitleText;
    sys.window.state = WINDOWDX_STATE_OPEN;
    WindowDXMain(&sys.window);
    sys.window.state = WINDOWDX_STATE_READY;
    for (row = 0; row < SYS_COUNT; row++)
        textInit(&sys.label[row], sysLabels[row]);
    textInit(&sys.help, 0);
    eCursolSet(&sys.cursor, 0);
    sys.cursor.work = WINDOW_STYLE + 2;
    sys.cursor.state = E_MODE_SHOW_START;
    sys.ready = 1;
}

static void sysInput(void)
{
    if ((MenuWork.flags & MENU_FLAG_ENTER) || MenuWork.inputDelay != 0)
        return;
    if (!sys.confirm)
        sys.row = MenuSelectMove(sys.row, SYS_COUNT, 0);
    if (PadData.pressed & PAD_CIRCLE) {
        xglSoundEffectNormalID(SE_DECIDE, 0);
        if (!sys.confirm) {
            sys.confirm = 1;
        } else if (sys.row == SYS_QUIT) {
            xmodQuitGame();
        } else {
            sys.confirm = 0;
            xmodRequestAction(sys.row == SYS_LOAD ? XMOD_ACTION_LOAD : XMOD_ACTION_TITLE);
            MenuWork.nextState = SYS_CLOSE_STATE;
            MenuWork.inputDelay = DELAY_CHOICE;
        }
    } else if (PadData.pressed & (PAD_CROSS | PAD_SQUARE)) {
        xglSoundEffectNormalID(SE_CANCEL, 0);
        if (sys.confirm) {
            sys.confirm = 0;
        } else {
            MenuWork.nextState = LIST_STATE;
            MenuWork.inputDelay = DELAY_CHOICE;
        }
    }
}

static void sysDraw(void)
{
    short target = MenuWork.state == SYS_STATE ? WIN_X_ON : WIN_X_OFF;
    int row;

    MoveSlide(&sys.window.x, &target, 3.0f);
    WindowDXMain(&sys.window);
    for (row = 0; row < SYS_COUNT; row++) {
        sys.label[row].x = sys.window.x + 19;
        sys.label[row].y = sys.window.y + row * ROW_HEIGHT + 3;
        eMessageMain(&sys.label[row]);
    }
    sys.help.text = sys.confirm ? sysConfirmText : sysHelp[sys.row];
    sys.help.x = sys.window.x + 19;
    sys.help.y = sys.window.y + SYS_COUNT * ROW_HEIGHT + 9;
    eMessageMain(&sys.help);
    sys.cursor.x = sys.window.x + 3;
    sys.cursor.y = sys.window.y + sys.row * ROW_HEIGHT + 7;
    eCursolMain(&sys.cursor);
}
#endif

/* Called when the Configuration screen opens (subMenuSystemInit). */
void xmodMenuReset(void)
{
    page.ready = 0;
    page.row = 0;
#ifdef XENO_PC
    sys.ready = 0;
    sys.row = 0;
    sys.confirm = 0;
#endif
}

/* Called at the end of every subMenuSystemMain frame. */
void xmodMenuFrame(void)
{
    XmodOptions *o = xmodOpt();

    if (!page.ready)
        pageInit();
    if (MenuWork.state == LIST_STATE && MenuWork.nextState == LIST_STATE
            && MenuWork.inputDelay == 0 && (PadData.pressed & PAD_TRIANGLE)) {
        MenuWork.nextState = MOD_STATE;
        MenuWork.inputDelay = DELAY_CHOICE;
        xglSoundEffectNormalID(SE_DECIDE, 0);
    } else if (MenuWork.state == MOD_STATE) {
        pageInput(o);
    }
#ifdef XENO_PC
    if (!sys.ready)
        sysInit();
    if (MenuWork.state == LIST_STATE && MenuWork.nextState == LIST_STATE
            && MenuWork.inputDelay == 0 && (PadData.pressed & PAD_SQUARE)) {
        MenuWork.nextState = SYS_STATE;
        MenuWork.inputDelay = DELAY_CHOICE;
        sys.confirm = 0;
        xglSoundEffectNormalID(SE_DECIDE, 0);
    } else if (MenuWork.state == SYS_STATE) {
        sysInput();
    }
    sysDraw();
#endif
    pageDraw(o);
}

#ifdef XENO_PC
/*
 * PC: the title screen. Called once per title frame (src/ov02/title.c) with
 * the title's fade level. SELECT quits the game, Triangle opens a Mod
 * Options list drawn with the game font over the title picture (not dimmed:
 * the title's fade quad and the font flush are not ordered, so text could
 * land under it).
 * Values edited there are the defaults for the next game started from the
 * title: always for New Game, and for a loaded save when they were changed
 * during this visit (xmodStartGame). They are kept in mod-options.dat
 * (pc/src/pc_modern.c). Returns 1 while the list is open; the title's own
 * input is then hidden.
 */
#define TITLE_LIST_X 136
#define TITLE_LIST_Y 96
#define TITLE_ROW_H 22
#define TITLE_HINT_X 92
#define TITLE_HINT_Y 356

typedef struct TitlePad {
    unsigned char unmodeled_00[0x2a];
    unsigned short pressed;   /* +0x2A */
    unsigned char unmodeled_2c[0x32 - 0x2c];
    unsigned short mappedPressed; /* +0x32 */
    unsigned short mappedRepeat;  /* +0x34 */
} TitlePad;

extern void xglFontPrint(int x, int y, int color, const char *text);
extern void xglFontPrintDirect(const char *text);
/* The movie caption style with narrow characters (as the Event Theatre list
 * uses): {reset}{shadow, 2 px dark}{style 3}{line height 13}{char width 7}{spacing 0,0} */
static const char pcTextStyle[] =
    "\013\015\002\016\002\002\001\001\001\031\003\025\002\001\015\025\002\002\007\025\003\003\000\000";


/* Prints text at x, y: the style record sets the proportional caption font,
 * the text record after it draws white glyphs with a dark edge. color is
 * unused: the font's color code (FONT_OP_COLOR) draws the glyphs black in
 * this port, so the selected row is marked with ">" instead. */
static void pcText(int x, int y, int color, const char *text)
{
    (void)color;
    xglFontPrint(x, y - 8, 0x00ffffff, pcTextStyle);   /* top depth: the Z buffer may hold the field */
    xglFontPrintDirect(text);
}
extern int pc_mod_defaults_load(void *opt, int n);
extern void pc_mod_defaults_save(const void *opt, int n);

static XmodOptions titleOpts;
static int titleLoaded;
static int titleDirty;
static int titleOpen;
static int titleRow;

static void titleLoad(void)
{
    if (titleLoaded)
        return;
    titleLoaded = 1;
    if (!pc_mod_defaults_load(&titleOpts, sizeof(titleOpts)) || titleOpts.magic != XMOD_OPTIONS_MAGIC
            || titleOpts.difficulty > XMOD_DIFF_HARD)
        xmodOptDefaults(&titleOpts);
}

static void titleDraw(void)
{
    int row;

    pcText(TITLE_LIST_X, TITLE_LIST_Y - 34, 0xFFFFFF, titleText);
    for (row = 0; row < ROW_COUNT; row++) {
        int y = TITLE_LIST_Y + row * TITLE_ROW_H;
        int color = row == titleRow ? 0xFFE070 : 0xE0E0E0;

        if (row == titleRow)
            pcText(TITLE_LIST_X - 16, y, color, ">");
        pcText(TITLE_LIST_X, y, color, labels[row]);
        pcText(TITLE_LIST_X + 190, y, color, rowText(&titleOpts, row));
    }
    pcText(TITLE_LIST_X, TITLE_LIST_Y + ROW_COUNT * TITLE_ROW_H + 10, 0xA0A0A0,
                 titleRow == ROW_DIFFICULTY ? difficultyHelp[titleOpts.difficulty] : rowHelp[titleRow]);
    pcText(TITLE_LIST_X, TITLE_LIST_Y + ROW_COUNT * TITLE_ROW_H + 34, 0xA0A0A0,
                 pc_buttons_hint("Left/Right: Change    {CROSS}: Back"));
}

int xmodTitleFrame(int *fade)
{
    TitlePad *pad = (TitlePad *)&PadData;
    unsigned short pressed = pad->pressed;
    unsigned short repeat = pad->mappedRepeat;
    int dir = 0;

    if (!titleOpen) {
        pcText(TITLE_HINT_X, TITLE_HINT_Y, 0, pc_buttons_hint("{SELECT}: Quit Game     {TRIANGLE}: Mod Options"));
        if (*fade != 0)
            return 0;
        if (pressed & PAD_SELECT) {
            xglSoundEffectNormalID(SE_DECIDE, 0);
            xmodQuitGame();
        }
        if (!(pressed & PAD_TRIANGLE))
            return 0;
        titleLoad();
        titleOpen = 1;
        titleRow = 0;
        xglSoundEffectNormalID(SE_DECIDE, 0);
    } else {
        if (repeat & PAD_UP)
            titleRow = titleRow > 0 ? titleRow - 1 : ROW_COUNT - 1;
        else if (repeat & PAD_DOWN)
            titleRow = titleRow < ROW_COUNT - 1 ? titleRow + 1 : 0;
        if (repeat & (PAD_UP | PAD_DOWN))
            xglSoundEffectNormalID(SE_CURSOR, 0);
        if (repeat & PAD_LEFT)
            dir = -1;
        else if ((repeat & PAD_RIGHT) || (pressed & PAD_CIRCLE))
            dir = 1;
        if (dir != 0) {
            rowStep(&titleOpts, titleRow, dir);
            titleDirty = 1;
            xglSoundEffectNormalID(SE_CURSOR, 0);
        }
        if (pressed & (PAD_CROSS | PAD_TRIANGLE | PAD_START)) {
            titleOpen = 0;
            pc_mod_defaults_save(&titleOpts, sizeof(titleOpts));
            xglSoundEffectNormalID(SE_CANCEL, 0);
        }
    }
    if (titleOpen)
        titleDraw();
    pad->pressed = 0;
    pad->mappedPressed = 0;
    pad->mappedRepeat = 0;
    return 1;
}

/* ControlEntry, right before Game() starts from the title or a load. */
void xmodStartGame(int newGame)
{
    if (newGame)
        titleLoad();
    if (newGame || titleDirty)
        *xmodOpt() = titleOpts;
    titleDirty = 0;
}
#endif

#ifndef XENO_PC
/* PS2 mod build: hooks.json redirects the originals here. The PC build calls
 * xmodMenuReset / xmodMenuFrame from src/main/menu_system.c instead. */
extern void orig_subMenuSystemInit(int workEnd);
extern void orig_subMenuSystemMain(void);

void mod_subMenuSystemInit(int workEnd)
{
    xmodMenuReset();
    orig_subMenuSystemInit(workEnd);
}

void mod_subMenuSystemMain(void)
{
    orig_subMenuSystemMain();
    xmodMenuFrame();
}
#endif
