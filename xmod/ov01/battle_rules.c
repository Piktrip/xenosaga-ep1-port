/*
 * Battle reward multipliers, Hard mode damage and battle cheats (OV01):
 * infinite HP / EP and one-hit kill.
 *
 *   calcResult  (src/ov01/calc.c) hands out one battle's rewards from the gain
 *               record monsGainPtrGet() returns; the result screen shows the
 *               same record, so scaling it first scales what is shown too.
 *   calcHitDmg  (src/ov01/calc.c) resolves one hit into CalcHitInfo.
 */
#include "xmod.h"

#define ACTOR_FLAG_ENEMY 0x40
#define DAMAGE_CAP 9999

/* Only the fields these hooks touch (layouts from src/ov01/calc.c). */
typedef struct CalcMonsGain {
    int exp, tp, ep, sp, money;
} CalcMonsGain;

typedef struct BattleUnit {
    unsigned char task[0x10];
    unsigned int *work; /* +0x10: the battle actor; word 0 holds the actor flags */
} BattleUnit;

typedef struct TgtCmd {
    int tecId;
    BattleUnit *target; /* +0x04 */
} TgtCmd;

typedef struct CalcHitInfo {
    int result; /* low byte: hit mode (1 HP damage, 3 EP damage, ...) */
    int damage;
    int ichigekiHit; /* +0x08: set by the debug one-hit-kill path */
} CalcHitInfo;

typedef struct CalcUnitParam {
    short maxHp; /* +0x00 */
} CalcUnitParam;

extern CalcMonsGain *monsGainPtrGet(void);
extern CalcUnitParam *calcUPGet(BattleUnit *unit);
extern int cfEventGet(void);

static int scale(int value, int mul, int cap)
{
    if (mul <= 1 || value <= 0)
        return value;
    if (value > cap / mul)
        return cap;
    return value * mul;
}

/* Scales the battle's gain record; called at the start of calcResult. */
void xmodRewardsApply(void)
{
    CalcMonsGain *g = monsGainPtrGet();
    int pm = xmodPointsMul();
    int mm = xmodMoneyMul();

    g->exp = scale(g->exp, pm, 9999999);
    g->tp = scale(g->tp, pm, 9999);
    g->ep = scale(g->ep, pm, 9999);
    g->sp = scale(g->sp, pm, 9999);
    g->money = scale(g->money, mm, 999999999);
}

/* Adjusts one resolved hit; called when calcHitDmg has filled in hit. */
void xmodHitAdjust(BattleUnit *user, TgtCmd *cmd, CalcHitInfo *hit)
{
    int userIsEnemy = (*user->work & ACTOR_FLAG_ENEMY) != 0;
    int targetIsEnemy = (*cmd->target->work & ACTOR_FLAG_ENEMY) != 0;
    unsigned char mode = (unsigned char) hit->result;
    XmodOptions *o = xmodOpt();

    if (userIsEnemy && !targetIsEnemy) {
        if ((mode == 1 && (o->cheats & XMOD_CHEAT_INF_HP))
                || (mode == 3 && (o->cheats & XMOD_CHEAT_INF_EP))) {
            hit->damage = 0;
        } else if ((mode == 1 || mode == 3) && o->difficulty == XMOD_DIFF_HARD) {
            hit->damage = scale(hit->damage, 2, DAMAGE_CAP);
        }
    } else if (!userIsEnemy && targetIsEnemy && (o->cheats & XMOD_CHEAT_ONE_HIT_KILL)
            && mode < 2 && !(cfEventGet() & 1)) {
        /* Same as the game's debug "PL ICHIGEKI" path: a hit (or a miss)
         * becomes HP damage equal to the target's max HP. Event battles
         * that zero party damage (cfEventGet bit 0) are left alone. */
        hit->result = 1;
        hit->ichigekiHit = 1;
        hit->damage = calcUPGet(cmd->target)->maxHp;
    }
}

#ifndef XENO_PC
/* PS2 mod build: hooks.json redirects the originals here. The PC build calls
 * xmodRewardsApply / xmodHitAdjust from src/ov01/calc.c instead. */
extern int orig_calcResult(int *results);
extern int orig_calcHitDmg(BattleUnit *user, TgtCmd *cmd, CalcHitInfo *hit);

int mod_calcResult(int *results)
{
    xmodRewardsApply();
    return orig_calcResult(results);
}

int mod_calcHitDmg(BattleUnit *user, TgtCmd *cmd, CalcHitInfo *hit)
{
    int r = orig_calcHitDmg(user, cmd, hit);

    xmodHitAdjust(user, cmd, hit);
    return r;
}
#endif
