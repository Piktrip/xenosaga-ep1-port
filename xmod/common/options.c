#include "xmod.h"

#ifndef XMOD_DEFAULT_DIFFICULTY
#define XMOD_DEFAULT_DIFFICULTY XMOD_DIFF_ORIGINAL
#endif
#ifndef XMOD_DEFAULT_BONUS
#define XMOD_DEFAULT_BONUS 0
#endif
#ifndef XMOD_DEFAULT_AUTOSAVE
#define XMOD_DEFAULT_AUTOSAVE 1
#endif
#ifndef XMOD_DEFAULT_CHEATS
#define XMOD_DEFAULT_CHEATS 0
#endif

extern unsigned char SaveData[];

void xmodOptDefaults(XmodOptions *o)
{
    o->magic = XMOD_OPTIONS_MAGIC;
    o->difficulty = XMOD_DEFAULT_DIFFICULTY;
    o->bonusRewards = XMOD_DEFAULT_BONUS;
    o->turbo = 0;
    o->battleSpeed = 0;
    o->mashSkip = 0;
    o->freeCamera = 0;
    o->cheats = XMOD_DEFAULT_CHEATS;
    o->noAutosave = !XMOD_DEFAULT_AUTOSAVE;
}

XmodOptions *xmodOpt(void)
{
    XmodOptions *o = (XmodOptions *) (SaveData + XMOD_SAVE_OFFSET);

    if (o->magic != XMOD_OPTIONS_MAGIC || o->difficulty > XMOD_DIFF_HARD)
        xmodOptDefaults(o);
    return o;
}

int xmodPointsMul(void)
{
    XmodOptions *o = xmodOpt();

    switch (o->difficulty) {
    case XMOD_DIFF_EASY:
        return 4;
    case XMOD_DIFF_NORMAL:
        return 2;
    case XMOD_DIFF_HARD:
        return 1;
    default:
        return o->bonusRewards ? 2 : 1;
    }
}

int xmodMoneyMul(void)
{
    XmodOptions *o = xmodOpt();

    switch (o->difficulty) {
    case XMOD_DIFF_EASY:
        return 6;
    case XMOD_DIFF_NORMAL:
        return 4;
    case XMOD_DIFF_HARD:
        return 1;
    default:
        return o->bonusRewards ? 3 : 1;
    }
}
