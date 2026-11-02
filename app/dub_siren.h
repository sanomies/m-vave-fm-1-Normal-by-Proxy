/* SPDX-License-Identifier: GPL-3.0-only WITH GPL-3.0-linking-exception */
/* FM1 Dub Siren: oscillator + LFO siren, dub tape echo, spring reverb,
 * master tape warble.
 *
 * Threading: everything except dub_siren_process() belongs to the control
 * task. Control edits a private state, then dub_siren_commit() publishes a
 * double-buffered snapshot. The ISR never calls libc, never divides, never
 * copies structs and never branches through jump tables, so it runs only
 * from SRAM and stays safe while Flash is being written. */
#ifndef DUB_SIREN_H
#define DUB_SIREN_H
#include "fm1.h"

enum dub_param {
    DUB_PITCH,     /* SELECT  : trigger pitch, MIDI note        */
    DUB_DECAY,     /* ALGO    : release time                    */
    DUB_RATE,      /* K1      : LFO rate                        */
    DUB_DEPTH,     /* K2      : LFO depth, semitones            */
    DUB_ECHO,      /* K3      : echo time, 10 ms units          */
    DUB_FEEDBACK,  /* K4      : echo feedback, percent          */
    DUB_WARBLE,    /* PRESETS : master tape wow/flutter, percent */
    DUB_WAVE,      /* LFO     : square, saw, triangle, sine     */
    DUB_SHAPE,     /* EDIT    : LFO shape                       */
    DUB_SPRING,    /* ENV     : spring reverb level, percent    */
    DUB_LFO_FREE,  /* EDIT (hold): LFO restarts per note / free */
    DUB_PARAMS
};
struct dub_param_info { const char *name; uint8_t min, max; };

/* Control task. */
void dub_siren_init(void);
const struct dub_param_info *dub_siren_param_info(unsigned param);
unsigned dub_siren_param(unsigned param);
void dub_siren_param_edit(unsigned param, int delta);
void dub_siren_param_cycle(unsigned param);         /* Next value, wrapping. */
void dub_siren_param_text(unsigned param, char out[12]); /* <= 11 chars */

void dub_siren_key(unsigned note, unsigned down);  /* Mono, last-note priority. */
void dub_siren_trigger(unsigned down);             /* Plays PITCH. */
void dub_siren_latch(unsigned on);
unsigned dub_siren_latched(void);
void dub_siren_spiral(unsigned on);                /* Runaway echo while held. */
void dub_siren_kill(void);                         /* Silence siren and echo. */
unsigned dub_siren_gate(void);
void dub_siren_commit(void);                       /* Once per control poll. */

/* ISR telemetry: sounding pitch (MIDI note * 256), output peak 0..32767. */
unsigned dub_siren_pitch_q8(void);
unsigned dub_siren_peak(void);

/* Oscilloscope: the ISR fills DUB_SCOPE_SAMPLES of the final mono output
 * (Q15, 44.1 kHz) once armed. scope() returns the buffer when a capture is
 * complete, else NULL; arm() starts the next capture. Control task only. */
enum { DUB_SCOPE_SAMPLES = 1024 };
const int16_t *dub_siren_scope(void);
void dub_siren_scope_arm(void);

/* Audio ISR only: writes FM1_BLOCK_FRAMES interleaved stereo Q23 frames. */
FM1_AUDIO_CODE void dub_siren_process(int32_t *output);
#endif
