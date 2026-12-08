/* SPDX-License-Identifier: GPL-3.0-only WITH GPL-3.0-linking-exception */
/* Save slots in the FM1 user Flash. Control task only. */
#ifndef SH101_STORE_H
#define SH101_STORE_H
#include "fm1.h"

/* Set to 0 to build a firmware that can never write Flash (SAVE then shows
 * "saving off"). Reading saved slots at boot is unaffected. */
#ifndef SH101_SAVE
#define SH101_SAVE 1
#endif

enum { SH101_SLOTS = 16 };
int sh101_store_init(void);            /* scans slots; returns the newest saved slot or -1 */
unsigned sh101_store_used(unsigned slot);
int sh101_store_load(unsigned slot);   /* 0 ok, else empty/invalid */
int sh101_store_load_sound(unsigned slot); /* the patch only; the pattern stays */
int sh101_store_save(unsigned slot);   /* 0 ok, else an fm1_flash error (or -7: compiled out) */
#endif
