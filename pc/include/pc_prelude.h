/*
 * PC port: force-included (-include) into every game TU of the PC build,
 * before any game header. Keep it free of system headers (see pc_ps2.h).
 */
#ifndef PC_PRELUDE_H
#define PC_PRELUDE_H

#ifndef XENO_PC
#define XENO_PC 1
#endif

#include "pc_ps2.h"
#include "pc_lang.h"

/* An inline-asm statement pcfix.py could not translate (see its report). */
void pc_ps2_untranslated(const char *file, int line);

/* "Is this a function of ours?" -- the game tests callback pointers against the
 * PS2 code range (word-aligned, 0x1F0000..0x1FFFFFF) before calling them. On
 * the PC the code is the executable's text segment (linker symbols). */
extern char __executable_start[], etext[];
#define PC_IS_CODE_ADDRESS(address) \
    ((unsigned int)(address) >= (unsigned int)__executable_start && (unsigned int)(address) < (unsigned int)etext)

#endif /* PC_PRELUDE_H */
