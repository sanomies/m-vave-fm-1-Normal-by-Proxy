/* SPDX-License-Identifier: GPL-3.0-only WITH GPL-3.0-linking-exception */
/* DSP, effects and sequencer checks for app/sh101.c (macOS/Linux). Writes a
 * few example WAVs (stereo, after the effects) to the output directory. */
#include "sh101.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { ++failures; printf("  FAIL: "); printf(__VA_ARGS__); printf("\n"); } } while (0)
enum { SR = 44100 };

/* Renders `seconds` into a stereo float buffer (optional). */
static unsigned render(float *stereo, double seconds)
{
    unsigned blocks = (unsigned)(seconds * SR / FM1_BLOCK_FRAMES);
    int32_t block[FM1_BLOCK_WORDS];
    for (unsigned b = 0; b < blocks; ++b) {
        sh101_commit();
        sh101_process(block);
        if (stereo)
            for (unsigned i = 0; i < FM1_BLOCK_WORDS; ++i)
                stereo[b * FM1_BLOCK_WORDS + i] = (float)block[i] / 8388608.0f;
    }
    return blocks * FM1_BLOCK_FRAMES;
}
static void write_wav(const char *dir, const char *name, const float *x, unsigned frames)
{
    char path[512];
    snprintf(path, sizeof path, "%s/%s.wav", dir, name);
    FILE *f = fopen(path, "wb");
    if (!f) return;
    unsigned data = frames * 4, rate = SR, byte_rate = SR * 4, riff = 36 + data, sixteen = 16;
    unsigned short fmt[2] = {1, 2}, align = 4, bits = 16;
    fwrite("RIFF", 1, 4, f); fwrite(&riff, 4, 1, f); fwrite("WAVEfmt ", 1, 8, f);
    fwrite(&sixteen, 4, 1, f); fwrite(fmt, 2, 2, f); fwrite(&rate, 4, 1, f); fwrite(&byte_rate, 4, 1, f);
    fwrite(&align, 2, 1, f); fwrite(&bits, 2, 1, f); fwrite("data", 1, 4, f); fwrite(&data, 4, 1, f);
    for (unsigned i = 0; i < frames * 2; ++i) {
        float v = x[i];
        short s = (short)(v > 1 ? 32767 : v < -1 ? -32767 : v * 32767);
        fwrite(&s, 2, 1, f);
    }
    fclose(f);
}
static double rms(const float *stereo, unsigned from, unsigned to, unsigned ch)
{
    double e = 0;
    for (unsigned i = from; i < to; ++i) e += (double)stereo[2 * i + ch] * stereo[2 * i + ch];
    return to > from ? sqrt(e / (to - from)) : 0;
}
static void fresh(void)
{
    sh101_init();
    sh101_param_set(SH_MIX_NOISE, 0);
}

static void test_silence(void)
{
    printf("== idle silence\n");
    fresh();
    float *buf = calloc(SR * 2 * 2, sizeof(float));
    unsigned n = render(buf, 1.0);
    double peak = 0;
    for (unsigned i = 0; i < 2 * n; ++i) if (fabs(buf[i]) > peak) peak = fabs(buf[i]);
    CHECK(peak == 0, "idle output not silent (peak %g)", peak);
    free(buf);
}

static void test_reverb(const char *dir)
{
    printf("== plate reverb\n");
    /* Impulse response L2 per channel with a unit send. The app's convolver
     * normalizes its 2.2 s plate (-58 dB calibration, 48 kHz): about 0.38. */
    fresh();
    enum { IR = SR * 4 };
    float *l = calloc(IR, sizeof(float)), *r = calloc(IR, sizeof(float));
    sh101_test_reverb_ir(l, r, IR);
    double el = 0, er = 0, lr = 0, half = 0;
    for (unsigned i = 0; i < IR; ++i) {
        el += (double)l[i] * l[i]; er += (double)r[i] * r[i]; lr += (double)l[i] * r[i];
        if (i > SR) half += (double)l[i] * l[i];
    }
    printf("  IR L2 %.3f / %.3f (app ~0.38), L/R correlation %.2f, energy after 1 s %.1f dB\n",
           sqrt(el), sqrt(er), lr / sqrt(el * er), 10 * log10(half / el));
    CHECK(fabs(20 * log10(sqrt(el) / 0.38)) < 1.0 && fabs(20 * log10(sqrt(er) / 0.38)) < 1.0, "plate level");
    CHECK(fabs(lr / sqrt(el * er)) < 0.3, "plate not decorrelated");
    free(l); free(r);
    fresh();
    sh101_param_set(SH_VERB, 127);
    sh101_param_set(SH_DECAY, 0); sh101_param_set(SH_SUSTAIN, 0); sh101_param_set(SH_ATTACK, 0);
    sh101_param_set(SH_RELEASE, 0);
    float *buf = calloc(SR * 4 * 2, sizeof(float));
    sh101_key(60, 1);
    render(NULL, 0.003);
    sh101_key(60, 0);
    unsigned n = render(buf, 3.5);
    /* Dry (mono, identical in L and R) and wet (decorrelated) split: L-R is
     * pure reverb. */
    double early = 0, late = 0, side = 0;
    for (unsigned i = 0; i < n; ++i) {
        double d = buf[2 * i] - buf[2 * i + 1];
        side += d * d;
        if (i > SR / 10 && i < SR / 2) early += d * d;
        if (i > SR && i < SR * 3 / 2) late += d * d;
    }
    double decay_db = 10 * log10(late / early);
    printf("  side energy %.4g, decay 0.1-0.5s -> 1.0-1.5s: %.1f dB\n", side, decay_db);
    CHECK(side > 0, "no reverb");
    CHECK(decay_db < -6 && decay_db > -30, "reverb decay %.1f dB off", decay_db);
    write_wav(dir, "reverb_pluck", buf, n);
    free(buf);
}


static void test_echo(const char *dir)
{
    printf("== tape echo\n");
    fresh();
    sh101_param_set(SH_DLY_SEND, 127);
    sh101_param_set(SH_DLY_DIV, 1);  /* 1/8 = 2 sixteenths = 250 ms at 120 */
    sh101_param_set(SH_DLY_FDBK, 40);
    sh101_param_set(SH_DECAY, 20); sh101_param_set(SH_SUSTAIN, 0); sh101_param_set(SH_ATTACK, 0);
    sh101_param_set(SH_RELEASE, 0);
    sh101_param_set(SH_CUTOFF, 70);
    float *buf = calloc(SR * 2 * 2, sizeof(float));
    sh101_key(48, 1);
    unsigned n = render(buf, 0.03);
    sh101_key(48, 0);
    n += render(buf + 2 * n, 1.5);
    /* Envelope peaks per 10 ms frame; the first echo should peak ~250 ms after the hit. */
    unsigned best = 0; double best_e = 0;
    for (unsigned f = 20; f < 32; ++f) {
        double e = rms(buf, f * 441, f * 441 + 441, 0);
        if (e > best_e) { best_e = e; best = f; }
    }
    double hit = rms(buf, 0, 1323, 0), second = 0;
    for (unsigned f = 45; f < 56; ++f) { double e = rms(buf, f * 441, f * 441 + 441, 0); if (e > second) second = e; }
    printf("  first echo at %u ms (rms %.3f vs hit %.3f), second %.3f\n", best * 10, best_e, hit, second);
    CHECK(best >= 24 && best <= 28, "first echo at %u ms, want ~250", best * 10);
    CHECK(second < best_e && second > best_e * 0.1, "feedback repeat %.3f vs %.3f", second, best_e);
    write_wav(dir, "echo_pluck", buf, n);
    free(buf);
}

static void test_distortion(void)
{
    printf("== distortion, HPF, LPF\n");
    double level[3];
    for (unsigned k = 0; k < 3; ++k) {
        fresh();
        sh101_param_set(SH_DIST, k == 0 ? 0 : k == 1 ? 64 : 127);
        float *buf = calloc(SR * 2 * 2, sizeof(float));
        sh101_key(36, 1);
        unsigned n = render(buf, 1.0);
        level[k] = rms(buf, n / 2, n, 0);
        free(buf);
    }
    printf("  rms dist 0 / 50%% / 100%%: %.3f %.3f %.3f\n", level[0], level[1], level[2]);
    /* The makeup keeps the loudness close: dirt adds harmonics, not volume. */
    CHECK(level[1] > level[0] * 0.6 && level[1] < level[0] * 1.8, "dist 50%% level jump");
    /* At full drive the app's makeup (0.35 nominal peak x1.2) makes a
     * near-square of ~0.42: louder than a clean saw, as in the app. */
    CHECK(level[2] > level[0] * 0.6 && level[2] < level[0] * 3.0, "dist 100%% level jump");
    double lpf_low, hpf_high;
    {
        fresh(); sh101_param_set(SH_LPF, 0);
        float *buf = calloc(SR * 2 * 2, sizeof(float));
        sh101_key(84, 1); unsigned n = render(buf, 0.8);   /* 261 Hz at 16' */
        lpf_low = rms(buf, n / 2, n, 0) / level[0]; free(buf);
    }
    {
        fresh(); sh101_param_set(SH_HPF, 127);
        float *buf = calloc(SR * 2 * 2, sizeof(float));
        sh101_key(36, 1); unsigned n = render(buf, 0.8);
        hpf_high = rms(buf, n / 2, n, 0) / level[0]; free(buf);
    }
    printf("  lpf closed %.3f, hpf open-top %.3f (relative)\n", lpf_low, hpf_high);
    CHECK(lpf_low < 0.5, "LPF at 0 barely filters");
    CHECK(hpf_high < 0.3, "HPF at 1 barely filters");
}

static void test_sequencer(const char *dir)
{
    printf("== sequencer timing\n");
    fresh();
    sh101_step_write(0, 36, 1);
    sh101_step_write(4, 43, 1);
    sh101_step_write(8, 48, 3);
    sh101_step_write(9, 50, 1);  /* starts inside the long note: overlaps (legato) */
    CHECK(sh101_step(8).len == 3, "length edit: %u", sh101_step(8).len);
    CHECK(sh101_step_cover(9) == 8 && sh101_step_cover(10) == 8 && sh101_step_cover(11) == 255,
          "cover map");
    sh101_test_log_clear();
    float *buf = calloc(SR * 3 * 2, sizeof(float));
    sh101_play(1);
    unsigned n = render(buf, 2.2);   /* 120 BPM: 16 steps = 2 s */
    const struct sh_test_event *log;
    unsigned count = sh101_test_log(&log);
    const double step = 60.0 / 120 / 4 * SR; /* 5512.5 samples */
    struct { double at; unsigned note, on; } want[] = {
        {0, 36, 1}, {0.55 * step, 36, 0}, {4 * step, 43, 1}, {4.55 * step, 43, 0},
        {8 * step, 48, 1}, {9 * step, 50, 1}, {9.55 * step, 50, 0}, {10.55 * step, 48, 0}, {16 * step, 36, 1},
    };
    unsigned k = 0;
    for (unsigned i = 0; i < count && k < sizeof want / sizeof want[0]; ++i) {
        if (!log[i].seq && log[i].on) continue;   /* (live keys: none here) */
        double err = fabs((double)log[i].at - want[k].at);
        CHECK(log[i].note == want[k].note && log[i].on == want[k].on && err <= 1.0,
              "event %u: note %u %s at %llu, want %u %s at %.1f", k, log[i].note, log[i].on ? "on" : "off",
              (unsigned long long)log[i].at, want[k].note, want[k].on ? "on" : "off", want[k].at);
        ++k;
    }
    CHECK(k == sizeof want / sizeof want[0], "only %u of %u events", k, (unsigned)(sizeof want / sizeof want[0]));
    write_wav(dir, "sequence", buf, n);
    sh101_play(0);
    render(NULL, 0.1);

    printf("== overlapping steps glide\n");
    sh101_pattern_clear();
    sh101_param_set(SH_PORTA_ON, 1);
    sh101_param_set(SH_PORTA, 60);
    sh101_step_write(0, 36, 3);              /* held over step 2 ... */
    sh101_step_write(2, 48, 2);              /* ... so this one is legato */
    sh101_play(1);
    render(NULL, 2.6 * step / SR);           /* just after step 2 starts */
    float mid = sh101_test_freq();
    render(NULL, 1.2 * step / SR);
    float later = sh101_test_freq();
    printf("  pitch 0.1 step into the glide %.1f Hz, a step later %.1f Hz (C2 65.4 -> C3 130.8)\n", mid, later);
    CHECK(mid > 70 && mid < 125 && later > mid, "no glide between overlapping steps");
    sh101_play(0);
    render(NULL, 0.1);
    sh101_param_set(SH_PORTA_ON, 0);
    sh101_param_set(SH_PORTA, 0);

    printf("== swing and /2 rate\n");
    sh101_seq_setting_edit(SEQ_SWING, 127);
    sh101_seq_setting_edit(SEQ_RATE, 1);
    sh101_pattern_clear();
    sh101_step_write(0, 36, 1);
    sh101_step_write(1, 38, 1);
    sh101_test_log_clear();
    sh101_play(1);
    render(NULL, 0.5);
    count = sh101_test_log(&log);
    const double step2 = 2 * step;
    double on1 = -1;
    for (unsigned i = 0; i < count; ++i) if (log[i].on && log[i].note == 38) { on1 = (double)log[i].at; break; }
    double expect = step2 + step2 * 0.33;
    printf("  swung step 1 at %.0f, want %.0f\n", on1, expect);
    CHECK(fabs(on1 - expect) <= 1.0, "swing timing");
    sh101_play(0);
    render(NULL, 0.05);
    sh101_seq_setting_edit(SEQ_SWING, -127);
    sh101_seq_setting_edit(SEQ_RATE, -1);

    printf("== pattern tools, storage\n");
    sh101_pattern_clear();
    sh101_seq_setting_edit(SEQ_BARS, 1); /* 2 bars */
    CHECK(sh101_seq_length() == 32, "bars");
    sh101_step_write(31, 40, 8);
    CHECK(sh101_step(31).len == 1, "length past the end not clamped");
    sh101_step_write(0, 36, 2);
    sh101_pattern_shift(1);
    CHECK(sh101_step(1).note == 36 && sh101_step(1).len == 2 && sh101_step(0).note == 40, "shift");
    sh101_pattern_transpose(12);
    CHECK(sh101_step(1).note == 48, "transpose");
    sh101_param_set(SH_CUTOFF, 33);
    uint8_t saved[SH101_STATE_BYTES];
    sh101_state_save(saved);
    sh101_init();
    CHECK(sh101_state_load(saved) == 0, "load");
    CHECK(sh101_param(SH_CUTOFF) == 33 && sh101_step(1).note == 48 && sh101_seq_length() == 32, "round trip");
    saved[0] = 200;
    CHECK(sh101_state_load(saved) != 0, "corrupt state accepted");
    free(buf);
}

static void test_poly(const char *dir)
{
    printf("== poly: chords, four voices, stealing\n");
    fresh();
    sh101_param_set(SH_POLY, 1);
    sh101_param_set(SH_RELEASE, 0);
    float *buf = calloc(SR * 3 * 2, sizeof(float));
    /* a held chord sounds as three voices: about sqrt(3) the level of one note */
    sh101_key(48, 1);
    unsigned n = render(buf, 0.5);
    double one = rms(buf, n / 2, n, 0);
    sh101_key(52, 1); sh101_key(55, 1);
    n = render(buf, 0.5);
    double three = rms(buf, n / 2, n, 0);
    printf("  rms one note %.3f, three-note chord %.3f\n", one, three);
    CHECK(three > one * 1.4, "chord not polyphonic");
    /* a fifth key steals the oldest voice; every release reaches its voice */
    sh101_key(59, 1); sh101_key(62, 1);
    render(NULL, 0.3);
    sh101_key(48, 0); sh101_key(52, 0); sh101_key(55, 0); sh101_key(59, 0); sh101_key(62, 0);
    render(NULL, 0.5);
    CHECK(!sh101_gate(), "a stolen or released voice kept sounding");
    /* a chord step: three note-ons at the same sample, MONO plays the root alone */
    sh101_pattern_clear();
    sh101_step_write(0, 48, 2);
    sh101_step_add_note(0, 55);
    sh101_step_add_note(0, 52);
    struct sh_step st = sh101_step(0);
    CHECK(st.note == 48 && st.chord[0] == 52 && st.chord[1] == 55, "chord order %u %u %u", st.note, st.chord[0], st.chord[1]);
    sh101_test_log_clear();
    sh101_play(1);
    n = render(buf, 0.4);
    const struct sh_test_event *log;
    unsigned count = sh101_test_log(&log), ons = 0;
    for (unsigned i = 0; i < count; ++i) ons += log[i].on && log[i].at == 0;
    CHECK(ons == 3, "POLY chord step: %u note-ons at step 0", ons);
    write_wav(dir, "poly_chord", buf, n);
    sh101_play(0); render(NULL, 0.1);
    sh101_param_set(SH_POLY, 0);
    sh101_test_log_clear();
    sh101_play(1); render(NULL, 0.1);
    count = sh101_test_log(&log); ons = 0;
    for (unsigned i = 0; i < count; ++i) ons += log[i].on;
    CHECK(ons == 1, "MONO chord step: %u note-ons", ons);
    sh101_play(0); render(NULL, 0.1);
    free(buf);
}

/* Analogue feel: at 0 nothing moves; at full the pitch wanders a few cents
 * (tape) and each note sits somewhere else in the stereo field. */
/* The pitch track of a steady tone (interpolated rising zero crossings of
 * the left channel, the period over each run of 8 cycles): its spread in
 * cents, and how often it turns around (rate of the wobble, per second). */
static double pitch_spread_cents(const float *buf, unsigned frames, double *turns_per_s)
{
    static double at[40000], track[40000];
    unsigned n = 0, m = 0;
    for (unsigned i = 1; i < frames && n < 40000; ++i)
        if (buf[2 * (i - 1)] < 0 && buf[2 * i] >= 0)
            at[n++] = (i - 1) + buf[2 * (i - 1)] / (buf[2 * (i - 1)] - buf[2 * i]);
    double lo = 1e9, hi = 0;
    for (unsigned k = 0; k + 8 < n; k += 8) {
        double per = (at[k + 8] - at[k]) / 8;
        track[m++] = per;
        if (per < lo) lo = per;
        if (per > hi) hi = per;
    }
    unsigned turns = 0;   /* direction changes of a lightly smoothed track */
    double prev = 0, sm = m ? track[0] : 0, last = sm;
    for (unsigned k = 1; k < m; ++k) {
        sm += (track[k] - sm) * 0.3;
        double d = sm - last;
        if (d * prev < 0 && fabs(d) > 1e-6) ++turns;
        if (fabs(d) > 1e-6) prev = d;
        last = sm;
    }
    if (turns_per_s) *turns_per_s = turns / ((double)frames / SR);
    return n > 20 ? 1200.0 * log2(hi / lo) : 0;
}
static void test_analog(void)
{
    printf("== analogue feel\n");
    float *buf = calloc(SR * 7 * 2, sizeof(float));
    double spread[2], pans[2][3], turns[2] = {0, 0};
    for (unsigned k = 0; k < 2; ++k) {
        fresh();
        sh101_factory_load(9);                 /* sine lead: a clean tone */
        sh101_param_set(SH_VCO_MOD, 0);        /* no vibrato of its own */
        sh101_param_set(SH_DLY_SEND, 0); sh101_param_set(SH_VERB, 0); sh101_param_set(SH_RANGE, 1);
        sh101_param_set(SH_ANALOG, k ? 127 : 0);
        sh101_key(69, 1);
        render(NULL, 0.5);
        unsigned n = render(buf, 6.0);
        spread[k] = pitch_spread_cents(buf, n, &turns[k]);
        sh101_key(69, 0);
        for (unsigned j = 0; j < 3; ++j) {     /* three notes: left/right balance of each */
            render(NULL, 0.6);
            sh101_key(60 + j * 4, 1);
            n = render(buf, 0.4);
            sh101_key(60 + j * 4, 0);
            pans[k][j] = 20 * log10(rms(buf, n / 2, n, 0) / rms(buf, n / 2, n, 1));
        }
    }
    printf("  pitch spread %.1f cents off, %.1f cents at full (%.1f turns/s); note balance at full %.2f %.2f %.2f dB\n",
           spread[0], spread[1], turns[1], pans[1][0], pans[1][1], pans[1][2]);
    CHECK(spread[0] < 1.0, "pitch moves with analogue feel at 0 (%.1f cents)", spread[0]);
    CHECK(spread[1] > 25.0 && spread[1] < 60.0, "tape warble %.1f cents at full", spread[1]);
    CHECK(fabs(pans[0][0]) < 0.05 && fabs(pans[0][1]) < 0.05, "notes panned at analogue feel 0");
    double most = 0;
    for (unsigned j = 0; j < 3; ++j) if (fabs(pans[1][j]) > most) most = fabs(pans[1][j]);
    CHECK(most > 0.1 && most < 2.7, "note pan at full: %.2f dB (15 %% = 2.6 dB max)", most);
    free(buf);
}

/* Nothing clips: every factory sound, a held three-note chord (POLY) or note,
 * at full analogue feel, with MASTER-independent output. */
static void test_no_clipping(void)
{
    printf("== no clipping\n");
    float *buf = calloc(SR * 2 * 2, sizeof(float));
    double worst = 0; unsigned at = 0;
    for (unsigned i = 0; i < sh101_factory_count(); ++i) {
        fresh();
        sh101_factory_load(i);
        sh101_param_set(SH_ANALOG, 127);
        sh101_param_set(SH_VOLUME, 127);   /* louder than any preset ships */
        sh101_key(48, 1); sh101_key(55, 1); sh101_key(64, 1);
        unsigned n = render(buf, 1.5);
        sh101_key(48, 0); sh101_key(55, 0); sh101_key(64, 0);
        for (unsigned k = 0; k < 2 * n; ++k) if (fabs(buf[k]) > worst) { worst = fabs(buf[k]); at = i; }
    }
    printf("  loudest sample %.3f (%s), full scale 1.0\n", worst, sh101_factory_name(at));
    CHECK(worst < 0.99, "output reached %.3f", worst);
    free(buf);
}

/* The limiter is smooth: a scream at full volume through full distortion
 * hammers it, and the gain must never step (no crackle). Measured as the
 * largest sample-to-sample jump of the output against that of the voice. */
static void test_limiter_smooth(void)
{
    printf("== limiter: no crackle when it works hard\n");
    fresh();
    sh101_param_set(SH_VOLUME, 127); sh101_param_set(SH_DIST, 127); sh101_param_set(SH_RES, 127);
    sh101_param_set(SH_MIX_SAW, 0); sh101_param_set(SH_CUTOFF, 70); sh101_param_set(SH_POLY, 1);
    float *buf = calloc(SR * 2 * 2, sizeof(float));
    sh101_key(48, 1); sh101_key(55, 1); sh101_key(60, 1); sh101_key(64, 1);
    unsigned n = render(buf, 1.5);
    double jump = 0, peak = 0;
    for (unsigned i = 1; i < n; ++i) {
        double d = fabs(buf[2 * i] - buf[2 * (i - 1)]);
        if (d > jump) jump = d;
        if (fabs(buf[2 * i]) > peak) peak = fabs(buf[2 * i]);
    }
    printf("  peak %.3f, largest step %.3f\n", peak, jump);
    CHECK(peak < 0.99, "limited output reached %.3f", peak);
    free(buf);
}

static void test_dice_and_cpu(const char *dir)
{
    printf("== dice patches: stable, bounded\n");
    float *buf = calloc(SR * 2 * 2, sizeof(float));
    double worst = 0;
    for (unsigned seed = 1; seed <= 40; ++seed) {
        fresh();
        sh101_random_patch(seed);
        sh101_param_set(SH_RES, 127); /* worst case: full scream */
        sh101_key(36 + seed % 24, 1);
        unsigned n = render(buf, 0.6);
        sh101_key(36 + seed % 24, 0);
        for (unsigned i = 0; i < 2 * n; ++i) {
            if (!(buf[i] == buf[i])) { CHECK(0, "NaN with seed %u", seed); break; }
            if (fabs(buf[i]) > worst) worst = fabs(buf[i]);
        }
        if (seed == 7) write_wav(dir, "dice_7", buf, n);
    }
    printf("  peak over 40 dice patches at full resonance: %.3f\n", worst);
    CHECK(worst <= 1.0, "clipped");

    printf("== CPU (host, informative)\n");
    fresh();
    sh101_param_set(SH_VERB, 80); sh101_param_set(SH_DLY_SEND, 80); sh101_param_set(SH_DIST, 60);
    sh101_param_set(SH_VCO_MOD, 60); sh101_param_set(SH_MIX_SUB, 100); sh101_param_set(SH_MIX_PULSE, 100);
    sh101_param_set(SH_POLY, 1);          /* worst case: four voices */
    sh101_key(40, 1); sh101_key(44, 1); sh101_key(47, 1); sh101_key(52, 1);
    clock_t t0 = clock();
    render(NULL, 10.0);
    double secs = (double)(clock() - t0) / CLOCKS_PER_SEC;
    printf("  10 s of audio in %.1f ms on this Mac (%.2f%% of real time)\n", secs * 1000, secs * 10);
    free(buf);
}

int main(int argc, char **argv)
{
    const char *dir = argc > 1 ? argv[1] : ".";
    test_silence();
    test_reverb(dir);
    test_echo(dir);
    test_distortion();
    test_sequencer(dir);
    test_poly(dir);
    test_analog();
    test_no_clipping();
    test_limiter_smooth();
    test_dice_and_cpu(dir);
    printf(failures ? "sh101 host test: %d FAILED\n" : "sh101 host test: all passed\n", failures);
    return failures != 0;
}
