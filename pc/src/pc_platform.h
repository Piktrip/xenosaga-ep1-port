/*
 * PC port platform layer (pc/src): shared helpers.
 *
 * These files implement, or stub, everything the game code expects from the
 * Sony SDK, the EE kernel and newlib. They are compiled as ordinary host C
 * (no -malign-double, no EE `long` rewrite), so any structure shared with
 * game code must be declared here with explicit-width members only.
 *
 * Stub convention: PC_STUB() logs the function name to stderr the first time
 * it is called (every time with XENO_PC_TRACE=1) and the function returns a
 * value that lets the caller continue (usually 0 or "success").
 */
#ifndef PC_PLATFORM_H
#define PC_PLATFORM_H

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>

/* threads the port creates start with IEEE floats (pc_fpu.c) */
int pc_pthread_create(pthread_t *restrict t, const pthread_attr_t *restrict attr,
                      void *(*fn)(void *), void *restrict arg);
#define pthread_create pc_pthread_create

#include "pc_ps2.h"

extern int pc_trace;
void pc_stub_hit(const char *subsystem, const char *func, int *once);
void pc_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

#define PC_STUB(subsystem) do { static int _pc_once; pc_stub_hit(subsystem, __func__, &_pc_once); } while (0)

/* The overlay the game last "loaded" (1, 2, 10, 11, 12; 0 = none): MAIN calls
 * into an overlay address dispatch on it (build-pc/ovl/ovl_thunks.S). */
extern int pc_ovl_current;

/* Host directory with the extracted disc (XENO_GAME_DIR, default
 * game/extracted-iso) and optional raw image for sector reads (XENO_ISO). */
const char *pc_game_dir(void);
const char *pc_iso_path(void);
const char *pc_cdvd_loose_path(unsigned int lba);

/* 128-bit game value passed by value (mode(TI) quadword on the EE). */
typedef pc_v4u pc_quad;

#endif /* PC_PLATFORM_H */
