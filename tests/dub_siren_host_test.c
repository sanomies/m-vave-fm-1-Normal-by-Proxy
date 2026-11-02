/* SPDX-License-Identifier: GPL-3.0-only WITH GPL-3.0-linking-exception */
/* Host test for app/dub_siren.c: numeric invariants plus WAV renders.
 * Build with tests/run_host_tests.sh. */
#include "dub_siren.h"
int32_t dub_siren_test_echo_delay(void);
int32_t dub_siren_test_tape_delay(void);
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define RATE FM1_SAMPLE_RATE
static int failures;
static const char *dir;
#define CHECK(cond, ...) do { if (!(cond)) { ++failures; printf("FAIL: "); printf(__VA_ARGS__); printf("\n"); } } while (0)

struct take { float *pcm; size_t frames, capacity; double peak, sum; };

static void run(struct take *t, double seconds)
{
    unsigned blocks = (unsigned)(seconds * RATE / FM1_BLOCK_FRAMES);
    for (unsigned b = 0; b < blocks; ++b) {
        int32_t out[FM1_BLOCK_WORDS];
        for (unsigned i = 0; i < FM1_BLOCK_WORDS; ++i) out[i] = 0x55555555; /* must be overwritten */
        dub_siren_commit();
        dub_siren_process(out);
        if (t->frames + FM1_BLOCK_FRAMES > t->capacity) {
            t->capacity = t->capacity ? t->capacity * 2 : RATE * 8;
            t->pcm = realloc(t->pcm, t->capacity * 2 * sizeof *t->pcm);
        }
        for (unsigned i = 0; i < FM1_BLOCK_WORDS; ++i) {
            double v = out[i] / 8388608.0;
            t->pcm[t->frames * 2 + i] = (float)v;
            if (fabs(v) > t->peak) t->peak = fabs(v);
            t->sum += v;
        }
        t->frames += FM1_BLOCK_FRAMES;
    }
}
static double rms(const struct take *t, double from, double to)
{
    size_t a = (size_t)(from * RATE), b = (size_t)(to * RATE);
    if (b > t->frames) b = t->frames;
    double e = 0; for (size_t i = a; i < b; ++i) e += t->pcm[i * 2] * t->pcm[i * 2];
    return b > a ? sqrt(e / (double)(b - a)) : 0;
}
/* Interpolated zero-crossing frequency over [from, to). */
static double hz(const struct take *t, double from, double to)
{
    size_t a = (size_t)(from * RATE), b = (size_t)(to * RATE);
    double first = -1, last = -1; unsigned n = 0;
    for (size_t i = a + 1; i < b; ++i) {
        float p = t->pcm[(i - 1) * 2], q = t->pcm[i * 2];
        if (p < 0 && q >= 0) { double x = (double)(i - 1) + p / (p - q); if (first < 0) first = x; last = x; ++n; }
    }
    return n > 1 ? (n - 1) / ((last - first) / RATE) : 0;
}
static void wav(const char *name, const struct take *t)
{
    char path[512]; snprintf(path, sizeof path, "%s/%s.wav", dir, name);
    FILE *f = fopen(path, "wb");
    if (!f) return;
    uint32_t data = (uint32_t)(t->frames * 4), u32; uint16_t u16;
    fwrite("RIFF", 1, 4, f); u32 = 36 + data; fwrite(&u32, 4, 1, f); fwrite("WAVEfmt ", 1, 8, f);
    u32 = 16; fwrite(&u32, 4, 1, f); u16 = 1; fwrite(&u16, 2, 1, f); u16 = 2; fwrite(&u16, 2, 1, f);
    u32 = RATE; fwrite(&u32, 4, 1, f); u32 = RATE * 4; fwrite(&u32, 4, 1, f);
    u16 = 4; fwrite(&u16, 2, 1, f); u16 = 16; fwrite(&u16, 2, 1, f);
    fwrite("data", 1, 4, f); fwrite(&data, 4, 1, f);
    for (size_t i = 0; i < t->frames * 2; ++i) {
        double v = t->pcm[i]; v = v > 1 ? 1 : v < -1 ? -1 : v;
        int16_t s = (int16_t)lrint(v * 32767); fwrite(&s, 2, 1, f);
    }
    fclose(f);
}
static void set(unsigned param, int value) { dub_siren_param_edit(param, -1000); dub_siren_param_edit(param, value - (int)dub_siren_param(param)); }
static void reset(void) { dub_siren_init(); dub_siren_kill(); struct take t = {0}; run(&t, 0.01); free(t.pcm); }

int main(int argc, char **argv)
{
    dir = argc > 1 ? argv[1] : ".";

    /* 1. Clean pitch: sine, no LFO, no warble -> A4 = 440 Hz exactly. */
    {
        struct take t = {0};
        reset();
        set(DUB_WAVE, 3); set(DUB_DEPTH, 0); set(DUB_WARBLE, 0); set(DUB_SPRING, 0); set(DUB_FEEDBACK, 0);
        set(DUB_ECHO, 74);
        dub_siren_key(69, 1); run(&t, 1.0);
        double f = hz(&t, 0.05, 0.7); /* dry only: before the first repeat */
        printf("A4, no warble: %.3f Hz\n", f);
        CHECK(fabs(f - 440.0) < 0.05, "A4 measured %.3f Hz", f);

        /* 2. Full warble: the tape stage's pitch must wander but stay centred.
         *    Measured from the delay trajectory itself (pitch = 1 - delay
         *    speed), since gritty waves defeat zero-crossing estimates. */
        set(DUB_WARBLE, 100);
        double lo = 1e9, hi = -1e9, sum = 0, prev = dub_siren_test_tape_delay() / 65536.0;
        unsigned n = 0;
        for (unsigned b = 0; b < (unsigned)(6.0 * RATE / FM1_BLOCK_FRAMES); ++b) {
            run(&t, FM1_BLOCK_FRAMES / (double)RATE);
            double d = dub_siren_test_tape_delay() / 65536.0;
            double cents = 1200 * log2(1.0 - (d - prev) / FM1_BLOCK_FRAMES);
            prev = d;
            if (b < 200) continue; /* let the drift settle */
            if (cents < lo) lo = cents;
            if (cents > hi) hi = cents;
            sum += cents; ++n;
        }
        printf("warble 100%%: pitch drifts %+.0f..%+.0f cents (%.0f p-p), mean %+.2f\n", lo, hi, hi - lo, sum / n);
        CHECK(fabs(sum / n) < 2.0, "warble shifted average pitch (%+.2f cents)", sum / n);
        CHECK(hi - lo > 20, "warble too subtle (%.1f cents)", hi - lo);
        CHECK(hi - lo < 160, "warble too wild (%.1f cents)", hi - lo);
        dub_siren_key(69, 0); run(&t, 1.0);
        wav("warble_demo", &t);
        free(t.pcm);
    }

    /* 2b. Release keeps the pitch: hold C4 (PITCH is C5), release, and the
     *     decay tail must stay at C4, never jump to PITCH. LFO keeps running. */
    {
        struct take t = {0};
        reset();
        set(DUB_WAVE, 3); set(DUB_DEPTH, 0); set(DUB_WARBLE, 0); set(DUB_SPRING, 0);
        set(DUB_FEEDBACK, 0); set(DUB_ECHO, 74); set(DUB_DECAY, 110);
        dub_siren_key(60, 1); run(&t, 0.3); dub_siren_key(60, 0); run(&t, 0.4);
        double held = hz(&t, 0.05, 0.28), tail = hz(&t, 0.32, 0.68);
        printf("release: held %.2f Hz, decay tail %.2f Hz (C4 = 261.63)\n", held, tail);
        CHECK(fabs(tail - 261.63) < 0.5, "pitch changed on release (%.2f Hz)", tail);
        free(t.pcm);

        struct take u = {0};
        reset();
        set(DUB_WARBLE, 0); set(DUB_SPRING, 0); set(DUB_FEEDBACK, 0); set(DUB_ECHO, 74);
        set(DUB_DECAY, 110); set(DUB_DEPTH, 12); set(DUB_SHAPE, 1); set(DUB_RATE, 100);
        dub_siren_key(60, 1); run(&u, 0.3); dub_siren_key(60, 0); run(&u, 0.4);
        double lo = 1e9, hi = 0;
        for (double s0 = 0.32; s0 < 0.66; s0 += 0.04) { double x = hz(&u, s0, s0 + 0.04); if (x < lo) lo = x; if (x > hi) hi = x; }
        printf("release with LFO: tail sweeps %.0f..%.0f Hz\n", lo, hi);
        CHECK(hi > lo * 1.3 && lo > 250 && hi < 560, "LFO not modulating the tail around C4 (%.0f..%.0f)", lo, hi);
        free(u.pcm);
    }

    /* 3. Default sound: one 2 s blast, then let the echo ring. */
    clock_t cpu = clock(); size_t blocks = 0;
    {
        struct take t = {0};
        reset();
        dub_siren_trigger(1); run(&t, 2.0); dub_siren_trigger(0); run(&t, 12.0);
        blocks += t.frames / FM1_BLOCK_FRAMES;
        double held = rms(&t, 0.5, 2.0), tail2 = rms(&t, 3.5, 4.0), tail10 = rms(&t, 13.0, 14.0);
        double dc = t.sum / (double)(t.frames * 2);
        printf("default: peak %.3f held %.3f  +1.5 s %.3f  +11 s %.4f  dc %+.4f\n", t.peak, held, tail2, tail10, dc);
        CHECK(t.peak <= 0.76, "peak %.3f over the 3/4 ceiling", t.peak);
        CHECK(fabs(dc) < 0.01, "DC %.4f", dc);
        CHECK(tail2 > held * 0.25, "echo not echoy enough (%.3f vs %.3f)", tail2, held);
        CHECK(tail10 < held * 0.05, "default feedback never decays");
        wav("default_blast", &t);
        free(t.pcm);
    }
    /* 4. Every wave x LFO shape: in range, audible. */
    for (unsigned w = 0; w < 4; ++w)
        for (unsigned s = 0; s < 6; ++s) {
            struct take t = {0};
            reset(); set(DUB_WAVE, (int)w); set(DUB_SHAPE, (int)s);
            dub_siren_key(60 + w * 5, 1); run(&t, 1.0); dub_siren_key(60 + w * 5, 0); run(&t, 2.0);
            blocks += t.frames / FM1_BLOCK_FRAMES;
            char v1[12], v2[12]; dub_siren_param_text(DUB_WAVE, v1); dub_siren_param_text(DUB_SHAPE, v2);
            CHECK(t.peak <= 0.76 && rms(&t, 0.2, 1.0) > 0.03, "%s/%s peak %.3f rms %.3f", v1, v2, t.peak, rms(&t, 0.2, 1.0));
            if (s == 4 || (w == 0 && s == 0) || (w == 3 && s == 5)) {
                char name[64]; snprintf(name, sizeof name, "wave_%s_lfo_%s", v1, v2);
                for (char *c = name; *c; ++c) if (*c == ' ') *c = '_';
                wav(name, &t);
            }
            free(t.pcm);
        }
    cpu = clock() - cpu;
    printf("host DSP cost: %.2f us per 128-frame block (budget 2902 us)\n",
           1e6 * (double)cpu / CLOCKS_PER_SEC / (double)blocks);

    /* 5. FEEDBACK 100%: near-endless but bounded. */
    {
        struct take t = {0};
        reset(); set(DUB_FEEDBACK, 100); set(DUB_ECHO, 60);
        dub_siren_trigger(1); run(&t, 0.5); dub_siren_trigger(0); run(&t, 20.0);
        printf("feedback 100%%: rms at 10 s %.3f, at 20 s %.3f, peak %.3f\n", rms(&t, 10, 10.5), rms(&t, 20, 20.5), t.peak);
        CHECK(rms(&t, 10, 10.5) > 0.01, "100%% feedback died too fast");
        CHECK(t.peak <= 0.76, "100%% feedback exceeded the ceiling");
        free(t.pcm);
    }
    /* 5b. Spring: a short blast with no echo leaves a decaying metallic
     *     tail (before the single echo repeat arrives); off = silence. */
    {
        double tail_on = 0, tail_late = 0, tail_off = 0, tail_full = 0, held = 0;
        static const int level_of[3] = {0, 40, 100};
        for (unsigned on = 0; on < 3; ++on) {
            struct take t = {0};
            reset(); set(DUB_SPRING, level_of[on]); set(DUB_FEEDBACK, 0); set(DUB_ECHO, 74);
            set(DUB_DECAY, 0); set(DUB_WARBLE, 0);
            dub_siren_trigger(1); run(&t, 0.15); dub_siren_trigger(0); run(&t, 0.6);
            if (on == 1) {
                held = rms(&t, 0.05, 0.15);
                tail_on = rms(&t, 0.20, 0.30); tail_late = rms(&t, 0.55, 0.65);
                wav("spring_blast", &t);
            } else if (on == 2) tail_full = rms(&t, 0.20, 0.30);
            else tail_off = rms(&t, 0.20, 0.30);
            CHECK(t.peak <= 0.76, "spring %u exceeded the ceiling", on);
            free(t.pcm);
        }
        double level = 20 * log10(tail_on / held);
        printf("spring: tail %.1f dB vs siren, decays %.1f dB in 0.35 s, off %.6f\n",
               level, 20 * log10(tail_late / tail_on), tail_off);
        CHECK(tail_off < 1e-4, "spring off still rings (%.5f)", tail_off);
        CHECK(level > -30 && level < -8, "spring level %.1f dB is not 'a bit'", level);
        CHECK(tail_late < tail_on * 0.8, "spring tail does not decay");
        printf("spring 100%%: %+.1f dB vs 40%%\n", 20 * log10(tail_full / tail_on));
        CHECK(tail_full > tail_on * 1.8, "SPRING level does not scale");
    }

    /* 5c. Stereo: L and R decorrelated but clearly related, balanced, and
     *     safe in mono (the sum loses less than ~1 dB). */
    {
        struct take t = {0};
        reset();
        dub_siren_trigger(1); run(&t, 2.0); dub_siren_trigger(0); run(&t, 3.0);
        double ll = 0, rr = 0, lr = 0, mono = 0;
        for (size_t i = (size_t)(0.5 * RATE); i < t.frames; ++i) {
            double l = t.pcm[i * 2], r = t.pcm[i * 2 + 1];
            ll += l * l; rr += r * r; lr += l * r; mono += (l + r) * (l + r) / 4;
        }
        double corr = lr / sqrt(ll * rr), balance = 10 * log10(ll / rr), loss = 10 * log10(mono / ((ll + rr) / 2));
        printf("stereo: correlation %.3f, L/R balance %+.2f dB, mono sum %+.2f dB\n", corr, balance, loss);
        CHECK(corr < 0.99, "no stereo field (correlation %.3f)", corr);
        CHECK(corr > 0.6, "channels unrelated (correlation %.3f)", corr);
        CHECK(fabs(balance) < 1.0, "image leans to one side (%+.2f dB)", balance);
        CHECK(loss > -1.2, "mono sum loses %.2f dB", loss);
        wav("stereo_default", &t);
        free(t.pcm);
    }

    /* 5d. Echo time glides like tape: turning ECHO one detent every ~61 ms
     *     bends the echo pitch, but without a kick per detent. */
    {
        reset(); set(DUB_WARBLE, 0); set(DUB_ECHO, 30);
        int32_t o[FM1_BLOCK_WORDS]; double prev_delay = 0, prev_cents = 0, worst = 0, peak = 0;
        for (unsigned b = 0; b < 1400; ++b) {
            double secs = b * 128 / 44100.0;
            if (secs > 1.0 && secs < 2.0 && b % 21 == 0) dub_siren_param_edit(DUB_ECHO, 1);
            dub_siren_commit(); dub_siren_process(o);
            double d = dub_siren_test_echo_delay() / 65536.0;
            if (b > 300) {
                double cents = 1200 * log2(1.0 - (d - prev_delay) / 64.0);
                if (fabs(cents) > peak) peak = fabs(cents);
                if (b > 301 && fabs(cents - prev_cents) > worst) worst = fabs(cents - prev_cents);
                prev_cents = cents;
            }
            prev_delay = d;
        }
        printf("echo glide: bend up to %.0f cents, worst kick %.2f cents per block\n", peak, worst);
        CHECK(peak > 100, "turning ECHO no longer bends the echo");
        CHECK(worst < 10, "echo glide is choppy (kick %.1f cents per block)", worst);
    }

    /* 6. SPIRAL runs away, stays bounded; HOME kill silences at once. */
    {
        struct take t = {0};
        reset();
        dub_siren_key(72, 1); run(&t, 0.3); dub_siren_key(72, 0);
        dub_siren_spiral(1); run(&t, 6.0); dub_siren_spiral(0); run(&t, 2.0);
        printf("spiral: rms at 6 s %.3f, peak %.3f\n", rms(&t, 5.5, 6.3), t.peak);
        CHECK(rms(&t, 5.5, 6.3) > 0.05, "spiral did not run away");
        CHECK(t.peak <= 0.76, "spiral exceeded the ceiling");
        dub_siren_kill(); run(&t, 0.3);
        CHECK(rms(&t, 8.35, 8.6) < 1e-6, "kill left sound");
        wav("spiral_then_kill", &t);
        free(t.pcm);
    }
    /* 7. Latch. */
    {
        struct take t = {0};
        reset(); set(DUB_FEEDBACK, 0); set(DUB_DECAY, 20);
        dub_siren_latch(1); dub_siren_key(60, 1); run(&t, 0.2); dub_siren_key(60, 0); run(&t, 1.0);
        CHECK(dub_siren_gate() && rms(&t, 0.8, 1.2) > 0.05, "latch did not hold");
        dub_siren_latch(0); run(&t, 3.0);
        CHECK(!dub_siren_gate() && rms(&t, 3.8, 4.2) < 1e-4, "unlatch did not release (%.5f)", rms(&t, 3.8, 4.2));
        free(t.pcm);
    }
    /* 8. Display text never exceeds 11 characters. */
    for (unsigned p = 0; p < DUB_PARAMS; ++p) {
        const struct dub_param_info *info = dub_siren_param_info(p);
        for (unsigned v = info->min; v <= info->max; ++v) {
            char text[32]; set(p, (int)v); dub_siren_param_text(p, text);
            CHECK(strlen(text) <= 11, "%s text too long: %s", info->name, text);
        }
    }
    printf(failures ? "\n%d FAILURE(S)\n" : "\nALL DSP TESTS PASSED\n", failures);
    return failures != 0;
}
