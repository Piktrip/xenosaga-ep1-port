#ifndef XMOD_H
#define XMOD_H

enum { XMOD_DIFF_ORIGINAL = 0, XMOD_DIFF_EASY = 1, XMOD_DIFF_NORMAL = 2, XMOD_DIFF_HARD = 3 };

enum {
    XMOD_CHEAT_INF_HP = 1 << 0,
    XMOD_CHEAT_INF_EP = 1 << 1,
    XMOD_CHEAT_ONE_HIT_KILL = 1 << 2,
    XMOD_CHEAT_NO_ENCOUNTERS = 1 << 3,
};

/*
 * The mod options live inside SaveData, in the 16 unused bytes at +0x18
 * (documentation/architecture/save-data.md), so every save carries its own
 * settings and the game's own save and load code moves them. A save made by
 * the unmodded game has no magic byte there and gets the build defaults.
 */
typedef struct XmodOptions {
    unsigned char magic;
    unsigned char difficulty;   /* XMOD_DIFF_* */
    unsigned char bonusRewards; /* x2 points, x3 money when difficulty is Original */
    unsigned char turbo;        /* 0 off, 1 = 2x, 2 = 4x (not used yet) */
    unsigned char battleSpeed;  /* 0 = 1x, 1 = 2x */
    unsigned char mashSkip;     /* hold or mash Circle/Cross to fast-forward attacks */
    unsigned char freeCamera;   /* not used yet */
    unsigned char cheats;       /* XMOD_CHEAT_* */
    unsigned char noAutosave;   /* PC: 0 = autosave after every map change (on for older saves) */
} XmodOptions;

#define XMOD_OPTIONS_MAGIC 0x58
#define XMOD_SAVE_OFFSET 0x18

/* The options, validated (defaults written in when the magic is missing). */
XmodOptions *xmodOpt(void);
void xmodOptDefaults(XmodOptions *o);
int xmodPointsMul(void);
int xmodMoneyMul(void);


/* PC-only actions (xmod/main/system_extras.c) that leave the game loop:
 * requested from Game Options or the battle-lost menu, carried out by
 * ControlEntry once Game() has returned. */
enum { XMOD_ACTION_NONE, XMOD_ACTION_TITLE, XMOD_ACTION_LOAD, XMOD_ACTION_QUIT };
void xmodRequestAction(int action);
int xmodPendingAction(void);
int xmodTakeAction(void);
void xmodQuitGame(void);

#endif
