/* SPDX-License-Identifier: GPL-3.0-only WITH GPL-3.0-linking-exception */
/* normalbyproxy synth for the FM1: the SH-101 voice with the MS-20 filter
 * from normalbyproxy (src/audio/synth/sh101.worklet.ts), its effects chain
 * (synthChain.ts) and a 64-step mono sequencer.
 *
 * Threading: everything except sh101_process() belongs to the control task.
 * The control task edits the patch (panel units, as SH101Patch in SH101.ts)
 * and the pattern, and sh101_commit() publishes a double-buffered snapshot of
 * physical values to the ISR. Live keys reach the ISR through a small ring.
 * The ISR never calls libc, never divides and never copies structs. */
#ifndef SH101_H
#define SH101_H
#include "fm1.h"

/* Patch parameters in panel units. Continuous controls are 0..127 (the app's
 * 0..1 sliders); switches count their options, top to bottom as in the app. */
enum sh_param {
    /* lfo */
    SH_LFO_RATE, SH_LFO_WAVE, SH_LFO_QUANT, SH_LFO_DIV,
    /* oscillator */
    SH_VCO_MOD, SH_RANGE, SH_PW, SH_PWM_MODE,
    /* mixer */
    SH_MIX_PULSE, SH_MIX_SAW, SH_MIX_SUB, SH_SUB_TYPE, SH_MIX_NOISE,
    /* filter */
    SH_CUTOFF, SH_RES, SH_ENV_MOD, SH_VCF_MOD, SH_KYB,
    /* envelope */
    SH_ENV_TRIG, SH_ATTACK, SH_DECAY, SH_SUSTAIN, SH_RELEASE,
    /* main / portamento */
    SH_VOLUME, SH_PORTA, SH_PORTA_ON,
    /* fx */
    SH_LPF, SH_HPF, SH_DIST, SH_VERB, SH_DLY_SEND, SH_DLY_DIV, SH_DLY_FDBK,
    /* Not on the app's panel; the dice sets them, as randomPatch() does. */
    SH_TRANSPOSE, SH_TUNE, SH_LFO_SYNC, SH_LFO_TRIG, SH_LFO_INV, SH_VCA_MODE,
    /* voice mode: 0 MONO (one voice, last-note priority), 1 POLY (four voices) */
    SH_POLY,
    /* FM1: tape warble on the output and a random pan per note (up to 15 %) */
    SH_ANALOG,
    SH_PARAMS
};
/* Sequencer and transport settings (stored with the pattern). */
enum sh_seq_setting { SEQ_BPM, SEQ_SWING, SEQ_RATE, SEQ_BARS, SEQ_SETTINGS };

enum { SH_STEPS_PER_BAR = 16, SH_MAX_BARS = 4, SH_MAX_STEPS = 64, SH_MAX_LEN = 16 };
enum { SH_DEFAULT_NOTE = 36 };   /* C2, the SH-101 bass register (SH101.ts) */
enum { SH_CHORD_EXTRA = 2, SH_POLY_VOICES = 4, SH_NO_NOTE = 0xff };
/* len 0 = rest, 1..16 steps held. chord: up to two more notes above `note`
 * (SH_NO_NOTE = none); POLY plays them, MONO plays `note` alone (the app's). */
struct sh_step { uint8_t note, len, chord[SH_CHORD_EXTRA]; };

struct sh_param_info {
    const char *name;         /* panel label, lower case as in the app */
    uint8_t max;              /* 0..max; 127 = continuous slider */
    uint8_t def;              /* defaultPatch() */
    const char *const *options; /* option list for switches, else NULL */
};

/* ---- Control task ---------------------------------------------------------- */
void sh101_init(void);
const struct sh_param_info *sh101_param_info(unsigned param);
unsigned sh101_param(unsigned param);
void sh101_param_set(unsigned param, int value);       /* clamped */
void sh101_param_edit(unsigned param, int delta);      /* clamped */
void sh101_param_text(unsigned param, char out[16]);   /* value readout */
void sh101_init_patch(void);                           /* "init patch" */
void sh101_random_patch(uint32_t seed);                /* the dice */
/* Factory sounds (basses, leads, pads, keys, effects): patch only. */
unsigned sh101_factory_count(void);
const char *sh101_factory_name(unsigned index);
const char *sh101_factory_type(unsigned index);        /* "bass", "lead", "pad", "keys", "fx" */
void sh101_factory_load(unsigned index);

unsigned sh101_seq_setting(unsigned setting);
void sh101_seq_setting_edit(unsigned setting, int delta);
void sh101_seq_setting_text(unsigned setting, char out[16]);
unsigned sh101_seq_length(void);                        /* bars * 16 */
struct sh_step sh101_step(unsigned index);
/* Writes note at index for len steps. Notes may overlap: a note that starts
 * while a long one still holds is played legato (it glides with GLIDE on). */
void sh101_step_write(unsigned index, unsigned note, unsigned len);
void sh101_step_clear(unsigned index);
void sh101_step_add_note(unsigned index, unsigned note);   /* add to the step's chord */
void sh101_step_transpose(unsigned index, int semitones); /* the whole chord */
void sh101_step_length(unsigned index, unsigned len);
unsigned sh101_step_cover(unsigned index);              /* earlier note still holding here, or 255 */
void sh101_pattern_clear(void);
void sh101_pattern_shift(int delta);                    /* rotate the active steps */
void sh101_pattern_transpose(int semitones);

void sh101_play(unsigned on);
unsigned sh101_playing(void);
unsigned sh101_play_step(void);    /* step sounding now (valid while playing) */
void sh101_key(unsigned note, unsigned down);  /* live keys: mono, last-note priority */
void sh101_all_off(void);
/* MIDI routing task: note on/off from DIN, USB or BLE MIDI, any channel. */
void sh101_midi(const uint8_t *message, unsigned bytes);
void sh101_commit(void);           /* publish edits; once per control poll */
unsigned sh101_gate(void);         /* any note sounding (ISR telemetry) */
/* Oscilloscope of the output (Q15, every 4th sample: 11.025 kHz): scope() returns the buffer
 * once a capture is complete, else NULL; arm() starts the next one. */
enum { SH_SCOPE_SAMPLES = 1024 };
const int16_t *sh101_scope(void);
void sh101_scope_arm(void);

/* Whole state for storage: patch + pattern + settings, fixed layout. */
enum { SH101_STATE_BYTES = SH_PARAMS + SEQ_SETTINGS + 4 * SH_MAX_STEPS };
void sh101_state_save(uint8_t out[SH101_STATE_BYTES]);
int sh101_state_load(const uint8_t in[SH101_STATE_BYTES]); /* -1 if invalid */
int sh101_state_load_patch(const uint8_t in[SH101_STATE_BYTES]); /* the sound only */

/* ---- Audio ISR: writes FM1_BLOCK_FRAMES interleaved stereo Q23 frames. ----- */
FM1_AUDIO_CODE void sh101_process(int32_t *output);
/* Diagnostics over USB (transfer.c commands 30/31): audio time per block in
 * 24 MHz board ticks, and switches to find what costs time on the device. */
struct sh101_timing { uint32_t blocks, voices, effects, peak, over; };
void sh101_timing_read(struct sh101_timing *out);   /* and restart */
enum { SH_DIAG_FTZ = 1, SH_DIAG_NO_REVERB = 2, SH_DIAG_NO_ECHO = 4 };
void sh101_diag_set(unsigned flags);
unsigned sh101_diag(void);

/* Host tests: the voice's raw float output (before effects) of the last block. */
#ifdef FM1_HOST_TEST
const float *sh101_test_voice(void);
void sh101_test_due(void);
struct sh_test_event { uint64_t at; uint8_t note, on, seq; };
unsigned sh101_test_log(const struct sh_test_event **log);
void sh101_test_log_clear(void);
float sh101_test_freq(void);
void sh101_test_reverb_ir(float *left, float *right, unsigned frames);
#endif
#endif
