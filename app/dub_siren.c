/* SPDX-License-Identifier: GPL-3.0-only WITH GPL-3.0-linking-exception */
/* FM1 Dub Siren.
 *
 *   polyBLEP osc -> 2-pole 7 kHz lowpass -> AR envelope            (dry)
 *   dry -> half-rate tape echo: read (wow) -> 160 Hz HP -> 2.3 kHz LP
 *          -> feedback -> tape saturation -> write                (wet)
 *   dry + wet -> two-spring tank (12 dispersive allpasses per spring in a
 *          damped feedback loop: the metallic "drip") -> added "a bit"
 *   dry + wet + spring -> master tape: drive -> cassette wow/flutter (a
 *          feedback-free delay modulated by smooth random drift) -> 9.5 kHz LP
 *
 * Stereo: the siren is centred. Each channel has its own tape stage and its
 * own echo output tap, each drifting by a slow random walk, and the two
 * springs are cross-panned. The image widens without leaning to a side and
 * sums cleanly to mono; the echo feedback loop itself stays mono.
 *
 * Audio rules (fm1.h): dub_siren_process and everything it calls run from
 * SRAM during Flash programming. Helpers are always_inline, ISR tables are
 * FM1_AUDIO_DATA, there is no libc, no runtime division, no struct copy, and
 * no switch/4-way equality chain (jump tables live in .rodata = Flash).
 * Only 32x32->64 widening multiplies are used, as in audio_output.c. */
#include "dub_siren.h"
#include <string.h>

#include "dub_siren_tables.inc"

#ifndef DUB_ECHO_LOG2
/* 2^14 int16 samples at 22.05 kHz: 32 KiB of internal RAM, 743 ms. */
#define DUB_ECHO_LOG2 14
#endif
#define DUB_ECHO_SIZE (1U << DUB_ECHO_LOG2)
#define DUB_ECHO_MASK (DUB_ECHO_SIZE - 1U)
#define DUB_ECHO_RATE 22050U
#define DUB_ECHO_MAX_MS ((DUB_ECHO_SIZE - 2U) * 1000U / DUB_ECHO_RATE)
#define DUB_TAPE_SIZE 1024U       /* master warble line, 23 ms */
#define DUB_TAPE_MASK (DUB_TAPE_SIZE - 1U)
#define DUB_TAPE_BASE 448         /* centre delay, samples */
#define DUB_SEGMENT 8U
#define DUB_INLINE static inline __attribute__((always_inline))

enum { WAVE_SQUARE, WAVE_SAW, WAVE_TRIANGLE, WAVE_SINE, WAVES };
enum { LFO_SQUARE, LFO_TRIANGLE, LFO_SINE, LFO_UP, LFO_DOWN, LFO_RANDOM, LFO_SHAPES };

/* ---- Snapshot shared with the ISR --------------------------------------- */
struct dub_audio_params {
    int32_t pitch_q20, release_q28, depth_q20, spring_mix_q15;
    uint32_t lfo_increment;
    int32_t echo_delay_q16, echo_wow_q16, feedback_q15, tape_wow_q16, tape_flutter_q16, tape_jitter_q16;
    uint32_t wave, shape, lfo_free, gate, trigger, kill;
};
static struct dub_audio_params published[2];
static volatile uint32_t published_index;

/* ---- ISR-owned state ----------------------------------------------------- */
static struct {
    uint32_t phase, lfo_phase, random, noise, segments;
    int32_t wow_target, wow_a, wow_b, flutter_target, flutter_a, flutter_b;
    uint32_t echo_write, tape_write, trigger_seen, kill_seen;
    int32_t pitch_q20, env_q30, lfo_value, lp1, lp2;
    int32_t echo_delay_q16, echo_delay_mid, echo_hp, echo_tone, feedback_q15;
    int32_t spring_hp, spring_mix_q15;
    /* Per channel, 0 = left, 1 = right. */
    int32_t echo_jitter[2], echo_jitter_target[2], out_hp[2], out_tone[2];
    int32_t wet_last[2], spring_last[2], tape_jitter[2], tape_jitter_target[2];
} dsp;
/* Echo output taps wander +/-3 echo samples (0.14 ms) around the loop tap. */
#define ECHO_JITTER_Q16 (3 << 16)
struct tape_channel {
    int16_t sample[DUB_TAPE_SIZE];
    int32_t delay_q16, step, lp;
};
static struct tape_channel tape_ch[2];
/* Spring tank: two springs of different length (33 and 41 ms at 22.05 kHz). */
enum { SPRING_STAGES = 12, SPRING_SIZE = 1024 };
#define SPRING_MASK (SPRING_SIZE - 1U)
#define SPRING_FEEDBACK 26214  /* 0.8: roughly a 1.2 s tail */
struct spring {
    int16_t line[SPRING_SIZE];
    uint32_t pos;
    int32_t ap_x[SPRING_STAGES], ap_y[SPRING_STAGES], lp;
};
static struct spring springs[2];
static const uint16_t spring_length[2] FM1_AUDIO_DATA = {731, 907};
static union { int16_t sample[DUB_ECHO_SIZE]; uint32_t word[DUB_ECHO_SIZE / 2U]; } echo_store;
static volatile uint32_t telemetry_pitch, telemetry_peak;
/* Starts armed (0): the first capture fills right after boot. */
static int16_t scope_buffer[DUB_SCOPE_SAMPLES];
static volatile uint32_t scope_fill;

/* ---- DSP helpers (inlined into dub_siren_process) ------------------------ */
DUB_INLINE int32_t slew(int32_t value, int32_t target, int32_t coef, unsigned shift)
{
    int32_t diff = target - value;
    int32_t step = (int32_t)(((int64_t)diff * coef) >> shift);
    if (!step && diff) step = diff > 0 ? 1 : -1; /* never stall near target */
    return value + step;
}
DUB_INLINE int32_t onepole(int32_t state, int32_t input, int32_t coef_q15)
{
    /* Same nudge as slew: floor rounding would park small negative states
     * forever, leaving DC in the echo and output. */
    return slew(state, input, coef_q15, 15);
}
DUB_INLINE int32_t sine_q15(uint32_t phase)
{
    unsigned index = phase >> 24;
    int32_t frac = (int32_t)((phase >> 9) & 0x7fffU);
    int32_t a = dub_sine[index], b = dub_sine[index + 1U];
    return a + (((b - a) * frac) >> 15);
}
/* polyBLEP residual in Q15 for a discontinuity at phase 0. rcp = 2^47/inc. */
DUB_INLINE int32_t blep(uint32_t phase, uint32_t inc, uint32_t rcp)
{
    if (phase < inc) {
        int32_t x = (int32_t)(((uint64_t)phase * rcp) >> 32);
        return 2 * x - ((x * x) >> 15) - 32768;
    }
    uint32_t back = 0U - phase;
    if (back < inc) {
        int32_t x = 32768 - (int32_t)(((uint64_t)back * rcp) >> 32);
        return (x * x) >> 15;
    }
    return 0;
}
/* Cubic soft clip: unity slope at zero, +/-1.5 maps smoothly to +/-1. */
DUB_INLINE int32_t saturate(int32_t x)
{
    if (x >= 49152) return 32767;
    if (x <= -49152) return -32767;
    int32_t x2 = (int32_t)(((int64_t)x * x) >> 15);
    int32_t x3 = (int32_t)(((int64_t)x2 * x) >> 15);
    int32_t y = x - ((x3 * 4855) >> 15);
    return y > 32767 ? 32767 : y < -32767 ? -32767 : y;
}
DUB_INLINE int32_t oscillator(uint32_t wave, uint32_t phase, uint32_t inc, uint32_t rcp)
{
    if (wave < WAVE_TRIANGLE) {
        if (wave == WAVE_SQUARE)
            return (phase < 0x80000000U ? 32767 : -32767) + blep(phase, inc, rcp) -
                   blep(phase + 0x80000000U, inc, rcp);
        return (int32_t)(phase >> 16) - 32768 - blep(phase, inc, rcp);
    }
    /* Triangle and sine: driven into the soft clip (fatter, as loud as the
     * square) and bit-reduced to 5 bits (32 levels) for lo-fi grit. */
    int32_t s;
    if (wave == WAVE_TRIANGLE) {
        int32_t t = (int32_t)(phase >> 16);
        s = t < 32768 ? 2 * t - 32768 : 98303 - 2 * t;
        s = saturate(2 * s);                     /* x2: slight trapezoid */
    } else {
        s = sine_q15(phase);
        s = saturate(s + (s >> 1) + (s >> 2));   /* x1.75 */
    }
    return ((s + 1024) & ~2047) | 1024;          /* 32 levels, centred */
}
/* Unipolar Q15 LFO: 0 is the played note, 32767 is +depth. */
DUB_INLINE int32_t lfo_shape(uint32_t shape, uint32_t phase, int32_t held)
{
    if (shape < LFO_UP) {
        if (shape == LFO_SQUARE) return phase < 0x80000000U ? 0 : 32767;
        if (shape == LFO_TRIANGLE) {
            int32_t t = (int32_t)(phase >> 16);
            return t < 32768 ? t : 65535 - t;
        }
        return (32767 - sine_q15(phase + 0x40000000U)) >> 1;
    }
    if (shape == LFO_UP) return (int32_t)(phase >> 17);
    if (shape == LFO_DOWN) return 32767 - (int32_t)(phase >> 17);
    return held;
}
DUB_INLINE void pitch_increment(int32_t pitch_q8, uint32_t *inc, uint32_t *rcp)
{
    unsigned semis = (unsigned)pitch_q8 >> 8, frac = (unsigned)pitch_q8 & 255U;
    unsigned octave = (semis * 43691U) >> 19; /* semis / 12 for semis < 2^15 */
    unsigned note = semis - octave * 12U;
    uint32_t a = dub_inc_base[note], b = dub_inc_base[note + 1U];
    int32_t ra = dub_rcp_base[note], rb = dub_rcp_base[note + 1U];
    *inc = (a + (((b - a) * frac) >> 8)) << octave;
    *rcp = (uint32_t)(ra + (((rb - ra) * (int32_t)frac) >> 8)) >> octave;
}
/* Fractional read from a power-of-two int16 ring; delay in Q16 samples. */
DUB_INLINE int32_t ring_read(const int16_t *ring, uint32_t mask, uint32_t write, int32_t delay_q16)
{
    uint32_t newer = (write - ((uint32_t)delay_q16 >> 16)) & mask;
    int32_t a = ring[newer], b = ring[(newer - 1U) & mask];
    return a + (((b - a) * ((delay_q16 & 0xffff) >> 1)) >> 15);
}
/* Q15 multiply rounding toward zero. Plain >> rounds toward -inf, which
 * lets a recirculating loop sit at -1 forever (a limit cycle). */
DUB_INLINE int32_t mul_q15_tz(int32_t a, int32_t b)
{
    int64_t t = (int64_t)a * b;
    return (int32_t)((t < 0 ? t + 32767 : t) >> 15);
}
/* One spring: delayed signal through a dispersive allpass chain (high
 * frequencies arrive later: the chirp), damped, fed back. Half rate. */
DUB_INLINE int32_t spring_step(struct spring *s, uint32_t length, int32_t input)
{
    int32_t x = s->line[(s->pos - length) & SPRING_MASK];
    for (unsigned k = 0; k < SPRING_STAGES; ++k) {
        int32_t y = mul_q15_tz(x - s->ap_y[k], DUB_SPRING_AP_Q15) + s->ap_x[k];
        s->ap_x[k] = x;
        s->ap_y[k] = y;
        x = y;
    }
    s->lp = onepole(s->lp, x, DUB_SPRING_LP_Q15);
    s->line[s->pos & SPRING_MASK] = (int16_t)saturate(input + mul_q15_tz(s->lp, SPRING_FEEDBACK));
    s->pos = (s->pos + 1U) & SPRING_MASK;
    return s->lp;
}
/* Master tape, one channel: drive, warble line, high cut. Returns Q15.
 * Both channels share tape_write; the caller advances it per sample. */
DUB_INLINE int32_t tape(struct tape_channel *t, int32_t bus)
{
    t->sample[dsp.tape_write] = (int16_t)saturate(bus + (bus >> 2));
    t->delay_q16 += t->step;
    int32_t r = ring_read(t->sample, DUB_TAPE_MASK, dsp.tape_write + 1U, t->delay_q16);
    t->lp = onepole(t->lp, r, DUB_TAPE_LP_Q15);
    return t->lp;
}
/* Uniform random value in [-amplitude, amplitude]. */
DUB_INLINE int32_t noise_bipolar(int32_t amplitude)
{
    dsp.noise = dsp.noise * 1664525U + 1013904223U;
    return (int32_t)(((int64_t)(int32_t)dsp.noise * amplitude) >> 31);
}

FM1_AUDIO_CODE void dub_siren_process(int32_t *output)
{
    if (!output) return;
    const struct dub_audio_params *p = &published[published_index & 1U];

    if (p->kill != dsp.kill_seen) {
        dsp.kill_seen = p->kill;
        /* Volatile stores: a zeroing loop could become libc memset (Flash). */
        volatile uint32_t *word = echo_store.word;
        for (unsigned i = 0; i < DUB_ECHO_SIZE / 2U; ++i) word[i] = 0;
        for (unsigned k = 0; k < 2; ++k) {
            volatile int16_t *tape_line = tape_ch[k].sample;
            for (unsigned i = 0; i < DUB_TAPE_SIZE; ++i) tape_line[i] = 0;
            tape_ch[k].lp = 0;
            dsp.out_hp[k] = dsp.out_tone[k] = dsp.wet_last[k] = dsp.spring_last[k] = 0;
            volatile int16_t *line = springs[k].line;
            for (unsigned i = 0; i < SPRING_SIZE; ++i) line[i] = 0;
            volatile int32_t *state = springs[k].ap_x;
            for (unsigned i = 0; i < SPRING_STAGES; ++i) state[i] = 0;
            state = springs[k].ap_y;
            for (unsigned i = 0; i < SPRING_STAGES; ++i) state[i] = 0;
            springs[k].lp = 0;
        }
        dsp.env_q30 = dsp.lp1 = dsp.lp2 = dsp.echo_hp = dsp.echo_tone = 0;
        dsp.feedback_q15 = dsp.spring_hp = 0;
    }
    if (p->trigger != dsp.trigger_seen) {
        dsp.trigger_seen = p->trigger;
        if (!p->lfo_free) dsp.lfo_phase = 0; /* restart mode: same sweep every note */
    }
    if (!dsp.random) dsp.random = 0x1234567U;
    if (!dsp.echo_delay_q16) dsp.echo_delay_q16 = dsp.echo_delay_mid = p->echo_delay_q16;
    if (!dsp.noise) dsp.noise = 0x2545f491U;
    for (unsigned c = 0; c < 2; ++c)
        if (!tape_ch[c].delay_q16) tape_ch[c].delay_q16 = DUB_TAPE_BASE << 16;
    dsp.pitch_q20 = p->pitch_q20;
    dsp.feedback_q15 += (p->feedback_q15 - dsp.feedback_q15) >> 3; /* ~25 ms */
    dsp.spring_mix_q15 += (p->spring_mix_q15 - dsp.spring_mix_q15) >> 3;

    const int32_t env_target = p->gate ? (1 << 30) : 0;
    const int32_t env_coef = p->gate ? DUB_ATTACK_Q28 : p->release_q28;
    const int32_t feedback = dsp.feedback_q15, spring_mix = dsp.spring_mix_q15;
    const uint32_t wave = p->wave;
    int32_t peak = 0, pitch_q8 = 0;
    int32_t *out = output;

    for (unsigned segment = 0; segment < FM1_BLOCK_FRAMES / DUB_SEGMENT; ++segment) {
        /* ---- Control rate: 5.5 kHz ---- */
        uint32_t before = dsp.lfo_phase;
        dsp.lfo_phase += p->lfo_increment;
        if (dsp.lfo_phase < before) {
            dsp.random = dsp.random * 1664525U + 1013904223U;
            dsp.lfo_value = (int32_t)(dsp.random >> 17);
        }
        int32_t pitch = dsp.pitch_q20 +
            (int32_t)(((int64_t)p->depth_q20 * lfo_shape(p->shape, before, dsp.lfo_value)) >> 15);
        if (pitch < (12 << 20)) pitch = 12 << 20;
        if (pitch > (118 << 20)) pitch = 118 << 20;
        pitch_q8 = pitch >> 12;
        uint32_t inc, rcp;
        pitch_increment(pitch_q8, &inc, &rcp);

        /* Cassette motion: smooth random, never a regular cycle. Wow takes a
         * random target every ~46 ms through two ~93 ms one-poles (drift
         * mostly 0.3-2 Hz); flutter is the same, ~8x faster and smaller. */
        if (!(dsp.segments & 255U)) dsp.wow_target = noise_bipolar(32767);
        dsp.wow_a += (dsp.wow_target - dsp.wow_a) >> 9;
        dsp.wow_b += (dsp.wow_a - dsp.wow_b) >> 9;
        if (!(dsp.segments & 31U)) dsp.flutter_target = noise_bipolar(32767);
        dsp.flutter_a += (dsp.flutter_target - dsp.flutter_a) >> 6;
        dsp.flutter_b += (dsp.flutter_a - dsp.flutter_b) >> 6;
        int32_t wow = dsp.wow_b, flutter = dsp.flutter_b;
        int32_t echo_target = p->echo_delay_q16 + (int32_t)(((int64_t)p->echo_wow_q16 * wow) >> 15);
        int32_t tape_target = (DUB_TAPE_BASE << 16) +
            (int32_t)(((int64_t)p->tape_wow_q16 * wow) >> 15) +
            (int32_t)(((int64_t)p->tape_flutter_q16 * flutter) >> 15);
        /* Stereo drift: each channel's tape and echo tap wander on their own
         * slow random walk (new targets every ~0.19 s / ~0.37 s, staggered). */
        ++dsp.segments;
        for (unsigned c = 0; c < 2; ++c) {
            if (!((dsp.segments + c * 512U) & 1023U))
                dsp.tape_jitter_target[c] = noise_bipolar(p->tape_jitter_q16);
            if (!((dsp.segments + c * 1024U) & 2047U))
                dsp.echo_jitter_target[c] = noise_bipolar(ECHO_JITTER_Q16);
            dsp.tape_jitter[c] += (dsp.tape_jitter_target[c] - dsp.tape_jitter[c]) >> 9;
            dsp.echo_jitter[c] += (dsp.echo_jitter_target[c] - dsp.echo_jitter[c]) >> 10;
            tape_ch[c].step = (tape_target + dsp.tape_jitter[c] - tape_ch[c].delay_q16) >> 3;
        }

        /* ---- Audio rate; the echo runs at half rate (pairs of samples) ---- */
        for (unsigned pair = 0; pair < DUB_SEGMENT / 2U; ++pair) {
            int32_t dry[2];
            for (unsigned k = 0; k < 2; ++k) {
                dsp.env_q30 = slew(dsp.env_q30, env_target, env_coef, 28);
                if (!p->gate && dsp.env_q30 < 64) dsp.env_q30 = 0;
                int32_t s = 0;
                if (dsp.env_q30) {
                    s = oscillator(wave, dsp.phase, inc, rcp);
                    dsp.lp1 = onepole(dsp.lp1, s, DUB_OSC_LP_Q15);
                    dsp.lp2 = onepole(dsp.lp2, dsp.lp1, DUB_OSC_LP_Q15);
                    s = (int32_t)(((int64_t)dsp.lp2 * (dsp.env_q30 >> 15)) >> 15);
                    s = (s * 29491) >> 15; /* 0.9 */
                }
                dsp.phase += inc;
                dry[k] = s;
            }
            int32_t input = (dry[0] + dry[1]) >> 2;

            /* Tape-speed glide when TIME moves: two ~120 ms stages in series,
             * so the speed (= pitch bend) ramps in and out with no kick per
             * knob detent, like a motor spinning up. */
            dsp.echo_delay_mid = slew(dsp.echo_delay_mid, echo_target, 6340, 24);
            dsp.echo_delay_q16 = slew(dsp.echo_delay_q16, dsp.echo_delay_mid, 6340, 24);
            if (dsp.echo_delay_q16 < (2 << 16)) dsp.echo_delay_q16 = 2 << 16;
            if (dsp.echo_delay_q16 > (int32_t)((DUB_ECHO_SIZE - 2U) << 16))
                dsp.echo_delay_q16 = (int32_t)((DUB_ECHO_SIZE - 2U) << 16);
            /* Mono feedback loop on the centre tap. */
            int32_t echo = ring_read(echo_store.sample, DUB_ECHO_MASK, dsp.echo_write, dsp.echo_delay_q16);
            dsp.echo_hp = onepole(dsp.echo_hp, echo, DUB_ECHO_HP_Q15);
            dsp.echo_tone = onepole(dsp.echo_tone, echo - dsp.echo_hp, DUB_ECHO_LP_Q15);
            int32_t loop = input + mul_q15_tz(dsp.echo_tone, feedback);

            /* Stereo outputs: each side reads its own wandering tap. */
            int32_t wet[2];
            for (unsigned c = 0; c < 2; ++c) {
                int32_t d = dsp.echo_delay_q16 + dsp.echo_jitter[c];
                if (d < (2 << 16)) d = 2 << 16;
                if (d > (int32_t)((DUB_ECHO_SIZE - 2U) << 16)) d = (int32_t)((DUB_ECHO_SIZE - 2U) << 16);
                int32_t raw = ring_read(echo_store.sample, DUB_ECHO_MASK, dsp.echo_write, d);
                dsp.out_hp[c] = onepole(dsp.out_hp[c], raw, DUB_ECHO_HP_Q15);
                dsp.out_tone[c] = onepole(dsp.out_tone[c], raw - dsp.out_hp[c], DUB_ECHO_LP_Q15);
                wet[c] = dsp.out_tone[c] + (dsp.out_tone[c] >> 2); /* a little hotter than dry */
            }
            echo_store.sample[dsp.echo_write] = (int16_t)saturate(loop);
            dsp.echo_write = (dsp.echo_write + 1U) & DUB_ECHO_MASK;

            /* Spring tank after the delay, fed with siren + echo; the two
             * springs are cross-panned for width. */
            int32_t bus = (input >> 1) + ((wet[0] + wet[1]) >> 2);
            dsp.spring_hp = onepole(dsp.spring_hp, bus, DUB_SPRING_HP_Q15);
            int32_t tank_in = bus - dsp.spring_hp;
            int32_t s0 = spring_step(&springs[0], spring_length[0], tank_in);
            int32_t s1 = spring_step(&springs[1], spring_length[1], tank_in);
            int32_t spring[2] = {mul_q15_tz(s0 + (s1 >> 1) + (s0 >> 2), spring_mix),
                                 mul_q15_tz(s1 + (s0 >> 1) + (s1 >> 2), spring_mix)};

            for (unsigned k = 0; k < 2; ++k) {
                int32_t side[2];
                for (unsigned c = 0; c < 2; ++c) {
                    int32_t w = k ? wet[c] : (dsp.wet_last[c] + wet[c]) >> 1;
                    int32_t r = k ? spring[c] : (dsp.spring_last[c] + spring[c]) >> 1;
                    side[c] = tape(&tape_ch[c], (dry[k] >> 1) + w + r);
                }
                dsp.tape_write = (dsp.tape_write + 1U) & DUB_TAPE_MASK;
                uint32_t fill = scope_fill;
                if (fill < DUB_SCOPE_SAMPLES) {
                    scope_buffer[fill] = (int16_t)((side[0] + side[1]) >> 1);
                    scope_fill = fill + 1U;
                }
                int32_t left = (side[0] * 3) << 6, right = (side[1] * 3) << 6; /* 3/4 FS ceiling */
                out[0] = left; out[1] = right; out += 2;
                int32_t m = (left < 0 ? -left : left) | (right < 0 ? -right : right);
                if (m > peak) peak = m;
            }
            for (unsigned c = 0; c < 2; ++c) { dsp.wet_last[c] = wet[c]; dsp.spring_last[c] = spring[c]; }
        }
    }
    telemetry_pitch = (uint32_t)pitch_q8;
    uint32_t level = (uint32_t)(peak >> 8), old = telemetry_peak;
    telemetry_peak = level > old ? level : old - (old >> 4);
}

/* ---- Control task --------------------------------------------------------- */
static const struct dub_param_info info[DUB_PARAMS] = {
    {"PITCH", 36, 96}, {"DECAY", 0, 127}, {"RATE", 0, 127}, {"DEPTH", 0, 36},
    {"ECHO", 4, DUB_ECHO_MAX_MS / 10U}, {"FEEDBACK", 0, 100}, {"WARBLE", 0, 100},
    {"WAVE", 0, WAVES - 1}, {"LFO", 0, LFO_SHAPES - 1}, {"SPRING", 0, 100}, {"LFO MODE", 0, 1},
};
/* The classic: square siren, falling whoop, 3/8-ish echo, a bit of tape. */
static const uint8_t defaults[DUB_PARAMS] = {72, 80, 84, 12, 38, 80, 35, WAVE_SQUARE, LFO_DOWN, 40, 0};
static uint8_t patch[DUB_PARAMS];
static uint8_t key_stack[32];
static unsigned key_count, trigger_held, latched, latch_note, spiral_on, gate_on, last_note;
static uint32_t trigger_counter, kill_counter;

/* The note that is (or last was) sounding. After release the decay tail
 * keeps that pitch, with the LFO still running; it never falls back. */
static unsigned current_note(void)
{
    return key_count ? key_stack[key_count - 1U] : trigger_held ? patch[DUB_PITCH]
         : latch_note ? latch_note : last_note ? last_note : patch[DUB_PITCH];
}
static void recompute_gate(void)
{
    unsigned gate = key_count || trigger_held || (latched && latch_note);
    if (gate && !gate_on) ++trigger_counter;
    gate_on = gate;
    if (gate) {
        last_note = current_note();
        if (latched) latch_note = last_note;
    }
}
void dub_siren_init(void)
{
    /* DSP state and buffers start zeroed (static storage). The ISR may
     * already be running, so they are not reset here. */
    memcpy(patch, defaults, sizeof patch);
    key_count = trigger_held = latched = latch_note = spiral_on = gate_on = last_note = 0;
    dub_siren_commit();
}
const struct dub_param_info *dub_siren_param_info(unsigned param)
{
    return param < DUB_PARAMS ? &info[param] : NULL;
}
unsigned dub_siren_param(unsigned param) { return param < DUB_PARAMS ? patch[param] : 0; }
void dub_siren_param_edit(unsigned param, int delta)
{
    if (param >= DUB_PARAMS || !delta) return;
    int v = (int)patch[param] + delta;
    if (v < info[param].min) v = info[param].min;
    if (v > info[param].max) v = info[param].max;
    patch[param] = (uint8_t)v;
    if (param == DUB_PITCH) recompute_gate();
}
void dub_siren_param_cycle(unsigned param)
{
    if (param >= DUB_PARAMS) return;
    patch[param] = patch[param] >= info[param].max ? info[param].min : (uint8_t)(patch[param] + 1U);
}
void dub_siren_key(unsigned note, unsigned down)
{
    if (note > 127) return;
    unsigned out = 0;
    for (unsigned i = 0; i < key_count; ++i)
        if (key_stack[i] != note) key_stack[out++] = key_stack[i];
    key_count = out;
    if (down && key_count < sizeof key_stack) key_stack[key_count++] = (uint8_t)note;
    recompute_gate();
}
void dub_siren_trigger(unsigned down) { trigger_held = down != 0; recompute_gate(); }
void dub_siren_latch(unsigned on)
{
    latched = on != 0;
    latch_note = latched && gate_on ? current_note() : 0;
    recompute_gate();
}
unsigned dub_siren_latched(void) { return latched; }
void dub_siren_spiral(unsigned on) { spiral_on = on != 0; }
void dub_siren_kill(void)
{
    key_count = trigger_held = latched = latch_note = spiral_on = 0;
    recompute_gate();
    ++kill_counter;
}
unsigned dub_siren_gate(void) { return gate_on; }
unsigned dub_siren_pitch_q8(void) { return telemetry_pitch; }
unsigned dub_siren_peak(void) { return telemetry_peak; }
#ifdef FM1_HOST_TEST
/* Test-only: current echo delay (Q16 echo samples) to verify glide smoothness. */
int32_t dub_siren_test_echo_delay(void) { return dsp.echo_delay_q16; }
/* Test-only: left tape-stage delay (Q16 samples) to measure the warble. */
int32_t dub_siren_test_tape_delay(void) { return tape_ch[0].delay_q16; }
#endif
const int16_t *dub_siren_scope(void) { return scope_fill >= DUB_SCOPE_SAMPLES ? scope_buffer : NULL; }
void dub_siren_scope_arm(void) { scope_fill = 0; }

void dub_siren_commit(void)
{
    unsigned next = (published_index + 1U) & 1U;
    struct dub_audio_params *a = &published[next];
    unsigned warble = patch[DUB_WARBLE];
    a->pitch_q20 = (int32_t)(current_note() << 20);
    a->release_q28 = dub_decay_sample_q28[patch[DUB_DECAY]];
    a->depth_q20 = (int32_t)patch[DUB_DEPTH] << 20;
    a->spring_mix_q15 = (int32_t)(patch[DUB_SPRING] * 32768U / 100U); /* 100% = whole tank */
    a->lfo_increment = dub_lfo_increment[patch[DUB_RATE]];
    a->echo_delay_q16 = (int32_t)(patch[DUB_ECHO] * 10U * (DUB_ECHO_RATE * 65536U / 1000U));
    /* Echo tape always drifts a little (8 samples), more with WARBLE. */
    a->echo_wow_q16 = (int32_t)((8U + warble * 24U / 100U) << 16);
    /* FEEDBACK 100% = loop gain 1.1 before the loop filters (~0.93 per pass
     * for siren pitches): endless, saturating tails. SPIRAL pushes to 1.35
     * so the echo runs away hard. */
    a->feedback_q15 = (int32_t)(spiral_on ? 44237U : patch[DUB_FEEDBACK] * 36045U / 100U);
    /* WARBLE: depth of the cassette drift (delay swing in samples at full
     * random excursion; 100% = 300 samples wow, 6 samples flutter). */
    a->tape_wow_q16 = (int32_t)((warble * 300U << 16) / 100U);
    a->tape_flutter_q16 = (int32_t)((warble * 6U << 16) / 100U);
    /* Stereo randomness: +/-2 samples of drift per tape side, up to 8 with WARBLE. */
    a->tape_jitter_q16 = (int32_t)(((200U + warble * 6U) << 16) / 100U);
    a->wave = patch[DUB_WAVE];
    a->shape = patch[DUB_SHAPE];
    a->lfo_free = patch[DUB_LFO_FREE];
    a->gate = gate_on;
    a->trigger = trigger_counter;
    a->kill = kill_counter;
    __asm__ volatile("" ::: "memory"); /* complete before the ISR selects it */
    published_index = next;
}

/* ---- Display text (this firmware has no printf) ------------------------- */
static char *put_uint(char *out, unsigned v)
{
    char digits[10];
    unsigned n = 0;
    do { digits[n++] = (char)('0' + v % 10U); v /= 10U; } while (v && n < sizeof digits);
    while (n) *out++ = digits[--n];
    *out = 0;
    return out;
}
static char *put_text(char *out, const char *s)
{
    while (*s) *out++ = *s++;
    *out = 0;
    return out;
}
void dub_siren_param_text(unsigned param, char out[12])
{
    static const char *const waves[WAVES] = {"SQUARE", "SAW", "TRIANGLE", "SINE"};
    static const char *const shapes[LFO_SHAPES] = {"SQUARE", "TRIANGLE", "SINE", "RAMP UP", "RAMP DOWN", "RANDOM"};
    static const char names[] = "C C#D D#E F F#G G#A A#B ";
    out[0] = 0;
    if (param >= DUB_PARAMS) return;
    unsigned v = patch[param];
    if (param == DUB_WAVE) put_text(out, waves[v]);
    else if (param == DUB_SHAPE) put_text(out, shapes[v]);
    else if (param == DUB_SPRING && !v) put_text(out, "OFF");
    else if (param == DUB_LFO_FREE) put_text(out, v ? "FREE" : "RESTART");
    else if (param == DUB_PITCH) {
        char *p = out;
        *p++ = names[(v % 12U) * 2U];
        if (names[(v % 12U) * 2U + 1U] == '#') *p++ = '#';
        put_uint(p, v / 12U - 1U);
    } else if (param == DUB_DECAY) {
        uint32_t t = dub_decay_tenths[v];
        if (t < 10000U) put_text(put_uint(out, (t + 5U) / 10U), "MS");
        else {
            unsigned h = (t + 50U) / 100U; /* 10 ms units */
            char *p = put_uint(out, h / 100U);
            *p++ = '.';
            put_text(put_uint(p, (h / 10U) % 10U), "S");
        }
    } else if (param == DUB_RATE) {
        unsigned c = dub_lfo_centihz[v];
        char *p = put_uint(out, c / 100U);
        *p++ = '.';
        if (c < 1000U) { *p++ = (char)('0' + (c / 10U) % 10U); *p++ = (char)('0' + c % 10U); }
        else *p++ = (char)('0' + (c / 10U) % 10U);
        put_text(p, "HZ");
    } else if (param == DUB_DEPTH) put_text(put_uint(out, v), " ST");
    else if (param == DUB_ECHO) put_text(put_uint(out, v * 10U), "MS");
    else put_text(put_uint(out, v), "%");
}
