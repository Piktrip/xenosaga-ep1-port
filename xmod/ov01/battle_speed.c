/*
 * Battle speed and mash-to-fast-forward (OV01).
 *
 * battleProc (src/ov01/entry_first_init.c) runs one update per frame:
 *
 *     if (pauseProc() != 0) {
 *         if (battleSeq() == 0) goto end;
 *         thinkProcessExec(); objExec(); ACT_update(); sefExecEffect();
 *     }
 *     ... battleDisp(); xglSleep();
 *
 * pauseProc always returns 1 in the retail game and nothing else calls it,
 * so replacing it gives a hook that runs once per battle frame, right before
 * the normal update. It runs the same update steps extra times, then lets
 * the loop do its own. The battle camera (MCamExec) is stepped with them;
 * it otherwise only runs from battleDisp.
 *
 * During the extra steps the pad's "pressed" and "repeated" halfwords are
 * cleared, so one button press is seen by exactly one update and the
 * command menus can't take it twice. Held buttons are left alone.
 */
#include "xmod.h"

#define PAD_CIRCLE 0x0020
#define PAD_CROSS 0x0040

#define BATTLE_PHASE_SCENARIO_RUN 3 /* batCtrl.field04 while an attack plays */
#define MASH_HOLD_FRAMES 12         /* fast-forward this long after each press */
#define MASH_EXTRA_STEPS 3          /* 4x while mashing */

/* The pad-0 record halfwords at +0x28.. (include/main/xgl_pad.h). */
typedef struct ModPad {
    unsigned char unmodeled_00[0x28];
    unsigned short buttons;            /* +0x28 held */
    unsigned short pressed;            /* +0x2A */
    unsigned short repeated;           /* +0x2C */
    unsigned short released;           /* +0x2E */
    unsigned short directions;         /* +0x30 */
    unsigned short direction_pressed;  /* +0x32 */
    unsigned short direction_repeated; /* +0x34 */
    unsigned short direction_released; /* +0x36 */
} ModPad;

extern ModPad PadData;

static int mashTimer;
static unsigned short savedPad[6];

/*
 * How many extra battle updates to run this frame. dispMode is
 * battleDispMode (1 = the battle view; 2 = the result screen), phase is
 * batCtrl.field04.
 */
int xmodBattleExtraSteps(int dispMode, int phase)
{
    XmodOptions *o = xmodOpt();
    int n = 0;

    if (dispMode != 1)
        return 0;
    if (o->battleSpeed)
        n = 1;
    if (o->mashSkip && phase == BATTLE_PHASE_SCENARIO_RUN) {
        if (PadData.pressed & (PAD_CIRCLE | PAD_CROSS))
            mashTimer = MASH_HOLD_FRAMES;
        if (mashTimer > 0 || (PadData.buttons & (PAD_CIRCLE | PAD_CROSS)))
            n = MASH_EXTRA_STEPS;
    } else {
        mashTimer = 0;
    }
    if (mashTimer > 0)
        mashTimer--;
    return n;
}

/* Hides this frame's button edges from the extra updates, so a press is
 * taken once; xmodPadRestore puts them back for the normal update. */
void xmodPadHide(void)
{
    savedPad[0] = PadData.pressed;
    savedPad[1] = PadData.repeated;
    savedPad[2] = PadData.released;
    savedPad[3] = PadData.direction_pressed;
    savedPad[4] = PadData.direction_repeated;
    savedPad[5] = PadData.direction_released;
    PadData.pressed = PadData.repeated = PadData.released = 0;
    PadData.direction_pressed = PadData.direction_repeated = PadData.direction_released = 0;
}

void xmodPadRestore(void)
{
    PadData.pressed = savedPad[0];
    PadData.repeated = savedPad[1];
    PadData.released = savedPad[2];
    PadData.direction_pressed = savedPad[3];
    PadData.direction_repeated = savedPad[4];
    PadData.direction_released = savedPad[5];
}

#ifndef XENO_PC
/* PS2 mod build: pauseProc is replaced by this. The PC build runs the same
 * loop inside battleProc (src/ov01/entry_first_init.c). */
typedef int (*BattleSeqFunc)(void);

typedef struct BatCtrl {
    int field00;
    int phase; /* +0x04 */
} BatCtrl;

extern BattleSeqFunc battleSeq;
extern int battleDispMode;
extern BatCtrl *batCtrlGet(void);
extern void thinkProcessExec(void);
extern void objExec(void);
extern void ACT_update(void);
extern void sefExecEffect(void);
extern void MCamExec(void);

static int battleEnded(void)
{
    return 0;
}

int mod_pauseProc(void)
{
    int n = xmodBattleExtraSteps(battleDispMode, batCtrlGet()->phase);

    if (n <= 0)
        return 1;
    xmodPadHide();
    while (n-- > 0) {
        if (battleSeq() == 0) {
            /* The battle finished inside an extra step: make the loop's own
             * call return 0 too, so it leaves exactly as it would have. */
            battleSeq = battleEnded;
            break;
        }
        thinkProcessExec();
        objExec();
        ACT_update();
        sefExecEffect();
        MCamExec();
    }
    xmodPadRestore();
    return 1;
}
#endif
