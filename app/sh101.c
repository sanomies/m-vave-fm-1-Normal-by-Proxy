/* SPDX-License-Identifier: GPL-3.0-only WITH GPL-3.0-linking-exception */
/* normalbyproxy synth: SH-101 voice + MS-20 filter + effects + sequencer.
 *
 *   keys / sequencer -> mono voice (sh101.worklet.ts, Braids removed):
 *       polyBLEP saw + pulse (PWM) + sub + noise -> mixer
 *       -> MS-20 lowpass (two TPT one-poles, LED-clipped HP feedback)
 *       -> VCA (ENV or GATE) -> output knee
 *   -> distortion (parallel tanh) -> HPF -> LPF            (synthChain.ts)
 *   -> dry + tape echo (11.025 kHz loop) + plate reverb (22.05 kHz FDN)
 *   -> x0.9 (ENGINE_OUT) -> master
 *
 * The voice is a straight float port; constants and curves are the app's.
 * Differences that the hardware forces are marked "FM1:".
 *
 * Audio rules (fm1.h): sh101_process and everything it calls run from SRAM
 * during Flash programming. No libc, no division (sh_rcp), no struct copies,
 * no switch or equality chains (jump tables live in Flash). Tables the ISR
 * reads are computed at init into RAM. */
#include "sh101.h"
#include "sh101_math.h"
#include <string.h>

#define SR 44100.0f
#define INV_SR (1.0f / 44100.0f)
#ifndef SH_CTRL
#define SH_CTRL 16U            /* control-rate segment (worklet: <= 128) */
#endif
#define ISR_INLINE SH_INLINE
/* Control-side code (UI thread): built for size, not speed (Flash limit). */
#define SH_CTL __attribute__((minsize))
/* Larger audio helpers: one copy each, in SRAM like sh101_process (inlining
 * them everywhere tripled the RAM code). */
#ifdef FM1_HOST_TEST
#define ISR_FN static __attribute__((noinline))
#else
#define ISR_FN static FM1_AUDIO_CODE
#endif

/* ---- Parameter table ------------------------------------------------------ */
static const char *const opt_wave[] = {"sin", "saw", "sqr", "random", "noise"};
static const char *const opt_onoff[] = {"off", "on"};
/* LFO_DIV_ORDER from SH101.ts: the RATE slider's order, slowest first. */
static const char *const opt_div[] = {"4", "2", "1", "1/2", "1/4", "1/8", "1/16", "1/32"};
static const float div_beats[8] = {16, 8, 4, 2, 1, 0.5f, 0.25f, 0.125f};
static const char *const opt_range[] = {"16'", "8'", "4'", "2'"};
static const char *const opt_source[] = {"lfo", "man", "env"};
static const char *const opt_sub[] = {"1 oct", "2 oct", "2 oct"};
static const char *const opt_trig[] = {"gate+trig", "gate", "lfo"};
static const char *const opt_dly[] = {"1/16", "1/8", "3/16", "1/4"};
static const char *const opt_transpose[] = {"l", "n", "h"};
static const char *const opt_vca[] = {"env", "gate"};
static const char *const opt_poly[] = {"mono", "poly"};

/* Defaults are defaultPatch() in SH101.ts, sliders scaled 0..1 -> 0..127. */
static const struct sh_param_info param_info[SH_PARAMS] = {
    [SH_LFO_RATE] = {"rate", 127, 76, NULL},      /* 0.6 */
    [SH_LFO_WAVE] = {"wave", 4, 0, opt_wave},
    [SH_LFO_QUANT] = {"sync", 1, 0, opt_onoff},
    [SH_LFO_DIV] = {"rate", 7, 4, opt_div},       /* 1/4 */
    [SH_VCO_MOD] = {"mod", 127, 0, NULL},
    [SH_RANGE] = {"range", 3, 0, opt_range},
    [SH_PW] = {"pw", 127, 0, NULL},               /* FM1: 0, a square (app 0.45) */
    [SH_PWM_MODE] = {"source", 2, 0, opt_source},
    [SH_MIX_PULSE] = {"sqr", 127, 0, NULL},
    [SH_MIX_SAW] = {"saw", 127, 127, NULL},
    [SH_MIX_SUB] = {"sub", 127, 0, NULL},
    [SH_SUB_TYPE] = {"sub mode", 2, 0, opt_sub},
    [SH_MIX_NOISE] = {"noise", 127, 6, NULL},     /* 0.05 */
    [SH_CUTOFF] = {"cut", 127, 127, NULL},
    [SH_RES] = {"res", 127, 6, NULL},             /* 0.05 */
    [SH_ENV_MOD] = {"env", 127, 6, NULL},         /* 0.05 */
    [SH_VCF_MOD] = {"mod", 127, 0, NULL},
    [SH_KYB] = {"key", 127, 127, NULL},
    [SH_ENV_TRIG] = {"trig", 2, 0, opt_trig},
    [SH_ATTACK] = {"a", 127, 0, NULL},            /* FM1: 0, instant (app 0.06) */
    [SH_DECAY] = {"d", 127, 64, NULL},            /* 0.5 */
    [SH_SUSTAIN] = {"s", 127, 127, NULL},
    [SH_RELEASE] = {"r", 127, 0, NULL},           /* FM1: 0, instant (app 0.07) */
    [SH_VOLUME] = {"vol", 127, 127, NULL},
    [SH_PORTA] = {"time", 127, 0, NULL},
    [SH_PORTA_ON] = {"glide", 1, 0, opt_onoff},
    [SH_LPF] = {"lpf", 127, 127, NULL},
    [SH_HPF] = {"hpf", 127, 0, NULL},
    [SH_DIST] = {"dist", 127, 0, NULL},
    [SH_VERB] = {"verb", 127, 0, NULL},
    [SH_DLY_SEND] = {"dly", 127, 0, NULL},
    [SH_DLY_DIV] = {"time", 3, 1, opt_dly},       /* 1/8 */
    [SH_DLY_FDBK] = {"fdbk", 127, 38, NULL},      /* 0.3 */
    [SH_TRANSPOSE] = {"transpose", 2, 1, opt_transpose},
    [SH_TUNE] = {"tune", 127, 64, NULL},
    [SH_LFO_SYNC] = {"lfo sync", 1, 0, opt_onoff},
    [SH_LFO_TRIG] = {"lfo trig", 1, 0, opt_onoff},
    [SH_LFO_INV] = {"lfo inv", 1, 0, opt_onoff},
    [SH_VCA_MODE] = {"vca", 1, 0, opt_vca},
    [SH_POLY] = {"voices", 1, 0, opt_poly},
    [SH_ANALOG] = {"analogue feel", 127, 0, NULL},
};

/* ---- Control state ---------------------------------------------------------- */
static uint8_t patch[SH_PARAMS];
static uint8_t seq_settings[SEQ_SETTINGS];
static const uint8_t seq_min[SEQ_SETTINGS] = {40, 0, 0, 1};
static const uint8_t seq_max[SEQ_SETTINGS] = {220, 127, 1, 4};
static const uint8_t seq_def[SEQ_SETTINGS] = {120, 0, 0, 1};
/* The pattern. The ISR reads it in place: single bytes, written note-then-
 * len, so the worst a race can do is play a just-edited step one pass late. */
static struct sh_step steps[SH_MAX_STEPS];
static unsigned play_on;
static uint32_t play_serial, edit_serial, allnotes_serial;

/* ---- Snapshot shared with the ISR ----------------------------------------- */
struct sh_audio_params {
    /* voice (VoicePatch, physical units) */
    float volume, porta_c, pitch_mul;
    float lfo_inc, lfo_inv_beats, lfo_bpm_inc, lfo_sign;
    float vco_mod_oct, pw, mix_pulse, mix_saw, mix_sub, mix_noise;
    float cutoff_log2, res, env_mod_oct, vcf_lfo_oct, kyb;
    float a_c, d_c, r_c, sustain;
    uint32_t synced, glide, lfo_wave, lfo_sync, lfo_trig, pwm_mode, sub_type, vca_mode, env_trig;
    /* effects (synthChain.ts) */
    float dist_drive, dist_wet, dist_dry, hpf_hz, lpf_hz;
    float dly_send, dly_fb, dly_time_q, rev_send;
    /* transport */
    float step_samples, swing_samples, beat_inc;
    uint32_t seq_len, rate_quarters; /* steps; 16ths per step * 4 / 4 */
    uint32_t play, play_serial, edit_serial, allnotes_serial, poly;
    float analog;   /* 0..1: tape warble depth and the random pan width */
};
static struct sh_audio_params published[2];
static volatile uint32_t published_index;

/* Live keys, control task -> ISR: note | 0x80 for down. MIDI input has its
 * own ring, so each ring keeps a single producer (the MIDI routing task). */
enum { KEY_RING = 32 };
static volatile uint8_t key_ring[KEY_RING], midi_ring[KEY_RING];
static volatile uint32_t key_write, key_read, midi_write, midi_read;

/* ---- ISR telemetry ---------------------------------------------------------- */
static volatile uint32_t telemetry_step, telemetry_gate;
/* Oscilloscope: the ISR fills it with the final mono output once armed. */
static int16_t scope_buffer[SH_SCOPE_SAMPLES];
static volatile uint32_t scope_fill = SH_SCOPE_SAMPLES; /* == size: full */

/* ---- ISR state ------------------------------------------------------------------ */
enum { HELD_MAX = 16 };
/* One SH-101 voice (a worklet instance in the app). MONO uses vo[0] only;
 * POLY shares notes among all four (voicePool.ts). */
struct sh_voice {
    float freq, target_freq;
    float ph_saw, ph_pulse, ph_sub, ph_lfo, sh_val, lfo_noise;
    float env, amp;
    float f1, f2, hps, fb_out;
    uint32_t stage, gate, cur_note, nheld;
    uint8_t held[HELD_MAX];
    /* pool bookkeeping */
    uint32_t pool_note, started, busy_until, live;
    float pan;   /* analogue feel: this note's place, -0.15 .. 0.15 at full */
};
static struct sh_voice vo[SH_POLY_VOICES];
static uint8_t live_voice[128];   /* POLY: the voice a held key plays, or 0xff */
static struct {
    /* shared: knob smoothing, noise, mode */
    float cut_l2, res_s, envmod_s, cut_rate, res_rate, envmod_rate;
    uint32_t noise, poly_seen, clock;
    uint32_t edit_seen, play_seen, allnotes_seen, since_edit;
    /* transport */
    float beat_pos, to_step;
    uint32_t ix, grid, playing;
    /* effects */
    float dist_drive, dist_wet, dist_dry, hpf_hz, lpf_hz;
    float dly_send, dly_fb, dly_time, rev_send;
    float fx_c, dly_c, amp_c, block_c;    /* smoothing constants */
} v;
static float voice[FM1_BLOCK_FRAMES];
static float inv_tanh3, inv_tanh16;
static float hpf_c[5], lpf_c[5], hpf_z[2], lpf_z[2], aa_z[2], lp_z[2], hp_z[2];
#ifdef FM1_HOST_TEST
static float test_voice[FM1_BLOCK_FRAMES];
const float *sh101_test_voice(void) { return test_voice; }
float sh101_test_freq(void) { return vo[0].freq; }
/* The worklet renders a whole block when a note is due on its last edge;
 * the reference test announces such a note one block ahead. */
static unsigned test_due;
void sh101_test_due(void) { test_due = 1; }
/* Note log: absolute sample time, note, on/off, sequencer flag. */
static struct sh_test_event test_log[256];
static unsigned test_log_count;
static uint64_t test_clock;     /* samples rendered before this block */
static uint32_t test_offset;    /* sample within the block being rendered */
unsigned sh101_test_log(const struct sh_test_event **log) { *log = test_log; return test_log_count; }
void sh101_test_log_clear(void) { test_log_count = 0; test_clock = 0; }
static void test_note(uint32_t note, uint32_t on, uint32_t seq)
{
    if (test_log_count < 256) {
        struct sh_test_event *e = &test_log[test_log_count++];
        e->at = test_clock + test_offset; e->note = (uint8_t)note; e->on = (uint8_t)on; e->seq = (uint8_t)seq;
    }
}
#define TEST_NOTE(n, on, seq) test_note(n, on, seq)
#define TEST_AT(x) (test_offset = (x))
#define TEST_BLOCK_END() (test_clock += FM1_BLOCK_FRAMES)
#else
#define TEST_NOTE(n, on, seq) ((void)0)
#define TEST_AT(x) ((void)0)
#define TEST_BLOCK_END() ((void)0)
#endif

/* Pending sequencer events, block-relative sample times. */
enum { EVENTS = 32 };
/* on events carry the index of their off; offs carry the voice that plays */
static struct { float at; uint8_t note, on, used, voice, pair; } events[EVENTS];

/* ---- Tables (computed at init, read by the ISR) ---------------------------- */
/* tanh on |x| in [0, 8], 64 points per unit. Indexed by |x| directly (no
 * offset) so tiny values keep full precision: self-oscillation grows from a
 * 1e-6 seed through this curve. */
enum { TANH_N = 512 };
#define TANH_SCALE 64.0f
static float tanh_table[TANH_N + 2];
ISR_INLINE float tanh_t(float x)
{
    float a = sh_min(sh_abs(x), 7.99f) * TANH_SCALE;
    int i = (int)a;
    float y = tanh_table[i] + (tanh_table[i + 1] - tanh_table[i]) * (a - (float)i);
    return x < 0.0f ? -y : y;
}
/* G = g/(1+g), g = tan(pi fc/sr), on a log2(fc) grid from 8 Hz to 16 kHz. */
enum { G_N = 352 };            /* 32 points per octave over 11 octaves */
#define G_LO 3.0f              /* log2(8) */
static float g_table[G_N + 2];
ISR_INLINE float tpt_g(float log2_fc)
{
    float p = (sh_clamp(log2_fc, G_LO, G_LO + 11.0f) - G_LO) * 32.0f;
    int i = (int)p;
    float f = p - (float)i;
    return g_table[i] + (g_table[i + 1] - g_table[i]) * f;
}
SH_CTL static void build_tables(void)
{
    for (unsigned i = 0; i < TANH_N + 2; ++i)
        tanh_table[i] = sh_tanh((float)i / TANH_SCALE);
    for (unsigned i = 0; i < G_N + 2; ++i) {
        float fc = sh_exp2(G_LO + (float)i / 32.0f);
        float w = SH_PI * sh_min(fc, 20000.0f) / SR;
        float s = sh_sin_cycles(w / (2.0f * SH_PI)), c = sh_sin_cycles(w / (2.0f * SH_PI) + 0.25f);
        float g = s / c;
        g_table[i] = g / (1.0f + g);
    }
}

/* ---- Effects buffers ------------------------------------------------------- */
/* FM1: RAM is tight, so the echo loop runs at a quarter rate. Its own loop
 * filters keep it under 2.8 kHz, so 11.025 kHz loses nothing audible.
 * 2^13 int16 samples = 16 KiB = 743 ms: 1/4 down to 81 BPM (longer clamps).
 * SH_DELAY_LOG2 14 doubles it if the FM1's RAM allows. */
#ifndef SH_DELAY_LOG2
#define SH_DELAY_LOG2 13
#endif
#define DLY_SIZE (1U << SH_DELAY_LOG2)
#define DLY_MASK (DLY_SIZE - 1U)
#define DLY_SR (SR * 0.25f)
static int16_t dly_line[DLY_SIZE];
static struct {
    uint32_t write, phase;
    float acc, out_prev, out_now;
} dly;
/* Biquad coefficients {b0, b1, b2, a1, a2}, Web Audio's (RBJ, Q in dB):
 * echo anti-alias 4 kHz @44.1k, loop LP 2800 / HP 130 @11.025k. */
static float aa_c[5], lp_c[5], hp_c[5];

/* FM1: a 4-line feedback delay network replaces the 2.2 s convolution plate.
 * It runs at 22.05 kHz; the app's impulse is one-pole lowpassed noise, dark
 * enough for half rate. */
enum { REV_LINES = 4, REV_AP = 4 };
/* Tables the ISR reads live in RAM (FM1_AUDIO_DATA), never in Flash. */
static const uint16_t rev_len[REV_LINES] FM1_AUDIO_DATA = {877, 1049, 1229, 1433};
static const uint16_t rev_ap_len[REV_AP] FM1_AUDIO_DATA = {105, 79, 281, 205};
static const float rev_ap_g[REV_AP] FM1_AUDIO_DATA = {0.75f, 0.75f, 0.625f, 0.625f};
static int16_t rev_line0[877], rev_line1[1049], rev_line2[1229], rev_line3[1433];
static int16_t rev_ap0[105], rev_ap1[79], rev_ap2[281], rev_ap3[205];
static int16_t *const rev_lines[REV_LINES] FM1_AUDIO_DATA = {rev_line0, rev_line1, rev_line2, rev_line3};
static int16_t *const rev_aps[REV_AP] FM1_AUDIO_DATA = {rev_ap0, rev_ap1, rev_ap2, rev_ap3};
static float rev_gain[REV_LINES];
/* Analogue feel: tape warble, as a pitch movement of every voice (and of the
 * tape echo's time), built from three irregular layers like a real transport:
 *   drift    wanders between random points at random 1.2-3 s intervals
 *   wow      a 0.2-0.45 Hz wobble whose speed and depth keep wandering
 *   flutter  a 4-6 Hz shimmer, its rate and depth wandering too
 * At full the pitch typically swings +-20 cents, now and then further, like
 * worn tape. Being a pitch movement, not a delay line, it adds no latency. */
#ifndef WARBLE_CENTS
#define WARBLE_CENTS 2.6f   /* scale for the layers' depths below */
#endif
static struct {
    float depth, mul;                                   /* knob (smoothed), pitch factor */
    float drift, drift_mid, drift_target; uint32_t drift_left;
    float wow_ph, wow_rate, wow_amp, wow_amp_target;
    float flut_ph, flut_rate, flut_amp;
} warble;
/* Output: the notes' pan (smoothed) and a look-ahead limiter. The limiter
 * sees each sample 32 samples (0.7 ms) before it plays, so its gain can ease
 * down ahead of a peak instead of jumping (no crackle); a final clamp only
 * catches what the 0.7 ms ramp could not. */
enum { LOOK = 32 };
static float look_l[LOOK], look_r[LOOK];
static struct { float pan, env, gain; uint32_t at; } outs;
/* Diagnostics: per-block timing (TIMER4, the board's free-running 24 MHz
 * timebase) and switches. Near-zero flush is on by default. */
#ifdef FM1_HOST_TEST
#define SH_TICKS() 0U
#else
#define SH_TICKS() (*(volatile uint32_t *)0x10804U)
#endif
static volatile uint32_t diag_flags = SH_DIAG_FTZ;
static volatile struct sh101_timing timing;
SH_INLINE uint32_t tick_span(uint32_t a, uint32_t b) { uint32_t d = b - a; return d > 0x80000000U ? a - b : d; }
/* Recursive state that decays toward zero must not linger as a subnormal
 * float: on many FPUs every operation on one is far slower (a reverb or
 * echo tail fading out would starve the audio). Flushed once per block;
 * nothing audible is below 1e-15. */
SH_INLINE void ftz(float *x) { if (sh_abs(*x) < 1e-15f) *x = 0.0f; }
static struct {
    uint32_t pos[REV_LINES], ap_pos[REV_AP], phase;
    float lp[REV_LINES], acc, l_prev, r_prev, l_now, r_now;
} rev;
#define REV_DAMP 0.72f   /* one-pole in each line: about 5 kHz at 22.05 kHz */
#define REV_T60 6.6f    /* nominal; the in-loop damping shortens it to about the app's 2.2 s plate */
#define REV_OUT 0.434f    /* calibrated in tests: impulse L2 ~ the app's plate */
#define Q15 16384.0f
#define INV_Q15 (1.0f / 16384.0f)
ISR_INLINE int16_t to_q(float x)
{
    x *= Q15;
    return (int16_t)(x > 32767.0f ? 32767 : x < -32767.0f ? -32767 : (int)x);
}

/* ---- Small helpers (control task) ------------------------------------------- */
SH_CTL static float unit(unsigned param) { return (float)patch[param] * (1.0f / 127.0f); }
SH_CTL static void bq_design(float *b, float hz, float q_db, float sr, unsigned high)
{
    float w = hz / sr, c = sh_sin_cycles(w + 0.25f), s = sh_sin_cycles(w);
    float alpha = s / (2.0f * sh_exp2(q_db * (3.32192809f / 20.0f)));
    float a0 = 1.0f / (1.0f + alpha), k = high ? 1.0f + c : 1.0f - c;
    b[0] = k * 0.5f * a0; b[1] = (high ? -k : k) * a0; b[2] = b[0];
    b[3] = -2.0f * c * a0; b[4] = (1.0f - alpha) * a0;
}
SH_CTL static float coef(float seconds) { return 1.0f - sh_exp(-1.0f / (seconds * SR)); }

/* ---- Control task: patch -------------------------------------------------------- */
SH_CTL const struct sh_param_info *sh101_param_info(unsigned param)
{
    return param < SH_PARAMS ? &param_info[param] : NULL;
}
SH_CTL unsigned sh101_param(unsigned param) { return param < SH_PARAMS ? patch[param] : 0; }
SH_CTL void sh101_param_set(unsigned param, int value)
{
    if (param >= SH_PARAMS) return;
    int max = param_info[param].max;
    patch[param] = (uint8_t)(value < 0 ? 0 : value > max ? max : value);
}
SH_CTL void sh101_param_edit(unsigned param, int delta)
{
    if (param < SH_PARAMS) sh101_param_set(param, (int)patch[param] + delta);
}
/* ---- Factory presets: sounds made for this synth, as panel settings over
 * the init patch. Each is a name and (parameter, value) pairs. ---------------- */
struct sh_factory { const char *name; uint8_t set[24][2]; };
/* the list's sections, in order, and where each starts */
static const char *const factory_types[] = {"bass", "lead", "pad", "keys", "fx"};
static const uint8_t factory_type_start[] = {0, 18, 32, 44, 54};
#define END {255, 0}
#define QUIET {SH_MIX_NOISE, 0}
static const struct sh_factory factory[] = {
    /* ---- basses ---- */
    {"sub bass", {{SH_MIX_SAW, 0}, {SH_MIX_SUB, 127}, {SH_MIX_PULSE, 40}, {SH_PW, 0}, {SH_PWM_MODE, 1},
                  {SH_CUTOFF, 52}, {SH_RES, 12}, {SH_ENV_MOD, 40}, {SH_KYB, 90}, {SH_DECAY, 60}, {SH_SUSTAIN, 90},
                  {SH_RELEASE, 12}, QUIET, END}},
    {"acid bass", {{SH_MIX_SAW, 127}, {SH_CUTOFF, 38}, {SH_RES, 104}, {SH_ENV_MOD, 92}, {SH_KYB, 70},
                   {SH_DECAY, 48}, {SH_SUSTAIN, 0}, {SH_RELEASE, 14}, {SH_PORTA_ON, 1}, {SH_PORTA, 34},
                   {SH_DIST, 30}, {SH_DLY_SEND, 30}, {SH_DLY_DIV, 2}, QUIET, END}},
    {"pluck bass", {{SH_MIX_SAW, 0}, {SH_MIX_PULSE, 127}, {SH_PW, 50}, {SH_PWM_MODE, 1}, {SH_MIX_SUB, 70},
                    {SH_CUTOFF, 46}, {SH_RES, 44}, {SH_ENV_MOD, 76}, {SH_DECAY, 44}, {SH_SUSTAIN, 0}, {SH_RELEASE, 16},
                    QUIET, END}},
    {"fat bass", {{SH_MIX_SAW, 127}, {SH_MIX_SUB, 100}, {SH_SUB_TYPE, 1}, {SH_CUTOFF, 58}, {SH_RES, 34},
                  {SH_ENV_MOD, 44}, {SH_DECAY, 62}, {SH_SUSTAIN, 70}, {SH_RELEASE, 14}, {SH_DIST, 36}, QUIET, END}},
    {"rubber bass", {{SH_MIX_SAW, 0}, {SH_MIX_PULSE, 110}, {SH_PW, 30}, {SH_PWM_MODE, 2}, {SH_MIX_SUB, 90},
                     {SH_CUTOFF, 44}, {SH_RES, 62}, {SH_ENV_MOD, 54}, {SH_DECAY, 56}, {SH_SUSTAIN, 40}, {SH_RELEASE, 18},
                     {SH_PORTA_ON, 1}, {SH_PORTA, 28}, QUIET, END}},
    {"reso bass", {{SH_MIX_SAW, 127}, {SH_CUTOFF, 45}, {SH_RES, 90}, {SH_ENV_MOD, 40}, {SH_KYB, 100},
                   {SH_DECAY, 70}, {SH_SUSTAIN, 60}, {SH_RELEASE, 16}, QUIET, END}},
    {"octave bass", {{SH_MIX_SAW, 110}, {SH_MIX_PULSE, 70}, {SH_PW, 40}, {SH_PWM_MODE, 1}, {SH_MIX_SUB, 110},
                     {SH_SUB_TYPE, 1}, {SH_CUTOFF, 64}, {SH_RES, 26}, {SH_ENV_MOD, 36}, {SH_DECAY, 50},
                     {SH_SUSTAIN, 50}, {SH_RELEASE, 14}, QUIET, END}},
    {"dub bass", {{SH_MIX_SAW, 0}, {SH_MIX_PULSE, 90}, {SH_PW, 0}, {SH_PWM_MODE, 1}, {SH_MIX_SUB, 127},
                  {SH_CUTOFF, 40}, {SH_RES, 20}, {SH_ENV_MOD, 20}, {SH_DECAY, 80}, {SH_SUSTAIN, 110}, {SH_RELEASE, 24},
                  {SH_LPF, 70}, {SH_VERB, 24}, QUIET, END}},
    {"wobble bass", {{SH_MIX_SAW, 127}, {SH_MIX_SUB, 80}, {SH_CUTOFF, 40}, {SH_RES, 70}, {SH_ENV_MOD, 20},
                     {SH_LFO_WAVE, 0}, {SH_LFO_QUANT, 1}, {SH_LFO_DIV, 5}, {SH_VCF_MOD, 96}, {SH_SUSTAIN, 127},
                     {SH_RELEASE, 10}, {SH_DIST, 24}, QUIET, END}},
    {"deep bass", {{SH_MIX_SAW, 40}, {SH_MIX_SUB, 127}, {SH_SUB_TYPE, 1}, {SH_CUTOFF, 35}, {SH_RES, 10},
                   {SH_ENV_MOD, 20}, {SH_DECAY, 70}, {SH_SUSTAIN, 100}, {SH_RELEASE, 14}, QUIET, END}},
    {"growl bass", {{SH_MIX_SAW, 127}, {SH_MIX_SUB, 90}, {SH_CUTOFF, 30}, {SH_RES, 80}, {SH_LFO_WAVE, 2},
                    {SH_LFO_RATE, 70}, {SH_VCF_MOD, 60}, {SH_SUSTAIN, 127}, {SH_RELEASE, 12}, {SH_DIST, 50}, QUIET, END}},
    {"funk bass", {{SH_MIX_SAW, 0}, {SH_MIX_PULSE, 127}, {SH_PW, 60}, {SH_PWM_MODE, 1}, {SH_CUTOFF, 40},
                   {SH_RES, 70}, {SH_ENV_MOD, 80}, {SH_DECAY, 36}, {SH_SUSTAIN, 10}, {SH_RELEASE, 10},
                   {SH_PORTA_ON, 1}, {SH_PORTA, 20}, QUIET, END}},
    {"sine bass", {{SH_MIX_SAW, 0}, {SH_RES, 127}, {SH_CUTOFF, 30}, {SH_KYB, 127}, {SH_ENV_MOD, 0},
                   {SH_SUSTAIN, 127}, {SH_RELEASE, 14}, QUIET, END}},
    {"pulse bass", {{SH_MIX_SAW, 0}, {SH_MIX_PULSE, 127}, {SH_PW, 90}, {SH_PWM_MODE, 1}, {SH_MIX_SUB, 60},
                    {SH_CUTOFF, 60}, {SH_RES, 20}, {SH_ENV_MOD, 30}, {SH_DECAY, 50}, {SH_SUSTAIN, 60}, {SH_RELEASE, 12},
                    QUIET, END}},
    {"saw bass", {{SH_MIX_SAW, 127}, {SH_CUTOFF, 50}, {SH_RES, 30}, {SH_ENV_MOD, 50}, {SH_DECAY, 55},
                  {SH_SUSTAIN, 50}, {SH_RELEASE, 12}, QUIET, END}},
    {"detroit bass", {{SH_MIX_SAW, 127}, {SH_MIX_PULSE, 60}, {SH_CUTOFF, 34}, {SH_RES, 96}, {SH_ENV_MOD, 100},
                      {SH_DECAY, 40}, {SH_SUSTAIN, 0}, {SH_RELEASE, 12}, {SH_PORTA_ON, 1}, {SH_PORTA, 24},
                      {SH_DLY_SEND, 40}, {SH_DLY_DIV, 1}, QUIET, END}},
    {"round bass", {{SH_MIX_SAW, 0}, {SH_MIX_PULSE, 127}, {SH_MIX_SUB, 127}, {SH_CUTOFF, 44}, {SH_RES, 0},
                    {SH_ENV_MOD, 30}, {SH_DECAY, 70}, {SH_SUSTAIN, 90}, {SH_RELEASE, 14}, {SH_LPF, 90}, QUIET, END}},
    {"gritty bass", {{SH_MIX_SAW, 127}, {SH_MIX_SUB, 80}, {SH_CUTOFF, 56}, {SH_RES, 50}, {SH_ENV_MOD, 40},
                     {SH_DECAY, 60}, {SH_SUSTAIN, 80}, {SH_RELEASE, 12}, {SH_DIST, 90}, {SH_HPF, 20}, QUIET, END}},
    /* ---- leads ---- */
    {"sine lead", {QUIET, {SH_MIX_SAW, 0}, {SH_RES, 127}, {SH_CUTOFF, 70}, {SH_KYB, 127}, {SH_ENV_MOD, 0},
                   {SH_ATTACK, 14}, {SH_RELEASE, 30}, {SH_RANGE, 1}, {SH_VCO_MOD, 22}, {SH_LFO_RATE, 72},
                   {SH_PORTA_ON, 1}, {SH_PORTA, 30}, {SH_VERB, 56}, {SH_DLY_SEND, 40}, END}},
    {"pwm lead", {{SH_MIX_SAW, 60}, {SH_MIX_PULSE, 127}, {SH_PW, 96}, {SH_PWM_MODE, 0}, {SH_LFO_RATE, 58},
                  {SH_RANGE, 1}, {SH_CUTOFF, 92}, {SH_RES, 40}, {SH_ENV_MOD, 30}, {SH_VCO_MOD, 18},
                  {SH_PORTA_ON, 1}, {SH_PORTA, 26}, {SH_RELEASE, 24}, {SH_DLY_SEND, 52}, {SH_DLY_FDBK, 50},
                  QUIET, END}},
    {"square lead", {{SH_MIX_SAW, 0}, {SH_MIX_PULSE, 127}, {SH_PW, 0}, {SH_PWM_MODE, 1}, {SH_RANGE, 1},
                     {SH_CUTOFF, 100}, {SH_RES, 20}, {SH_ENV_MOD, 20}, {SH_SUSTAIN, 120}, {SH_RELEASE, 20},
                     {SH_PORTA_ON, 1}, {SH_PORTA, 22}, {SH_VCO_MOD, 10}, {SH_LFO_RATE, 80}, {SH_DLY_SEND, 40}, QUIET, END}},
    {"chip lead", {{SH_MIX_SAW, 0}, {SH_MIX_PULSE, 127}, {SH_PW, 110}, {SH_PWM_MODE, 1}, {SH_RANGE, 2},
                   {SH_CUTOFF, 127}, {SH_RES, 0}, {SH_ENV_MOD, 0}, {SH_DECAY, 40}, {SH_SUSTAIN, 80}, {SH_RELEASE, 10},
                   {SH_DLY_SEND, 50}, {SH_DLY_DIV, 0}, {SH_LPF, 110}, QUIET, END}},
    {"brass lead", {{SH_MIX_SAW, 127}, {SH_RANGE, 1}, {SH_ATTACK, 30}, {SH_CUTOFF, 50}, {SH_RES, 22},
                    {SH_ENV_MOD, 62}, {SH_DECAY, 62}, {SH_SUSTAIN, 90}, {SH_RELEASE, 28}, {SH_VCO_MOD, 12},
                    {SH_LFO_RATE, 76}, {SH_VERB, 36}, QUIET, END}},
    {"glide lead", {{SH_MIX_SAW, 127}, {SH_MIX_SUB, 60}, {SH_RANGE, 1}, {SH_CUTOFF, 70}, {SH_RES, 50},
                    {SH_ENV_MOD, 40}, {SH_SUSTAIN, 110}, {SH_RELEASE, 22}, {SH_PORTA_ON, 1}, {SH_PORTA, 52},
                    {SH_DLY_SEND, 44}, QUIET, END}},
    {"screamer", {{SH_MIX_SAW, 127}, {SH_RANGE, 1}, {SH_CUTOFF, 80}, {SH_RES, 112}, {SH_ENV_MOD, 50},
                  {SH_DECAY, 70}, {SH_SUSTAIN, 90}, {SH_RELEASE, 20}, {SH_DIST, 76}, {SH_LPF, 104},
                  {SH_VERB, 40}, QUIET, END}},
    {"soft lead", {{SH_MIX_SAW, 40}, {SH_MIX_PULSE, 127}, {SH_RANGE, 1}, {SH_CUTOFF, 64}, {SH_RES, 14},
                   {SH_ENV_MOD, 20}, {SH_ATTACK, 20}, {SH_SUSTAIN, 120}, {SH_RELEASE, 26}, {SH_VCO_MOD, 12},
                   {SH_LFO_RATE, 72}, {SH_VERB, 50}, QUIET, END}},
    {"acid lead", {{SH_MIX_SAW, 127}, {SH_RANGE, 1}, {SH_CUTOFF, 44}, {SH_RES, 110}, {SH_ENV_MOD, 90},
                   {SH_DECAY, 44}, {SH_SUSTAIN, 20}, {SH_RELEASE, 14}, {SH_PORTA_ON, 1}, {SH_PORTA, 30},
                   {SH_DLY_SEND, 50}, {SH_DLY_DIV, 2}, {SH_DIST, 20}, QUIET, END}},
    {"whistle", {{SH_MIX_SAW, 0}, {SH_RES, 127}, {SH_CUTOFF, 84}, {SH_KYB, 127}, {SH_ENV_MOD, 0}, {SH_RANGE, 2},
                 {SH_ATTACK, 18}, {SH_RELEASE, 26}, {SH_VCO_MOD, 26}, {SH_LFO_RATE, 78}, {SH_VERB, 70}, QUIET, END}},
    {"fuzz lead", {{SH_MIX_SAW, 0}, {SH_MIX_PULSE, 127}, {SH_RANGE, 1}, {SH_CUTOFF, 90}, {SH_RES, 30},
                   {SH_SUSTAIN, 120}, {SH_RELEASE, 18}, {SH_DIST, 110}, {SH_LPF, 100}, {SH_PORTA_ON, 1},
                   {SH_PORTA, 18}, QUIET, END}},
    {"pluck lead", {{SH_MIX_SAW, 100}, {SH_MIX_PULSE, 80}, {SH_RANGE, 1}, {SH_CUTOFF, 60}, {SH_RES, 40},
                    {SH_ENV_MOD, 70}, {SH_DECAY, 50}, {SH_SUSTAIN, 0}, {SH_RELEASE, 30}, {SH_DLY_SEND, 70},
                    {SH_DLY_FDBK, 50}, QUIET, END}},
    {"theremin", {{SH_MIX_SAW, 0}, {SH_RES, 127}, {SH_CUTOFF, 76}, {SH_KYB, 127}, {SH_ENV_MOD, 0}, {SH_RANGE, 1},
                  {SH_ATTACK, 30}, {SH_RELEASE, 40}, {SH_PORTA_ON, 1}, {SH_PORTA, 80}, {SH_VCO_MOD, 30},
                  {SH_LFO_RATE, 70}, {SH_VERB, 80}, QUIET, END}},
    {"noise lead", {{SH_MIX_SAW, 127}, {SH_MIX_NOISE, 40}, {SH_RANGE, 1}, {SH_CUTOFF, 66}, {SH_RES, 70},
                    {SH_ENV_MOD, 40}, {SH_SUSTAIN, 110}, {SH_RELEASE, 20}, {SH_DLY_SEND, 40}, END}},
    /* ---- pads (POLY) ---- */
    {"warm pad", {{SH_POLY, 1}, {SH_MIX_SAW, 100}, {SH_MIX_PULSE, 80}, {SH_PW, 80}, {SH_PWM_MODE, 0},
                  {SH_LFO_RATE, 38}, {SH_RANGE, 1}, {SH_CUTOFF, 62}, {SH_RES, 22}, {SH_ENV_MOD, 18}, {SH_VCF_MOD, 30},
                  {SH_ATTACK, 82}, {SH_DECAY, 80}, {SH_SUSTAIN, 110}, {SH_RELEASE, 86}, {SH_VERB, 96}, QUIET, END}},
    {"glass pad", {{SH_POLY, 1}, {SH_MIX_SAW, 0}, {SH_MIX_PULSE, 127}, {SH_PW, 92}, {SH_PWM_MODE, 0},
                   {SH_LFO_RATE, 46}, {SH_RANGE, 2}, {SH_CUTOFF, 88}, {SH_RES, 50}, {SH_ATTACK, 70},
                   {SH_SUSTAIN, 100}, {SH_RELEASE, 92}, {SH_VERB, 112}, {SH_DLY_SEND, 56}, {SH_DLY_DIV, 3},
                   {SH_DLY_FDBK, 50}, QUIET, END}},
    {"strings", {{SH_POLY, 1}, {SH_MIX_SAW, 127}, {SH_RANGE, 1}, {SH_CUTOFF, 76}, {SH_RES, 10}, {SH_ENV_MOD, 10},
                 {SH_VCO_MOD, 16}, {SH_LFO_RATE, 74}, {SH_ATTACK, 64}, {SH_SUSTAIN, 120}, {SH_RELEASE, 80},
                 {SH_HPF, 26}, {SH_VERB, 84}, QUIET, END}},
    {"dark pad", {{SH_POLY, 1}, {SH_MIX_SAW, 127}, {SH_MIX_SUB, 50}, {SH_CUTOFF, 40}, {SH_RES, 30},
                  {SH_LFO_RATE, 20}, {SH_VCF_MOD, 40}, {SH_ATTACK, 90}, {SH_SUSTAIN, 127}, {SH_RELEASE, 95},
                  {SH_VERB, 110}, QUIET, END}},
    {"swell pad", {{SH_POLY, 1}, {SH_MIX_SAW, 40}, {SH_MIX_PULSE, 127}, {SH_PW, 70}, {SH_PWM_MODE, 0},
                   {SH_LFO_RATE, 30}, {SH_RANGE, 1}, {SH_CUTOFF, 30}, {SH_RES, 34}, {SH_ENV_MOD, 70},
                   {SH_ATTACK, 104}, {SH_DECAY, 100}, {SH_SUSTAIN, 127}, {SH_RELEASE, 100}, {SH_VERB, 100}, QUIET, END}},
    {"air pad", {{SH_POLY, 1}, {SH_MIX_SAW, 90}, {SH_MIX_NOISE, 40}, {SH_RANGE, 1}, {SH_CUTOFF, 70}, {SH_RES, 40},
                 {SH_HPF, 44}, {SH_ATTACK, 88}, {SH_SUSTAIN, 110}, {SH_RELEASE, 96}, {SH_VERB, 120},
                 {SH_DLY_SEND, 40}, {SH_DLY_DIV, 3}, END}},
    {"choir pad", {{SH_POLY, 1}, {SH_MIX_SAW, 0}, {SH_MIX_PULSE, 127}, {SH_PW, 80}, {SH_PWM_MODE, 0},
                   {SH_LFO_RATE, 44}, {SH_MIX_NOISE, 20}, {SH_RANGE, 1}, {SH_CUTOFF, 60}, {SH_RES, 30},
                   {SH_ATTACK, 80}, {SH_SUSTAIN, 120}, {SH_RELEASE, 90}, {SH_VCO_MOD, 8}, {SH_VERB, 110}, END}},
    {"sweep pad", {{SH_POLY, 1}, {SH_MIX_SAW, 127}, {SH_RANGE, 1}, {SH_CUTOFF, 30}, {SH_RES, 50},
                   {SH_LFO_RATE, 15}, {SH_VCF_MOD, 70}, {SH_ATTACK, 70}, {SH_SUSTAIN, 127}, {SH_RELEASE, 90},
                   {SH_VERB, 100}, QUIET, END}},
    {"lofi pad", {{SH_POLY, 1}, {SH_MIX_SAW, 127}, {SH_RANGE, 1}, {SH_CUTOFF, 50}, {SH_RES, 20}, {SH_LPF, 60},
                  {SH_DIST, 20}, {SH_ATTACK, 70}, {SH_SUSTAIN, 120}, {SH_RELEASE, 86}, {SH_VCO_MOD, 10},
                  {SH_LFO_RATE, 50}, {SH_VERB, 90}, QUIET, END}},
    {"space pad", {{SH_POLY, 1}, {SH_MIX_SAW, 0}, {SH_MIX_PULSE, 127}, {SH_PW, 100}, {SH_PWM_MODE, 0},
                   {SH_LFO_RATE, 36}, {SH_RANGE, 2}, {SH_CUTOFF, 80}, {SH_RES, 30}, {SH_ATTACK, 100},
                   {SH_SUSTAIN, 120}, {SH_RELEASE, 110}, {SH_VERB, 127}, {SH_DLY_SEND, 70}, {SH_DLY_DIV, 3},
                   {SH_DLY_FDBK, 70}, QUIET, END}},
    {"warm strings", {{SH_POLY, 1}, {SH_MIX_SAW, 127}, {SH_MIX_PULSE, 60}, {SH_PW, 60}, {SH_PWM_MODE, 0},
                      {SH_LFO_RATE, 60}, {SH_RANGE, 1}, {SH_CUTOFF, 70}, {SH_RES, 10}, {SH_ATTACK, 70},
                      {SH_SUSTAIN, 120}, {SH_RELEASE, 84}, {SH_VCO_MOD, 14}, {SH_VERB, 80}, QUIET, END}},
    {"drone pad", {{SH_POLY, 1}, {SH_MIX_SAW, 127}, {SH_MIX_SUB, 100}, {SH_SUB_TYPE, 1}, {SH_CUTOFF, 44},
                   {SH_RES, 60}, {SH_LFO_RATE, 12}, {SH_VCF_MOD, 50}, {SH_ATTACK, 110}, {SH_SUSTAIN, 127},
                   {SH_RELEASE, 110}, {SH_VERB, 110}, QUIET, END}},
    /* ---- keys (POLY) ---- */
    {"poly pluck", {{SH_POLY, 1}, {SH_MIX_SAW, 127}, {SH_RANGE, 1}, {SH_CUTOFF, 50}, {SH_RES, 36}, {SH_ENV_MOD, 74},
                    {SH_DECAY, 50}, {SH_SUSTAIN, 0}, {SH_RELEASE, 50}, {SH_DLY_SEND, 60}, {SH_DLY_FDBK, 44},
                    {SH_VERB, 64}, QUIET, END}},
    {"organ", {{SH_POLY, 1}, {SH_MIX_SAW, 0}, {SH_MIX_PULSE, 127}, {SH_PW, 0}, {SH_PWM_MODE, 1}, {SH_MIX_SUB, 80},
               {SH_RANGE, 1}, {SH_CUTOFF, 100}, {SH_RES, 0}, {SH_ENV_MOD, 0}, {SH_SUSTAIN, 127}, {SH_RELEASE, 8},
               {SH_VCO_MOD, 8}, {SH_LFO_RATE, 82}, {SH_VERB, 50}, QUIET, END}},
    {"e-piano", {{SH_POLY, 1}, {SH_MIX_SAW, 30}, {SH_MIX_PULSE, 127}, {SH_PW, 70}, {SH_PWM_MODE, 1}, {SH_RANGE, 1},
                 {SH_CUTOFF, 56}, {SH_RES, 14}, {SH_ENV_MOD, 40}, {SH_DECAY, 74}, {SH_SUSTAIN, 30},
                 {SH_RELEASE, 52}, {SH_VCO_MOD, 6}, {SH_LFO_RATE, 66}, {SH_VERB, 54}, QUIET, END}},
    {"clav", {{SH_POLY, 1}, {SH_MIX_SAW, 0}, {SH_MIX_PULSE, 127}, {SH_PW, 110}, {SH_PWM_MODE, 1}, {SH_RANGE, 1},
              {SH_CUTOFF, 60}, {SH_RES, 50}, {SH_ENV_MOD, 60}, {SH_DECAY, 34}, {SH_SUSTAIN, 20}, {SH_RELEASE, 12},
              {SH_HPF, 40}, QUIET, END}},
    {"bell", {{SH_POLY, 1}, {SH_MIX_SAW, 20}, {SH_RES, 120}, {SH_CUTOFF, 75}, {SH_KYB, 127}, {SH_ENV_MOD, 50},
              {SH_RANGE, 1}, {SH_DECAY, 70}, {SH_SUSTAIN, 0}, {SH_RELEASE, 66}, {SH_VERB, 80}, {SH_DLY_SEND, 40},
              QUIET, END}},
    {"soft keys", {{SH_POLY, 1}, {SH_MIX_SAW, 0}, {SH_MIX_PULSE, 127}, {SH_PW, 50}, {SH_PWM_MODE, 1}, {SH_RANGE, 1},
                   {SH_CUTOFF, 54}, {SH_RES, 10}, {SH_ENV_MOD, 30}, {SH_DECAY, 80}, {SH_SUSTAIN, 40},
                   {SH_RELEASE, 60}, {SH_VERB, 60}, QUIET, END}},
    {"harpsichord", {{SH_POLY, 1}, {SH_MIX_SAW, 0}, {SH_MIX_PULSE, 127}, {SH_PW, 115}, {SH_PWM_MODE, 1},
                     {SH_RANGE, 2}, {SH_CUTOFF, 90}, {SH_RES, 10}, {SH_ENV_MOD, 20}, {SH_DECAY, 50}, {SH_SUSTAIN, 0},
                     {SH_RELEASE, 30}, {SH_VERB, 40}, QUIET, END}},
    {"mallet", {{SH_POLY, 1}, {SH_MIX_SAW, 40}, {SH_RES, 110}, {SH_CUTOFF, 64}, {SH_KYB, 127}, {SH_ENV_MOD, 60},
                {SH_RANGE, 1}, {SH_DECAY, 50}, {SH_SUSTAIN, 0}, {SH_RELEASE, 40}, {SH_VERB, 70}, QUIET, END}},
    {"toy piano", {{SH_POLY, 1}, {SH_MIX_SAW, 0}, {SH_MIX_PULSE, 127}, {SH_PW, 100}, {SH_PWM_MODE, 1},
                   {SH_RANGE, 2}, {SH_CUTOFF, 100}, {SH_DECAY, 40}, {SH_SUSTAIN, 0}, {SH_RELEASE, 30},
                   {SH_VERB, 60}, QUIET, END}},
    {"chord stab", {{SH_POLY, 1}, {SH_MIX_SAW, 127}, {SH_RANGE, 1}, {SH_CUTOFF, 56}, {SH_RES, 40}, {SH_ENV_MOD, 60},
                    {SH_DECAY, 40}, {SH_SUSTAIN, 0}, {SH_RELEASE, 20}, {SH_VERB, 50}, {SH_DLY_SEND, 30}, QUIET, END}},
    /* ---- effects ---- */
    {"siren", {{SH_MIX_SAW, 0}, {SH_MIX_PULSE, 127}, {SH_PW, 0}, {SH_PWM_MODE, 1}, {SH_VCO_MOD, 90}, {SH_LFO_WAVE, 1},
               {SH_LFO_RATE, 40}, {SH_RANGE, 2}, {SH_CUTOFF, 90}, {SH_SUSTAIN, 127}, {SH_RELEASE, 30},
               {SH_DLY_SEND, 80}, {SH_DLY_DIV, 2}, {SH_DLY_FDBK, 60}, {SH_VERB, 60}, QUIET, END}},
    {"dub stab", {{SH_MIX_SAW, 60}, {SH_MIX_PULSE, 127}, {SH_PW, 40}, {SH_PWM_MODE, 1}, {SH_RANGE, 1},
                  {SH_CUTOFF, 64}, {SH_RES, 40}, {SH_ENV_MOD, 50}, {SH_DECAY, 40}, {SH_SUSTAIN, 0}, {SH_RELEASE, 20},
                  {SH_DLY_SEND, 110}, {SH_DLY_DIV, 2}, {SH_DLY_FDBK, 80}, {SH_VERB, 70}, {SH_HPF, 30}, QUIET, END}},
    {"sweep fx", {{SH_MIX_SAW, 0}, {SH_MIX_NOISE, 127}, {SH_RES, 100}, {SH_CUTOFF, 50}, {SH_LFO_WAVE, 1},
                  {SH_LFO_RATE, 20}, {SH_VCF_MOD, 127}, {SH_SUSTAIN, 127}, {SH_RELEASE, 40}, {SH_VERB, 70}, END}},
    {"alarm", {{SH_MIX_SAW, 0}, {SH_MIX_PULSE, 127}, {SH_PW, 0}, {SH_PWM_MODE, 1}, {SH_VCO_MOD, 50}, {SH_LFO_WAVE, 2},
               {SH_LFO_RATE, 70}, {SH_RANGE, 2}, {SH_CUTOFF, 100}, {SH_SUSTAIN, 127}, {SH_RELEASE, 20},
               {SH_DLY_SEND, 40}, QUIET, END}},
};
#undef END
#undef QUIET
/* Each sound's volume, matched by tests/sh101_loudness.c (generated). */
#include "sh101_factory_volume.inc"
SH_CTL unsigned sh101_factory_count(void) { return sizeof factory / sizeof factory[0]; }
SH_CTL const char *sh101_factory_name(unsigned i) { return i < sh101_factory_count() ? factory[i].name : ""; }
SH_CTL const char *sh101_factory_type(unsigned i)
{
    unsigned t = 0;
    for (unsigned k = 0; k < sizeof factory_type_start; ++k) if (i >= factory_type_start[k]) t = k;
    return factory_types[t];
}
SH_CTL void sh101_factory_load(unsigned i)
{
    if (i >= sh101_factory_count()) return;
    sh101_init_patch();
    for (unsigned k = 0; k < 24 && factory[i].set[k][0] != 255; ++k)
        sh101_param_set(factory[i].set[k][0], factory[i].set[k][1]);
    if (i < sizeof factory_volume) sh101_param_set(SH_VOLUME, factory_volume[i]);
}
SH_CTL int sh101_state_load_patch(const uint8_t in[SH101_STATE_BYTES])
{
    for (unsigned i = 0; i < SH_PARAMS; ++i) if (in[i] > param_info[i].max) return -1;
    memcpy(patch, in, SH_PARAMS);
    return 0;
}

SH_CTL void sh101_init_patch(void)
{
    for (unsigned i = 0; i < SH_PARAMS; ++i) patch[i] = param_info[i].def;
}
SH_CTL static uint32_t lcg(uint32_t *s) { *s = *s * 1664525u + 1013904223u; return *s >> 8; }
SH_CTL static float rnd(uint32_t *s) { return (float)lcg(s) * (1.0f / 16777216.0f); }
SH_CTL static unsigned pick(uint32_t *s, const uint8_t *items, unsigned n) { return items[(unsigned)(rnd(s) * (float)n) % n]; }
SH_CTL static uint8_t u7(float x) { return (uint8_t)(sh_clamp(x, 0.0f, 1.0f) * 127.0f + 0.5f); }
SH_CTL void sh101_random_patch(uint32_t seed)
{
    /* randomPatch() in SH101.ts: every sound-shaping control moves; volume
     * and the effects (the player's mix) stay. */
    uint32_t s = seed * 2654435761u + 12345u;
    static const uint8_t porta_mode[] = {0, 1, 2}, transpose[] = {0, 1, 1, 2}, wave[] = {0, 1, 2, 3, 4};
    static const uint8_t range[] = {0, 0, 1, 1, 2, 3}, three[] = {0, 1, 2}, vca[] = {0, 0, 1};
    patch[SH_PORTA] = rnd(&s) < 0.7f ? 0 : u7(rnd(&s) * 0.5f);
    patch[SH_PORTA_ON] = pick(&s, porta_mode, 3) != 1;
    patch[SH_TRANSPOSE] = (uint8_t)pick(&s, transpose, 4);
    patch[SH_TUNE] = 64;
    patch[SH_LFO_RATE] = u7(rnd(&s));
    patch[SH_LFO_WAVE] = (uint8_t)pick(&s, wave, 5);
    patch[SH_LFO_SYNC] = rnd(&s) < 0.25f;
    patch[SH_LFO_TRIG] = rnd(&s) < 0.25f;
    patch[SH_LFO_INV] = rnd(&s) < 0.25f;
    patch[SH_LFO_QUANT] = rnd(&s) < 0.3f;
    patch[SH_LFO_DIV] = (uint8_t)(lcg(&s) % 8U);
    patch[SH_VCO_MOD] = rnd(&s) < 0.5f ? 0 : u7(rnd(&s) * 0.6f);
    patch[SH_RANGE] = (uint8_t)pick(&s, range, 6);
    patch[SH_PW] = u7(0.2f + rnd(&s) * 0.6f);
    patch[SH_PWM_MODE] = (uint8_t)pick(&s, three, 3);
    patch[SH_MIX_PULSE] = u7(rnd(&s));
    patch[SH_MIX_SAW] = u7(rnd(&s));
    patch[SH_MIX_SUB] = u7(rnd(&s) * 0.8f);
    patch[SH_MIX_NOISE] = rnd(&s) < 0.6f ? 0 : u7(rnd(&s) * 0.4f);
    patch[SH_SUB_TYPE] = (uint8_t)pick(&s, three, 3);
    patch[SH_CUTOFF] = u7(0.3f + rnd(&s) * 0.7f);
    patch[SH_RES] = u7(rnd(&s) * 0.85f);
    patch[SH_ENV_MOD] = u7(rnd(&s) * 0.8f);
    patch[SH_VCF_MOD] = rnd(&s) < 0.5f ? 0 : u7(rnd(&s) * 0.6f);
    patch[SH_KYB] = u7(0.3f + rnd(&s) * 0.7f);
    patch[SH_VCA_MODE] = (uint8_t)pick(&s, vca, 3);
    patch[SH_ENV_TRIG] = (uint8_t)pick(&s, three, 3);
    patch[SH_ATTACK] = rnd(&s) < 0.6f ? u7(rnd(&s) * 0.15f) : u7(rnd(&s) * 0.6f);
    patch[SH_DECAY] = u7(0.2f + rnd(&s) * 0.7f);
    patch[SH_SUSTAIN] = u7(rnd(&s));
    patch[SH_RELEASE] = u7(rnd(&s) * 0.6f);
}

/* ---- Readouts ------------------------------------------------------------------ */
SH_CTL static char *put_uint(char *p, unsigned value)
{
    char tmp[10]; unsigned n = 0;
    do { tmp[n++] = (char)('0' + value % 10U); value /= 10U; } while (value && n < 10);
    while (n) *p++ = tmp[--n];
    return p;
}
SH_CTL static char *put_str(char *p, const char *s) { while (*s) *p++ = *s++; return p; }
/* value with one decimal when under 10 (2.5 / 12), unit appended */
SH_CTL static char *put_num(char *p, float value)
{
    if (value < 9.95f) {
        unsigned tenths = (unsigned)(value * 10.0f + 0.5f);
        p = put_uint(p, tenths / 10U); *p++ = '.'; *p++ = (char)('0' + tenths % 10U);
        return p;
    }
    return put_uint(p, (unsigned)(value + 0.5f));
}
SH_CTL static char *put_hz(char *p, float hz)
{
    if (hz >= 1000.0f) { p = put_num(p, hz * 0.001f); return put_str(p, "k"); }
    p = put_num(p, hz); return put_str(p, " hz");
}
SH_CTL static char *put_time(char *p, float seconds)
{
    if (seconds >= 1.0f) { p = put_num(p, seconds); return put_str(p, " s"); }
    p = put_uint(p, (unsigned)(seconds * 1000.0f + 0.5f)); return put_str(p, " ms");
}
SH_CTL void sh101_param_text(unsigned param, char out[16])
{
    char *p = out;
    if (param >= SH_PARAMS) { *p = 0; return; }
    const struct sh_param_info *info = &param_info[param];
    float u = unit(param);
    if (info->options) p = put_str(p, info->options[patch[param]]);
    else if (param == SH_LFO_RATE) p = put_hz(p, 0.15f * sh_pow(200.0f, u));
    else if (param == SH_CUTOFF) p = put_hz(p, 30.0f * sh_pow(500.0f, u));
    else if (param == SH_LPF) p = put_hz(p, 160.0f * sh_pow(125.0f, u));
    else if (param == SH_HPF) p = put_hz(p, 20.0f * sh_pow(300.0f, u));
    else if (param == SH_ATTACK) p = put_time(p, sh_max(0.0015f, u * u * u * 3.0f));
    else if (param == SH_DECAY || param == SH_RELEASE) p = put_time(p, sh_max(0.002f, u * u * u * 6.0f));
    else if (param == SH_PORTA) p = put_time(p, u * u * 0.6f);
    else if (param == SH_TUNE) {
        int cents = ((int)patch[param] - 64) * 100 / 63;
        if (cents < 0) { *p++ = '-'; cents = -cents; } else if (cents) *p++ = '+';
        p = put_uint(p, (unsigned)cents); p = put_str(p, " ct");
    } else { p = put_uint(p, (patch[param] * 100U + 63U) / 127U); }
    *p = 0;
}

/* ---- Sequencer settings and pattern ------------------------------------------- */
SH_CTL unsigned sh101_seq_setting(unsigned s) { return s < SEQ_SETTINGS ? seq_settings[s] : 0; }
SH_CTL unsigned sh101_seq_length(void) { return seq_settings[SEQ_BARS] * SH_STEPS_PER_BAR; }
SH_CTL static void clamp_lengths(void)
{
    unsigned n = sh101_seq_length();
    for (unsigned i = 0; i < n; ++i)
        if (steps[i].len > n - i) steps[i].len = (uint8_t)(n - i);
}
SH_CTL void sh101_seq_setting_edit(unsigned s, int delta)
{
    if (s >= SEQ_SETTINGS) return;
    int value = (int)seq_settings[s] + delta;
    seq_settings[s] = (uint8_t)(value < seq_min[s] ? seq_min[s] : value > seq_max[s] ? seq_max[s] : value);
    if (s == SEQ_BARS) clamp_lengths();
}
SH_CTL void sh101_seq_setting_text(unsigned s, char out[16])
{
    char *p = out;
    if (s == SEQ_RATE) p = put_str(p, seq_settings[s] ? "/2" : "1");
    else if (s == SEQ_SWING) p = put_uint(p, (seq_settings[s] * 100U + 63U) / 127U);
    else if (s < SEQ_SETTINGS) p = put_uint(p, seq_settings[s]);
    *p = 0;
}
SH_CTL struct sh_step sh101_step(unsigned i)
{
    struct sh_step none = {SH_DEFAULT_NOTE, 0, {SH_NO_NOTE, SH_NO_NOTE}};
    return i < SH_MAX_STEPS ? steps[i] : none;
}
/* The nearest earlier note still holding at this step (notes may overlap:
 * a long note held into the next one is legato, so it glides). */
SH_CTL unsigned sh101_step_cover(unsigned index)
{
    for (unsigned i = index < SH_MAX_STEPS ? index : SH_MAX_STEPS; i-- > 0;)
        if (steps[i].len && i + steps[i].len > index) return i;
    return 255U;
}
SH_CTL void sh101_step_write(unsigned index, unsigned note, unsigned len)
{
    unsigned n = sh101_seq_length();
    if (index >= n) return;
    if (len < 1) len = 1;
    if (len > SH_MAX_LEN) len = SH_MAX_LEN;
    if (len > n - index) len = n - index;
    steps[index].chord[0] = steps[index].chord[1] = SH_NO_NOTE;
    steps[index].note = (uint8_t)(note > 127 ? 127 : note);
    steps[index].len = (uint8_t)len;
}
/* POLY chord steps: keys pressed together land on one step (the app's
 * heldChord: the lowest is `note`, at most three in all). */
SH_CTL void sh101_step_add_note(unsigned index, unsigned note)
{
    if (index >= SH_MAX_STEPS || !steps[index].len || note > 127) return;
    struct sh_step *st = &steps[index];
    if (st->note == note || st->chord[0] == note || st->chord[1] == note) return;
    uint8_t all[3] = {st->note, st->chord[0], st->chord[1]};
    unsigned n = 1 + (all[1] != SH_NO_NOTE) + (all[2] != SH_NO_NOTE);
    if (n >= 3) all[2] = (uint8_t)note; else all[n++] = (uint8_t)note;
    if (n > 3) n = 3;
    for (unsigned i = 0; i < n; ++i)          /* lowest first */
        for (unsigned j = i + 1; j < n; ++j)
            if (all[j] < all[i]) { uint8_t t = all[i]; all[i] = all[j]; all[j] = t; }
    st->chord[0] = n > 1 ? all[1] : SH_NO_NOTE;
    st->chord[1] = n > 2 ? all[2] : SH_NO_NOTE;
    st->note = all[0];
}
SH_CTL void sh101_step_transpose(unsigned index, int semitones)
{
    if (index >= SH_MAX_STEPS) return;
    struct sh_step *st = &steps[index];
    int lo = st->note, hi = st->note;
    for (unsigned c = 0; c < SH_CHORD_EXTRA; ++c)
        if (st->chord[c] != SH_NO_NOTE) { if (st->chord[c] < lo) lo = st->chord[c]; if (st->chord[c] > hi) hi = st->chord[c]; }
    if (lo + semitones < 0) semitones = -lo;
    if (hi + semitones > 127) semitones = 127 - hi;
    st->note = (uint8_t)(st->note + semitones);
    for (unsigned c = 0; c < SH_CHORD_EXTRA; ++c)
        if (st->chord[c] != SH_NO_NOTE) st->chord[c] = (uint8_t)(st->chord[c] + semitones);
}
SH_CTL void sh101_step_clear(unsigned index)
{
    if (index < SH_MAX_STEPS) steps[index].len = 0;
}
SH_CTL void sh101_step_length(unsigned index, unsigned len)
{
    unsigned n = sh101_seq_length();
    if (index >= n || !steps[index].len) return;
    if (len < 1) len = 1;
    if (len > SH_MAX_LEN) len = SH_MAX_LEN;
    if (len > n - index) len = n - index;
    steps[index].len = (uint8_t)len;          /* the chord stays */
}
SH_CTL void sh101_pattern_clear(void)
{
    for (unsigned i = 0; i < SH_MAX_STEPS; ++i) {
        steps[i].note = SH_DEFAULT_NOTE; steps[i].len = 0;
        steps[i].chord[0] = steps[i].chord[1] = SH_NO_NOTE;
    }
}
SH_CTL void sh101_pattern_shift(int delta)
{
    /* The app's shift < / >: rotate the active steps, wrapping. */
    unsigned n = sh101_seq_length();
    struct sh_step copy[SH_MAX_STEPS];
    memcpy(copy, steps, sizeof copy);
    for (unsigned i = 0; i < n; ++i) {
        unsigned to = (unsigned)(((int)i + delta) % (int)n + (int)n) % n;
        steps[to] = copy[i];
    }
    clamp_lengths();
}
SH_CTL void sh101_pattern_transpose(int semitones)
{
    for (unsigned i = 0; i < SH_MAX_STEPS; ++i) sh101_step_transpose(i, semitones);
}

/* ---- Transport and keys ------------------------------------------------------- */
SH_CTL void sh101_play(unsigned on)
{
    if (on && !play_on) ++play_serial;
    play_on = on != 0;
}
SH_CTL unsigned sh101_playing(void) { return play_on; }
SH_CTL unsigned sh101_play_step(void) { return telemetry_step; }
SH_CTL unsigned sh101_gate(void) { return telemetry_gate; }
SH_CTL const int16_t *sh101_scope(void) { return scope_fill >= SH_SCOPE_SAMPLES ? scope_buffer : NULL; }
SH_CTL void sh101_scope_arm(void) { scope_fill = 0; }
SH_CTL void sh101_key(unsigned note, unsigned down)
{
    uint32_t w = key_write, next = (w + 1U) % KEY_RING;
    if (next == key_read) return; /* full: drop (never at panel rates) */
    key_ring[w] = (uint8_t)((note & 0x7fU) | (down ? 0x80U : 0U));
    key_write = next;
}
SH_CTL void sh101_all_off(void) { ++allnotes_serial; }
SH_CTL void sh101_midi(const uint8_t *m, unsigned n)
{
    if (n < 3) return;
    unsigned status = m[0] & 0xf0U, down;
    if (status == 0x90U) down = m[2] != 0;
    else if (status == 0x80U) down = 0;
    else return;
    uint32_t w = midi_write, next = (w + 1U) % KEY_RING;
    if (next == midi_read) return;
    midi_ring[w] = (uint8_t)((m[1] & 0x7fU) | (down ? 0x80U : 0U));
    midi_write = next;
}

/* ---- Publish ------------------------------------------------------------------- */
SH_CTL void sh101_commit(void)
{
    struct sh_audio_params *a = &published[published_index ^ 1U];
    const struct sh_audio_params *old = &published[published_index];
    memset(a, 0, sizeof *a);
    /* physicalPatch() */
    float vol = unit(SH_VOLUME);
    a->volume = vol * sh_pow(vol > 0 ? vol : 1e-9f, 0.5f) * 0.9f;
    float porta = unit(SH_PORTA), porta_time = porta * porta * 0.6f;
    a->porta_c = porta_time > 0.001f ? coef(porta_time) : 1.0f;
    a->glide = patch[SH_PORTA_ON] != 0 && porta_time > 0.001f; /* portaMode 2 = ON */
    static const float range_mul[4] = {0.5f, 1, 2, 4};
    float transpose = ((float)patch[SH_TRANSPOSE] - 1.0f) * 12.0f;
    float cents = ((float)patch[SH_TUNE] - 64.0f) * (100.0f / 63.0f);
    a->pitch_mul = range_mul[patch[SH_RANGE]] * sh_exp2(transpose / 12.0f + cents / 1200.0f);
    a->lfo_inc = 0.15f * sh_pow(200.0f, unit(SH_LFO_RATE)) * INV_SR;
    static const uint8_t wave_code[5] = {4, 0, 1, 2, 3}; /* UI order -> voice codes */
    a->lfo_wave = wave_code[patch[SH_LFO_WAVE]];
    a->lfo_sync = patch[SH_LFO_SYNC];
    a->lfo_trig = patch[SH_LFO_TRIG];
    a->lfo_sign = patch[SH_LFO_INV] ? -1.0f : 1.0f;
    float bpm = (float)seq_settings[SEQ_BPM];
    a->synced = patch[SH_LFO_QUANT];
    float beats = div_beats[patch[SH_LFO_DIV]];
    a->lfo_inv_beats = 1.0f / beats;
    a->lfo_bpm_inc = bpm / (60.0f * beats) * INV_SR;
    float mod = unit(SH_VCO_MOD);
    a->vco_mod_oct = mod * mod * 12.0f / 12.0f;  /* vcoModSt / 12 */
    a->pw = unit(SH_PW);
    a->pwm_mode = patch[SH_PWM_MODE];
    a->mix_pulse = unit(SH_MIX_PULSE);
    a->mix_saw = unit(SH_MIX_SAW);
    a->mix_sub = unit(SH_MIX_SUB);
    a->mix_noise = unit(SH_MIX_NOISE) * 0.8f;
    a->sub_type = patch[SH_SUB_TYPE];
    a->cutoff_log2 = sh_log2(30.0f) + unit(SH_CUTOFF) * sh_log2(500.0f);
    a->res = unit(SH_RES);
    float env_mod = unit(SH_ENV_MOD), vcf_mod = unit(SH_VCF_MOD);
    a->env_mod_oct = env_mod * env_mod * 6.0f;
    a->vcf_lfo_oct = vcf_mod * vcf_mod * 4.0f;
    a->kyb = unit(SH_KYB);
    a->vca_mode = patch[SH_VCA_MODE];
    a->env_trig = patch[SH_ENV_TRIG];
    float at = unit(SH_ATTACK), de = unit(SH_DECAY), re = unit(SH_RELEASE);
    a->a_c = coef(sh_max(0.0015f, at * at * at * 3.0f));
    a->d_c = coef(sh_max(0.002f, de * de * de * 6.0f));
    a->r_c = coef(sh_max(0.002f, re * re * re * 6.0f));
    a->sustain = unit(SH_SUSTAIN);
    /* distortion.ts */
    float d = unit(SH_DIST), drive = 1.0f + d * d * 30.0f;
    float shaped = sh_tanh(3.0f * sh_min(1.0f, 0.35f * drive)) / sh_tanh(3.0f);
    a->dist_drive = drive;
    a->dist_wet = d * (0.35f / shaped) * (1.0f + d * 0.2f);
    a->dist_dry = 1.0f - d;
    a->hpf_hz = 20.0f * sh_pow(300.0f, unit(SH_HPF));
    a->lpf_hz = 160.0f * sh_pow(125.0f, unit(SH_LPF));
    float send = unit(SH_DLY_SEND), verb = unit(SH_VERB);
    a->dly_send = send * sh_pow(send > 0 ? send : 1e-9f, 0.5f) * 0.9f;
    a->dly_fb = unit(SH_DLY_FDBK) * 1.18f;
    float sixteenth = 60.0f / bpm / 4.0f;
    a->dly_time_q = sh_min(1.9f, (float)(patch[SH_DLY_DIV] + 1U) * sixteenth) * DLY_SR;
    if (a->dly_time_q > (float)(DLY_SIZE - 4U)) a->dly_time_q = (float)(DLY_SIZE - 4U);
    a->rev_send = verb * sh_pow(verb > 0 ? verb : 1e-9f, 0.5f) * 0.7f;
    /* transport */
    float sd = sixteenth * (seq_settings[SEQ_RATE] ? 2.0f : 1.0f);
    a->step_samples = sd * SR;
    a->swing_samples = (float)seq_settings[SEQ_SWING] / 127.0f * sd * 0.33f * SR;
    a->beat_inc = bpm / 60.0f * INV_SR;
    a->seq_len = sh101_seq_length();
    a->rate_quarters = seq_settings[SEQ_RATE] ? 2U : 1U;
    a->play = play_on;
    a->poly = patch[SH_POLY];
    a->analog = unit(SH_ANALOG);
    a->play_serial = play_serial;
    a->allnotes_serial = allnotes_serial;
    /* Knob smoothing restarts only when a smoothed value moved. */
    a->edit_serial = old->edit_serial;
    if (a->cutoff_log2 != old->cutoff_log2 || a->res != old->res || a->env_mod_oct != old->env_mod_oct)
        a->edit_serial = ++edit_serial;
    published_index ^= 1U;
}

SH_CTL void sh101_init(void)
{
    build_tables();
    sh101_init_patch();
    for (unsigned i = 0; i < SEQ_SETTINGS; ++i) seq_settings[i] = seq_def[i];
    sh101_pattern_clear();
    play_on = 0;
    play_serial = edit_serial = allnotes_serial = 0;
    key_write = key_read = midi_write = midi_read = 0;
    memset(&v, 0, sizeof v);
    memset(events, 0, sizeof events);
    memset(&dly, 0, sizeof dly);
    memset(&rev, 0, sizeof rev);
    memset(&warble, 0, sizeof warble);
    memset(&outs, 0, sizeof outs);
    outs.gain = 1.0f;
    memset(look_l, 0, sizeof look_l); memset(look_r, 0, sizeof look_r);
    warble.mul = 1.0f; warble.wow_rate = 0.33f; warble.wow_amp = warble.wow_amp_target = 0.7f;
    warble.flut_rate = 5.0f; warble.flut_amp = 0.6f;
    memset(dly_line, 0, sizeof dly_line);
    for (unsigned i = 0; i < REV_LINES; ++i) memset(rev_lines[i], 0, rev_len[i] * sizeof(int16_t));
    for (unsigned i = 0; i < REV_AP; ++i) memset(rev_aps[i], 0, rev_ap_len[i] * sizeof(int16_t));
    for (unsigned i = 0; i < REV_LINES; ++i)
        rev_gain[i] = sh_exp2(-3.0f * 3.32192809f * (float)rev_len[i] / (REV_T60 * SR * 0.5f));
    bq_design(aa_c, 4000.0f, 0.0f, SR, 0);
    bq_design(lp_c, 2800.0f, 0.4f, DLY_SR, 0);
    bq_design(hp_c, 130.0f, 0.4f, DLY_SR, 1);
    memset(hpf_z, 0, sizeof hpf_z); memset(lpf_z, 0, sizeof lpf_z);
    memset(aa_z, 0, sizeof aa_z); memset(lp_z, 0, sizeof lp_z); memset(hp_z, 0, sizeof hp_z);
    memset(published, 0, sizeof published);
    published_index = 0;
    sh101_commit();
    sh101_commit(); /* both halves valid */
    const struct sh_audio_params *a = &published[published_index];
    v.noise = 0x9E3779B9u;
    memset(vo, 0, sizeof vo);
    memset(live_voice, 0xff, sizeof live_voice);
    for (unsigned i = 0; i < SH_POLY_VOICES; ++i) {
        vo[i].cur_note = vo[i].pool_note = 36;
        vo[i].freq = vo[i].target_freq = 65.406391f;
    }
    v.poly_seen = a->poly;
    v.cut_l2 = a->cutoff_log2; v.res_s = a->res; v.envmod_s = a->env_mod_oct;
    v.edit_seen = a->edit_serial; v.play_seen = a->play_serial; v.allnotes_seen = a->allnotes_serial;
    v.since_edit = 1U << 30;
    v.dist_drive = a->dist_drive; v.dist_wet = a->dist_wet; v.dist_dry = a->dist_dry;
    v.hpf_hz = a->hpf_hz; v.lpf_hz = a->lpf_hz;
    v.dly_send = a->dly_send; v.dly_fb = a->dly_fb; v.dly_time = a->dly_time_q; v.rev_send = a->rev_send;
    v.fx_c = coef(0.02f);                                  /* setTargetAtTime 20 ms */
    v.dly_c = 1.0f - sh_exp(-1.0f / (0.08f * DLY_SR));     /* delayTime, 80 ms */
    v.amp_c = coef(0.0025f);                               /* VCA declick */
    v.block_c = 1.0f - sh_exp(-(float)FM1_BLOCK_FRAMES / (0.02f * SR));
    inv_tanh3 = 1.0f / sh_tanh(3.0f);
    inv_tanh16 = 1.0f / sh_tanh(1.6f);
}

/* ---- State storage --------------------------------------------------------------- */
SH_CTL void sh101_state_save(uint8_t out[SH101_STATE_BYTES])
{
    memcpy(out, patch, SH_PARAMS);
    memcpy(out + SH_PARAMS, seq_settings, SEQ_SETTINGS);
    for (unsigned i = 0; i < SH_MAX_STEPS; ++i) {
        uint8_t *o = out + SH_PARAMS + SEQ_SETTINGS + 4 * i;
        o[0] = steps[i].note; o[1] = steps[i].len; o[2] = steps[i].chord[0]; o[3] = steps[i].chord[1];
    }
}
SH_CTL int sh101_state_load(const uint8_t in[SH101_STATE_BYTES])
{
    for (unsigned i = 0; i < SH_PARAMS; ++i) if (in[i] > param_info[i].max) return -1;
    for (unsigned i = 0; i < SEQ_SETTINGS; ++i)
        if (in[SH_PARAMS + i] < seq_min[i] || in[SH_PARAMS + i] > seq_max[i]) return -1;
    memcpy(patch, in, SH_PARAMS);
    memcpy(seq_settings, in + SH_PARAMS, SEQ_SETTINGS);
    for (unsigned i = 0; i < SH_MAX_STEPS; ++i) {
        const uint8_t *o = in + SH_PARAMS + SEQ_SETTINGS + 4 * i;
        steps[i].note = o[0] > 127 ? 127 : o[0];
        steps[i].len = o[1] > SH_MAX_LEN ? SH_MAX_LEN : o[1];
        steps[i].chord[0] = o[2] > 127 ? SH_NO_NOTE : o[2];
        steps[i].chord[1] = o[3] > 127 ? SH_NO_NOTE : o[3];
    }
    clamp_lengths();
    return 0;
}


/* =============================== Audio ISR ==================================== */
ISR_INLINE float polyblep(float ph, float dt, float rdt)
{
    if (ph < dt) { float x = ph * rdt; return x + x - x * x - 1.0f; }
    if (ph > 1.0f - dt) { float x = (ph - 1.0f) * rdt; return x * x + x + x + 1.0f; }
    return 0.0f;
}
ISR_INLINE float midi_hz(uint32_t n) { return 440.0f * sh_exp2(((float)n - 69.0f) * (1.0f / 12.0f)); }
ISR_INLINE float slew_to(float cur, float target, float rate, float dt)
{
    float d = target - cur;
    if (d == 0.0f) return cur;
    float step = rate * dt;
    if (step == 0.0f || (step > 0.0f) != (d > 0.0f) || sh_abs(step) >= sh_abs(d)) return target;
    return cur + step;
}
ISR_INLINE float lfo_value(const struct sh_voice *vc, uint32_t wave)
{
    /* Voice codes: 4 sine, 0 saw (ramp up), 1 square, 2 S&H, 3 smoothed noise. */
    if (wave < 2U) {
        if (wave < 1U) return vc->ph_lfo * 2.0f - 1.0f;
        return vc->ph_lfo < 0.5f ? 1.0f : -1.0f;
    }
    if (wave > 3U) return sh_sin_cycles(vc->ph_lfo);
    if (wave < 3U) return vc->sh_val;
    return vc->lfo_noise * 4.0f;
}
/* A new LFO cycle: a fresh S&H value, and in the LFO trigger mode a new
 * envelope. */
ISR_INLINE void lfo_wrapped(const struct sh_audio_params *p, struct sh_voice *vc)
{
    vc->sh_val = sh_noise(&v.noise);
    if (p->env_trig > 1U && vc->gate) vc->stage = 1;
}
ISR_FN void note_on(const struct sh_audio_params *p, struct sh_voice *vc, uint32_t n, uint32_t seq)
{
    TEST_NOTE(n, 1, seq);
    uint32_t legato = vc->nheld != 0;
    if (vc->nheld >= HELD_MAX) {
        for (uint32_t i = 1; i < HELD_MAX; ++i) vc->held[i - 1] = vc->held[i];
        --vc->nheld;
    }
    vc->held[vc->nheld++] = (uint8_t)n;
    vc->pan = sh_noise(&v.noise) * 0.15f * p->analog;   /* each note lands somewhere new */
    vc->cur_note = n;
    vc->target_freq = midi_hz(n);
    /* Portamento is legato-only: it glides when this note starts while
     * another still sounds, and jumps after a gap. */
    if (!(p->glide && legato)) vc->freq = vc->target_freq;
    vc->gate = 1;
    /* GATE+TRIG retriggers every note, GATE only a fresh gate, LFO on
     * note-on and on every LFO wrap. */
    if (p->env_trig != 1U || !legato) vc->stage = 1;
    if (!p->synced && (p->lfo_trig || (p->lfo_sync && seq))) vc->ph_lfo = 0.0f;
}
ISR_FN void note_off(const struct sh_audio_params *p, struct sh_voice *vc, uint32_t n)
{
    TEST_NOTE(n, 0, 0);
    uint32_t i = vc->nheld;
    while (i > 0 && vc->held[i - 1] != n) --i;
    if (i > 0) {
        for (uint32_t j = i; j < vc->nheld; ++j) vc->held[j - 1] = vc->held[j];
        --vc->nheld;
    }
    if (!vc->nheld) { vc->gate = 0; vc->stage = 3; return; }
    if (n == vc->cur_note) {
        /* Fall back to the most recent still-held note, legato. */
        uint32_t back = vc->held[vc->nheld - 1];
        vc->cur_note = back;
        vc->target_freq = midi_hz(back);
        if (!p->glide) vc->freq = vc->target_freq;
    }
}

/* ---- POLY: who plays what (voicePool.ts) ----------------------------------------
 * A free voice first: the one that last played this pitch, else the one let
 * go of longest ago, so release tails ring on; else the oldest note not held
 * by a key. A voice never gets an off it did not get the on for. */
ISR_INLINE uint32_t pool_busy(const struct sh_voice *vc, uint32_t now)
{
    return vc->live || (int32_t)(vc->busy_until - now) > 0;
}
ISR_FN uint32_t pool_alloc(uint32_t note, uint32_t now)
{
    uint32_t free_v = SH_POLY_VOICES, oldest = SH_POLY_VOICES;
    for (uint32_t i = 0; i < SH_POLY_VOICES; ++i) {
        const struct sh_voice *vc = &vo[i];
        if (!pool_busy(vc, now)) {
            uint32_t same = vc->pool_note == note;
            uint32_t free_same = free_v < SH_POLY_VOICES && vo[free_v].pool_note == note;
            if (free_v >= SH_POLY_VOICES || (same && !free_same) ||
                (same == free_same && (int32_t)(vc->busy_until - vo[free_v].busy_until) < 0)) free_v = i;
        }
        if (!vc->live && (oldest >= SH_POLY_VOICES || (int32_t)(vc->started - vo[oldest].started) < 0)) oldest = i;
    }
    uint32_t pick = free_v < SH_POLY_VOICES ? free_v : oldest < SH_POLY_VOICES ? oldest : 0U;
    vo[pick].live = 0;
    return pick;
}
/* A key down / up (panel keys, MIDI). */
ISR_FN void live_key(const struct sh_audio_params *p, uint32_t note, uint32_t down, uint32_t now)
{
    if (!p->poly) {
        if (down) note_on(p, &vo[0], note, 0); else note_off(p, &vo[0], note);
        return;
    }
    if (down) {
        if (live_voice[note] != 0xffU) return;
        uint32_t i = pool_alloc(note, now);
        struct sh_voice *vc = &vo[i];
        vc->pool_note = note; vc->started = now; vc->live = 1;
        live_voice[note] = (uint8_t)i;
        note_on(p, vc, note, 0);
    } else {
        uint32_t i = live_voice[note];
        if (i == 0xffU) return;
        live_voice[note] = 0xff;
        struct sh_voice *vc = &vo[i];
        note_off(p, vc, note);
        if (vc->live && vc->pool_note == note) { vc->live = 0; vc->busy_until = now; }
    }
}
ISR_FN void all_voices_off(void)
{
    for (uint32_t i = 0; i < SH_POLY_VOICES; ++i) {
        struct sh_voice *vc = &vo[i];
        vc->nheld = 0; vc->gate = 0; vc->live = 0; vc->busy_until = v.clock;
        if (vc->stage) vc->stage = 3;
    }
    for (uint32_t n = 0; n < 128; ++n) live_voice[n] = 0xff;
    for (uint32_t e = 0; e < EVENTS; ++e) events[e].used = 0;
}

/* One control segment [from, end) of one voice, added into voice[]. */
ISR_FN void render_segment(const struct sh_audio_params *p, struct sh_voice *vc, uint32_t from, uint32_t end)
{
    uint32_t sub_div4 = p->sub_type != 0U;
    float sub_pw = p->sub_type > 1U ? 0.25f : 0.5f;
    float lfo_inc = p->synced ? p->lfo_bpm_inc : p->lfo_inc;
    /* ---- control rate ---- */
    if (p->synced) {
        /* SYNC: the cycle's phase is the beat grid's. */
        float grid = v.beat_pos * p->lfo_inv_beats;
        grid -= (float)sh_floor(grid);
        float d = grid - vc->ph_lfo;
        if (d > 0.5f) d -= 1.0f; else if (d < -0.5f) d += 1.0f;
        vc->ph_lfo += d;
        if (vc->ph_lfo >= 1.0f) { vc->ph_lfo -= 1.0f; lfo_wrapped(p, vc); }
        else if (vc->ph_lfo < 0.0f) vc->ph_lfo += 1.0f;
    }
    /* Keyboard tracking around middle C, on the gliding pitch. */
    float kyb_oct = p->kyb * sh_log2(vc->freq * (1.0f / 261.63f));
    float lfo_now = lfo_value(vc, p->lfo_wave);
    float fc_l2 = v.cut_l2 + kyb_oct + vc->env * v.envmod_s + lfo_now * p->lfo_sign * p->vcf_lfo_oct;
    fc_l2 = sh_clamp(fc_l2, 4.0f, 13.6672303f); /* 16 Hz .. 13 kHz */
    /* Prewarped TPT one-pole gain: self-oscillation plays in tune. */
    float G = tpt_g(fc_l2);
    float k = v.res_s * 2.4f;              /* self-oscillation from k = 2 */
    float gain = (1.0f + k * 0.25f) * p->volume;
    /* ---- audio rate ---- */
    for (uint32_t i = from; i < end; ++i) {
        vc->ph_lfo += lfo_inc;
        if (vc->ph_lfo >= 1.0f) { vc->ph_lfo -= 1.0f; lfo_wrapped(p, vc); }
        vc->lfo_noise += 0.004f * (sh_noise(&v.noise) - vc->lfo_noise);
        float lfo = lfo_value(vc, p->lfo_wave) * p->lfo_sign;
        /* glide + vibrato */
        vc->freq += (vc->target_freq - vc->freq) * p->porta_c;
        float f = vc->freq * p->pitch_mul * warble.mul;
        if (p->vco_mod_oct > 0.0f) f *= sh_exp2(lfo * p->vco_mod_oct);
        float dt = sh_min(0.45f, f * INV_SR), rdt = sh_rcp(dt);
        /* pulse width: MAN static, LFO/ENV sweep with the slider as depth */
        float pw;
        if (p->pwm_mode < 1U) pw = 0.5f - p->pw * 0.45f * (lfo * 0.5f + 0.5f);
        else if (p->pwm_mode < 2U) pw = 0.5f - p->pw * 0.45f;
        else pw = 0.5f - p->pw * 0.45f * vc->env;
        pw = sh_clamp(pw, 0.05f, 0.95f);
        /* oscillators */
        vc->ph_saw += dt; if (vc->ph_saw >= 1.0f) vc->ph_saw -= 1.0f;
        float saw = 2.0f * vc->ph_saw - 1.0f - polyblep(vc->ph_saw, dt, rdt);
        vc->ph_pulse += dt; if (vc->ph_pulse >= 1.0f) vc->ph_pulse -= 1.0f;
        float pulse = vc->ph_pulse < pw ? 1.0f : -1.0f;
        float back = vc->ph_pulse - pw + 1.0f; if (back >= 1.0f) back -= 1.0f;
        pulse += polyblep(vc->ph_pulse, dt, rdt) - polyblep(back, dt, rdt);
        float sdt = sub_div4 ? dt * 0.25f : dt * 0.5f, rsdt = sub_div4 ? rdt * 4.0f : rdt * 2.0f;
        vc->ph_sub += sdt; if (vc->ph_sub >= 1.0f) vc->ph_sub -= 1.0f;
        float sub = vc->ph_sub < sub_pw ? 1.0f : -1.0f;
        float sback = vc->ph_sub - sub_pw + 1.0f; if (sback >= 1.0f) sback -= 1.0f;
        sub += polyblep(vc->ph_sub, sdt, rsdt) - polyblep(sback, sdt, rsdt);
        float noise = sh_noise(&v.noise);
        float x = (pulse * p->mix_pulse + saw * p->mix_saw + sub * p->mix_sub + noise * p->mix_noise) * 0.35f;
        /* envelope: 1 attack, 2 decay/sustain, 3 release */
        if (vc->stage) {
            if (vc->stage < 2U) {
                vc->env += (1.08f - vc->env) * p->a_c;
                if (vc->env >= 1.0f) { vc->env = 1.0f; vc->stage = 2; }
            } else if (vc->stage < 3U) vc->env += (p->sustain - vc->env) * p->d_c;
            else {
                vc->env -= vc->env * p->r_c;
                if (vc->env < 0.0004f) { vc->env = 0.0f; vc->stage = 0; }
            }
        }
        /* MS-20 (Korg35) lowpass: two one-poles, the output fed back
         * through a one-pole highpass and the LED clipper into the
         * second stage; a whisper of noise seeds self-oscillation. */
        float seeded = x + sh_noise(&v.noise) * 1e-6f;
        float v1 = (seeded - vc->f1) * G, y1 = vc->f1 + v1; vc->f1 = y1 + v1;
        float u2 = y1 + k * vc->fb_out;
        float v2 = (u2 - vc->f2) * G, y2 = vc->f2 + v2; vc->f2 = y2 + v2;
        float vh = (y2 - vc->hps) * G, yl = vc->hps + vh; vc->hps = yl + vh;
        vc->fb_out = tanh_t(y2 - yl);
        /* VCA into the output knee, tanh(1.25x)/1.25 (each voice its own) */
        float target = p->vca_mode ? (vc->gate ? 1.0f : 0.0f) : vc->env;
        vc->amp += (target - vc->amp) * v.amp_c;
        voice[i] += tanh_t(1.25f * y2 * gain * vc->amp) * 0.8f;
    }
}
/* The worklet's idle skip for one voice: nothing sounds, so only its free
 * LFO and its glide move on. */
ISR_FN void idle_segment(const struct sh_audio_params *p, struct sh_voice *vc, float n)
{
    if (!p->synced) {
        vc->ph_lfo += p->lfo_inc * n;
        if (vc->ph_lfo >= 1.0f) { vc->ph_lfo -= (float)sh_floor(vc->ph_lfo); vc->sh_val = sh_noise(&v.noise); }
    }
    if (p->porta_c < 1.0f) vc->freq = vc->target_freq + (vc->freq - vc->target_freq) * sh_exp2(sh_log2(1.0f - p->porta_c) * n);
    else vc->freq = vc->target_freq;
}
/* Analogue feel: one control segment of n samples of the tape warble. */
ISR_FN void warble_tick(const struct sh_audio_params *p, float n)
{
    warble.depth += (p->analog - warble.depth) * sh_min(1.0f, n * 0.0005f);
    if (p->analog <= 0.0f && warble.depth < 1e-4f) { warble.depth = 0.0f; warble.mul = 1.0f; return; }
    float dt = n * INV_SR;
    /* drift: a new random point after a random 1.2-3 s, reached slowly */
    uint32_t ni = (uint32_t)n;
    if (warble.drift_left <= ni) {
        warble.drift_target = sh_noise(&v.noise);
        warble.drift_left = 52920U + (uint32_t)((sh_noise(&v.noise) + 1.0f) * 39690.0f);
        warble.wow_amp_target = 0.45f + 0.55f * sh_abs(sh_noise(&v.noise));
    } else warble.drift_left -= ni;
    float c = n * 0.000028f;                                    /* about 0.8 s, twice */
    warble.drift_mid += (warble.drift_target - warble.drift_mid) * c;
    warble.drift += (warble.drift_mid - warble.drift) * c;
    /* wow: its speed and depth wander */
    warble.wow_rate = sh_clamp(warble.wow_rate + sh_noise(&v.noise) * 0.004f, 0.2f, 0.45f);
    warble.wow_amp += (warble.wow_amp_target - warble.wow_amp) * n * 0.00002f;
    warble.wow_ph += warble.wow_rate * dt;
    if (warble.wow_ph >= 1.0f) warble.wow_ph -= 1.0f;
    /* flutter: 4-6 Hz, rate and depth wandering */
    warble.flut_rate = sh_clamp(warble.flut_rate + sh_noise(&v.noise) * 0.03f, 4.0f, 6.0f);
    warble.flut_amp = sh_clamp(warble.flut_amp + sh_noise(&v.noise) * 0.02f, 0.25f, 1.0f);
    warble.flut_ph += warble.flut_rate * dt;
    if (warble.flut_ph >= 1.0f) warble.flut_ph -= 1.0f;
    float cents = warble.depth * WARBLE_CENTS * (warble.drift * 12.0f +
                  sh_sin_cycles(warble.wow_ph) * warble.wow_amp * 11.0f +
                  sh_sin_cycles(warble.flut_ph) * warble.flut_amp * 2.2f);
    warble.mul = sh_exp2(cents * (1.0f / 1200.0f));
}
/* All voices for samples [from, to) of the block. A block with a note due
 * renders its voices whole (the worklet's oscillators run up to the note). */
ISR_FN void voice_span(const struct sh_audio_params *p, uint32_t from, uint32_t to, uint32_t may_skip)
{
    uint32_t count = p->poly ? SH_POLY_VOICES : 1U;
    while (from < to) {
        uint32_t end = to - from > SH_CTRL ? from + SH_CTRL : to;
        float n = (float)(end - from), dt_seg = n * INV_SR;
        v.cut_l2 = slew_to(v.cut_l2, p->cutoff_log2, v.cut_rate, dt_seg);
        v.res_s = slew_to(v.res_s, p->res, v.res_rate, dt_seg);
        v.envmod_s = slew_to(v.envmod_s, p->env_mod_oct, v.envmod_rate, dt_seg);
        warble_tick(p, n);
        for (uint32_t i = 0; i < count; ++i) {
            struct sh_voice *vc = &vo[i];
            if (may_skip && !vc->stage && !vc->gate && vc->amp < 1e-6f) idle_segment(p, vc, n);
            else render_segment(p, vc, from, end);
        }
        v.beat_pos += n * p->beat_inc;
        if (v.beat_pos >= 16.0f) v.beat_pos -= 16.0f;
        from = end;
    }
}

ISR_INLINE float bq_run(float x, const float *c, float *z)
{
    float y = c[0] * x + z[0];
    z[0] = c[1] * x - c[3] * y + z[1];
    z[1] = c[2] * x - c[4] * y;
    return y;
}
/* Web Audio lowpass/highpass coefficients in the ISR (sh_rcp, no division).
 * half_inv_q = 1 / (2 * 10^(Q_dB/20)). */
ISR_INLINE void bq_coeffs(float *c, float hz, float half_inv_q, uint32_t high)
{
    float w = hz * INV_SR, cs = sh_sin_cycles(w + 0.25f), sn = sh_sin_cycles(w);
    float alpha = sn * half_inv_q, a0 = sh_rcp(1.0f + alpha);
    float k = high ? 1.0f + cs : 1.0f - cs;
    c[0] = k * 0.5f * a0; c[1] = (high ? -k : k) * a0; c[2] = c[0];
    c[3] = -2.0f * cs * a0; c[4] = (1.0f - alpha) * a0;
}

/* One plate sample at 22.05 kHz: four diffusing allpasses, then a damped
 * 4x4 Hadamard feedback delay network; two decorrelated outputs. */
ISR_FN void rev_tick(float in, float *left, float *right)
{
    for (uint32_t a = 0; a < REV_AP; ++a) {
        int16_t *line = rev_aps[a];
        uint32_t at = rev.ap_pos[a];
        float g = rev_ap_g[a], d = (float)line[at] * INV_Q15, w = in + d * g;
        line[at] = to_q(w);
        in = d - w * g;
        rev.ap_pos[a] = at + 1U >= rev_ap_len[a] ? 0U : at + 1U;
    }
    for (uint32_t l = 0; l < REV_LINES; ++l)
        rev.lp[l] += ((float)rev_lines[l][rev.pos[l]] * INV_Q15 - rev.lp[l]) * REV_DAMP;
    float o0 = rev.lp[0], o1 = rev.lp[1], o2 = rev.lp[2], o3 = rev.lp[3];
    float h0 = (o0 + o1 + o2 + o3) * 0.5f, h1 = (o0 - o1 + o2 - o3) * 0.5f;
    float h2 = (o0 + o1 - o2 - o3) * 0.5f, h3 = (o0 - o1 - o2 + o3) * 0.5f;
    rev_lines[0][rev.pos[0]] = to_q(in + h0 * rev_gain[0]);
    rev_lines[1][rev.pos[1]] = to_q(in + h1 * rev_gain[1]);
    rev_lines[2][rev.pos[2]] = to_q(in + h2 * rev_gain[2]);
    rev_lines[3][rev.pos[3]] = to_q(in + h3 * rev_gain[3]);
    for (uint32_t l = 0; l < REV_LINES; ++l)
        rev.pos[l] = rev.pos[l] + 1U >= rev_len[l] ? 0U : rev.pos[l] + 1U;
    *left = h1 * REV_OUT;
    *right = h3 * REV_OUT;
}
#ifdef FM1_HOST_TEST
/* Plate impulse response at 44.1 kHz (as the ISR upsamples it), unit send. */
void sh101_test_reverb_ir(float *left, float *right, unsigned frames)
{
    float lp = 0, rp = 0, ln = 0, rn = 0;
    for (unsigned i = 0; i < frames; ++i) {
        if (!(i & 1U)) {
            lp = ln; rp = rn;
            rev_tick(i == 0 ? 0.5f : 0.0f, &ln, &rn); /* one sample of 1.0, averaged in pairs */
        }
        float t = (float)(i & 1U) * 0.5f;
        left[i] = lp + (ln - lp) * t; right[i] = rp + (rn - rp) * t;
    }
}
#endif
ISR_INLINE uint32_t new_event(void)
{
    for (uint32_t e = 0; e < EVENTS; ++e) if (!events[e].used) return e;
    return EVENTS;
}
ISR_FN void transport(const struct sh_audio_params *p)
{
    const float N = (float)FM1_BLOCK_FRAMES;
    if (p->play && (p->play_serial != v.play_seen || !v.playing)) {
        v.play_seen = p->play_serial;
        v.playing = 1; v.ix = 0; v.grid = 0; v.to_step = 0.0f;
    }
    if (!p->play && v.playing) {
        v.playing = 0;
        for (uint32_t e = 0; e < EVENTS; ++e) {   /* release what the sequence holds */
            if (events[e].used && !events[e].on && events[e].voice < SH_POLY_VOICES)
                note_off(p, &vo[events[e].voice], events[e].note);
            events[e].used = 0;
        }
    }
    if (!v.playing) return;
    uint32_t len = p->seq_len ? p->seq_len : 16U;
    while (v.to_step < N) {
        if (v.ix >= len) v.ix = 0;
        telemetry_step = v.ix;
        /* The synced LFO's beat grid is pinned to the steps (16 beats wrap). */
        uint32_t sixteenths = (v.grid * p->rate_quarters) & 63U;
        v.beat_pos = (float)sixteenths * 0.25f - v.to_step * p->beat_inc;
        if (v.beat_pos < 0.0f) v.beat_pos += 16.0f;
        const struct sh_step *s = &steps[v.ix];
        /* Every note plays; a long one holds over the next (legato). POLY
         * plays the step's chord too; MONO its note alone. */
        if (s->len) {
            /* Swing pushes odd steps late, up to a third of a step. */
            float on_at = v.to_step + ((v.grid & 1U) ? p->swing_samples : 0.0f);
            float off_at = on_at + p->step_samples * ((float)s->len - 1.0f + 0.55f); /* GATE_RATIO */
            uint32_t notes = p->poly ? 1U + SH_CHORD_EXTRA : 1U;
            for (uint32_t c = 0; c < notes; ++c) {
                uint32_t note = c ? s->chord[c - 1U] : s->note;
                if (note > 127U) continue;
                uint32_t eon = new_event();
                if (eon >= EVENTS) break;
                events[eon].used = 1;
                uint32_t eoff = new_event();
                if (eoff >= EVENTS) { events[eon].used = 0; break; }
                events[eon].note = events[eoff].note = (uint8_t)note;
                events[eon].on = 1; events[eon].at = on_at; events[eon].pair = (uint8_t)eoff;
                events[eoff].used = 1; events[eoff].on = 0; events[eoff].at = off_at; events[eoff].voice = 0xff;
            }
        }
        v.to_step += p->step_samples;
        ++v.ix;
        ++v.grid;
    }
    v.to_step -= N;
}
ISR_FN void step_on(const struct sh_audio_params *p, uint32_t e, uint32_t now)
{
    uint32_t off = events[e].pair, note = events[e].note, i = 0;
    if (p->poly) {
        i = pool_alloc(note, now);
        vo[i].pool_note = note; vo[i].started = now;
        float hold = events[off].at - events[e].at;
        vo[i].busy_until = now + (uint32_t)(hold > 0.0f ? hold : 0.0f);
    }
    events[off].voice = (uint8_t)i;
    note_on(p, &vo[i], note, 1);
}

FM1_AUDIO_CODE void sh101_process(int32_t *output)
{
    const struct sh_audio_params *p = &published[published_index];
    const float N = (float)FM1_BLOCK_FRAMES;
    const uint32_t t_start = SH_TICKS(), flags = diag_flags;

    /* Knob smoothing, as the worklet's patch messages: a new value glides
     * linearly over the gap since the previous edit, clamped to 40..250 ms. */
    if (v.since_edit < (1U << 30)) v.since_edit += FM1_BLOCK_FRAMES;
    if (p->edit_serial != v.edit_seen) {
        v.edit_seen = p->edit_serial;
        float tau = sh_clamp((float)v.since_edit * INV_SR, 0.04f, 0.25f), r = sh_rcp(tau);
        v.cut_rate = (p->cutoff_log2 - v.cut_l2) * r;
        v.res_rate = (p->res - v.res_s) * r;
        v.envmod_rate = (p->env_mod_oct - v.envmod_s) * r;
        v.since_edit = 0;
    }
    /* Panic, or MONO <-> POLY (the app's switch is a panic too). */
    if (p->allnotes_serial != v.allnotes_seen || p->poly != v.poly_seen) {
        v.allnotes_seen = p->allnotes_serial;
        v.poly_seen = p->poly;
        all_voices_off();
    }
    TEST_AT(0);
    while (key_read != key_write) {      /* live keys: start of the block */
        uint32_t r = key_read, ev = key_ring[r];
        key_read = r + 1U >= KEY_RING ? 0U : r + 1U;
        live_key(p, ev & 0x7fU, ev & 0x80U, v.clock);
    }
    while (midi_read != midi_write) {    /* MIDI in, any channel */
        uint32_t r = midi_read, ev = midi_ring[r];
        midi_read = r + 1U >= KEY_RING ? 0U : r + 1U;
        live_key(p, ev & 0x7fU, ev & 0x80U, v.clock);
    }
    transport(p);

    /* Voices, split at sequencer event times (offs before ons on a tie). */
    for (uint32_t i = 0; i < FM1_BLOCK_FRAMES; ++i) voice[i] = 0.0f;
    uint32_t pos = 0, due = 0;
    for (uint32_t e = 0; e < EVENTS; ++e) due |= events[e].used && events[e].at <= N;
#ifdef FM1_HOST_TEST
    due |= test_due; test_due = 0;
#endif
    for (;;) {
        uint32_t which = EVENTS;
        float best = N;
        for (uint32_t e = 0; e < EVENTS; ++e) {
            if (!events[e].used || events[e].at >= N) continue;
            float at = events[e].at < (float)pos ? (float)pos : events[e].at;
            if (at < best || (at == best && which < EVENTS && events[which].on && !events[e].on)) {
                best = at; which = e;
            }
        }
        uint32_t next = which < EVENTS ? (uint32_t)best : FM1_BLOCK_FRAMES;
        voice_span(p, pos, next, !due);
        pos = next;
        if (which >= EVENTS) break;
        TEST_AT(next);
        if (events[which].on) step_on(p, which, v.clock + next);
        else if (events[which].voice < SH_POLY_VOICES) note_off(p, &vo[events[which].voice], events[which].note);
        events[which].used = 0;
    }
    for (uint32_t e = 0; e < EVENTS; ++e) if (events[e].used) events[e].at -= N;
    v.clock += FM1_BLOCK_FRAMES;
    TEST_BLOCK_END();
    const uint32_t t_voices = SH_TICKS();
    uint32_t sounding = 0;
    for (uint32_t i = 0; i < SH_POLY_VOICES; ++i) {
        struct sh_voice *vc = &vo[i];
        sounding |= vc->gate || vc->amp > 0.001f;
        /* A NaN must not stick in the recursive state (the worklet's scrubBlock). */
        if (!(vc->f1 == vc->f1 && vc->f2 == vc->f2 && vc->hps == vc->hps && vc->fb_out == vc->fb_out &&
              vc->env == vc->env && vc->amp == vc->amp)) {
            vc->f1 = vc->f2 = vc->hps = vc->fb_out = 0.0f;
            vc->env = 0.0f; vc->stage = 0; vc->amp = 0.0f; vc->freq = vc->target_freq;
            for (uint32_t k = 0; k < FM1_BLOCK_FRAMES; ++k) voice[k] = 0.0f;
        }
    }
    telemetry_gate = sounding;
    float pan_sum = 0.0f, amp_sum = 0.0f;
    for (uint32_t i = 0; i < SH_POLY_VOICES; ++i) { pan_sum += vo[i].amp * vo[i].pan; amp_sum += vo[i].amp; }
    float pan_target = amp_sum > 1e-4f ? pan_sum * sh_rcp(amp_sum) : outs.pan;
#ifdef FM1_HOST_TEST
    for (uint32_t i = 0; i < FM1_BLOCK_FRAMES; ++i) test_voice[i] = voice[i];
#endif

    /* ---- synthChain.ts: dist -> HPF -> LPF, echo and plate sends ---- */
    v.hpf_hz += (p->hpf_hz - v.hpf_hz) * v.block_c;
    v.lpf_hz += (p->lpf_hz - v.lpf_hz) * v.block_c;
    bq_coeffs(hpf_c, v.hpf_hz, 0.45600542f, 1);                    /* Q 0.8 */
    bq_coeffs(lpf_c, sh_min(v.lpf_hz, 20000.0f), 0.46128571f, 0);  /* Q 0.7 */
    const float fx_c = v.fx_c;
    for (uint32_t i = 0; i < FM1_BLOCK_FRAMES; ++i) {
        v.dist_drive += (p->dist_drive - v.dist_drive) * fx_c;
        v.dist_wet += (p->dist_wet - v.dist_wet) * fx_c;
        v.dist_dry += (p->dist_dry - v.dist_dry) * fx_c;
        v.dly_send += (p->dly_send - v.dly_send) * fx_c;
        v.dly_fb += (p->dly_fb - v.dly_fb) * fx_c;
        v.rev_send += (p->rev_send - v.rev_send) * fx_c;
        float x = voice[i];
        /* parallel dry + tanh(3x)/tanh(3); the WaveShaper clamps its input */
        float shaped = tanh_t(3.0f * sh_clamp(x * v.dist_drive, -1.0f, 1.0f)) * inv_tanh3;
        x = x * v.dist_dry + shaped * v.dist_wet;
        x = bq_run(x, hpf_c, hpf_z);
        x = bq_run(x, lpf_c, lpf_z);

        /* Tape echo at a quarter rate: send + feedback -> tape tanh ->
         * LP 2800 -> HP 130 -> delay line; the return is x0.6. */
        dly.acc += bq_run(x * v.dly_send, aa_c, aa_z);
        if (++dly.phase >= 4U && (flags & SH_DIAG_NO_ECHO)) { dly.phase = 0; dly.acc = 0.0f; }
        else if (dly.phase >= 4U) {
            dly.phase = 0;
            v.dly_time += (p->dly_time_q - v.dly_time) * v.dly_c;
            float t = v.dly_time * (2.0f - warble.mul) - 1.0f;   /* tape echo wobbles with the warble */
            uint32_t whole = (uint32_t)t;
            float frac = t - (float)whole;
            float a0 = (float)dly_line[(dly.write - whole) & DLY_MASK];
            float a1 = (float)dly_line[(dly.write - whole - 1U) & DLY_MASK];
            float delayed = (a0 + (a1 - a0) * frac) * INV_Q15;
            float in = dly.acc * 0.25f + delayed * v.dly_fb;
            dly.acc = 0.0f;
            float tape = tanh_t(1.6f * sh_clamp(in, -1.0f, 1.0f)) * inv_tanh16;
            tape = bq_run(tape, lp_c, lp_z);
            tape = bq_run(tape, hp_c, hp_z);
            dly.write = (dly.write + 1U) & DLY_MASK;
            dly_line[dly.write] = to_q(tape);
            dly.out_prev = dly.out_now;
            dly.out_now = delayed;
        }
        float echo = (dly.out_prev + (dly.out_now - dly.out_prev) * (float)dly.phase * 0.25f) * 0.6f;

        /* Plate at half rate. */
        rev.acc += x * v.rev_send;
        if (++rev.phase >= 2U && (flags & SH_DIAG_NO_REVERB)) { rev.phase = 0; rev.acc = 0.0f; }
        else if (rev.phase >= 2U) {
            rev.phase = 0;
            float in = rev.acc * 0.5f;
            rev.acc = 0.0f;
            rev.l_prev = rev.l_now; rev.r_prev = rev.r_now;
            rev_tick(in, &rev.l_now, &rev.r_now);
        }
        float t = (float)rev.phase * 0.5f;
        float rl = rev.l_prev + (rev.l_now - rev.l_prev) * t;
        float rr = rev.r_prev + (rev.r_now - rev.r_prev) * t;

        /* analogue feel: each note's pan */
        outs.pan += (pan_target - outs.pan) * fx_c;
        float l = (x * (1.0f - outs.pan) + echo + rl) * 0.9f, r = (x * (1.0f + outs.pan) + echo + rr) * 0.9f; /* ENGINE_OUT */
        /* Look-ahead limiter: the gain the incoming peak needs (to stay under
         * -0.5 dBFS) is reached within the 32 samples before it plays; it lets
         * go over about 120 ms. */
        float peak = sh_max(sh_abs(l), sh_abs(r));
        outs.env = peak > outs.env ? peak : outs.env * 0.99981107f;
        float need = outs.env > 0.944f ? 0.944f * sh_rcp(outs.env) : 1.0f;
        outs.gain += (need - outs.gain) * (need < outs.gain ? 0.2f : 0.00019f);
        uint32_t k = outs.at;
        float dl = look_l[k], dr = look_r[k];
        look_l[k] = l; look_r[k] = r;
        outs.at = k + 1U >= LOOK ? 0U : k + 1U;
        l = sh_clamp(dl * outs.gain, -0.985f, 0.985f);
        r = sh_clamp(dr * outs.gain, -0.985f, 0.985f);
        float left = sh_clamp(l * 8388607.0f, -8388608.0f, 8388607.0f);
        float right = sh_clamp(r * 8388607.0f, -8388608.0f, 8388607.0f);
        output[2U * i] = (int32_t)left;
        output[2U * i + 1U] = (int32_t)right;
        if (scope_fill < SH_SCOPE_SAMPLES && !(i & 3U)) scope_buffer[scope_fill++] = (int16_t)((int32_t)left >> 8);
    }
    if (flags & SH_DIAG_FTZ) {
        for (uint32_t k = 0; k < 2U; ++k) {
            ftz(&hpf_z[k]); ftz(&lpf_z[k]); ftz(&aa_z[k]); ftz(&lp_z[k]); ftz(&hp_z[k]);
        }
        for (uint32_t k = 0; k < REV_LINES; ++k) ftz(&rev.lp[k]);
        ftz(&rev.l_prev); ftz(&rev.r_prev); ftz(&rev.l_now); ftz(&rev.r_now);
        ftz(&dly.out_prev); ftz(&dly.out_now);
        ftz(&outs.env); ftz(&outs.pan);
        ftz(&v.dist_wet); ftz(&v.dist_drive); ftz(&v.dly_send); ftz(&v.dly_fb); ftz(&v.rev_send);
        for (uint32_t k = 0; k < SH_POLY_VOICES; ++k) {
            struct sh_voice *vc = &vo[k];
            ftz(&vc->f1); ftz(&vc->f2); ftz(&vc->hps); ftz(&vc->fb_out); ftz(&vc->env); ftz(&vc->amp);
        }
    }
    const uint32_t t_end = SH_TICKS();
    uint32_t tv = tick_span(t_start, t_voices), tf = tick_span(t_voices, t_end);
    timing.blocks++; timing.voices += tv; timing.effects += tf;
    if (tv + tf > timing.peak) timing.peak = tv + tf;
    if (tv + tf > 52000U) timing.over++;        /* over 75% of the 2.9 ms block */
}

void sh101_timing_read(struct sh101_timing *out)
{
    out->blocks = timing.blocks; out->voices = timing.voices; out->effects = timing.effects;
    out->peak = timing.peak; out->over = timing.over;
    timing.blocks = timing.voices = timing.effects = timing.peak = timing.over = 0;
}
void sh101_diag_set(unsigned flags) { diag_flags = flags; }
unsigned sh101_diag(void) { return diag_flags; }
