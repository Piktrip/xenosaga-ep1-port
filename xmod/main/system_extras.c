/*
 * PC-only actions that end the game session (MAIN): Load Save and Return To
 * Title from the Game Options "System" page or the battle-lost menu. The
 * requester leaves the game loop; ControlEntry (src/main/control_entry.c)
 * takes the action once Game() has returned. Quit Game closes the app right
 * away through the window's safe close path (pc/src/pc_video.c).
 */
#ifdef XENO_PC
#include "xmod.h"

extern void pc_request_quit(void);
extern void xglSleep(void);

static int pendingAction;

void xmodRequestAction(int action)
{
    pendingAction = action;
}

int xmodPendingAction(void)
{
    return pendingAction;
}

int xmodTakeAction(void)
{
    int action = pendingAction;

    pendingAction = XMOD_ACTION_NONE;
    return action;
}

void xmodQuitGame(void)
{
    pc_request_quit();
    for (;;)
        xglSleep();
}
#endif

#ifdef XENO_PC
/* "Autosave at Doorways" of the current save (src/main/game.c). */
int xmodAutosaveOn(void)
{
    return xmodOpt()->noAutosave == 0;
}
#endif
