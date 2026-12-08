/* SPDX-License-Identifier: GPL-3.0-only WITH GPL-3.0-linking-exception */
/* Accuracy test: the firmware voice against the ORIGINAL normalbyproxy
 * worklet. tools/ref_render.mjs renders each scenario from the app's own
 * sh101.worklet.ts and writes scenarios.txt; this replays the same patch and
 * notes through sh101.c and compares the voice outputs (before effects).
 *
 *   sh101_ref_test <reference dir> <output dir>
 *
 * Writes <name>_ref.wav / <name>_fm1.wav side by side for listening. */
#include "sh101.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { ++failures; printf("  FAIL: "); printf(__VA_ARGS__); printf("\n"); } } while (0)

struct field { const char *name; int param; char kind; }; /* c = 0..1, i = int, b = bool */
static const struct field fields[] = {
    {"volume", SH_VOLUME, 'c'}, {"portamento", SH_PORTA, 'c'}, {"portaMode", SH_PORTA_ON, 'm'},
    {"transpose", SH_TRANSPOSE, 'i'}, {"tune", SH_TUNE, 't'}, {"lfoRate", SH_LFO_RATE, 'c'},
    {"lfoWave", SH_LFO_WAVE, 'i'}, {"lfoSync", SH_LFO_SYNC, 'b'}, {"lfoTrig", SH_LFO_TRIG, 'b'},
    {"lfoInv", SH_LFO_INV, 'b'}, {"lfoQuant", SH_LFO_QUANT, 'b'}, {"lfoDiv", SH_LFO_DIV, 'd'},
    {"vcoMod", SH_VCO_MOD, 'c'}, {"range", SH_RANGE, 'i'}, {"pw", SH_PW, 'c'}, {"pwmMode", SH_PWM_MODE, 'i'},
    {"mixPulse", SH_MIX_PULSE, 'c'}, {"mixSaw", SH_MIX_SAW, 'c'}, {"mixSub", SH_MIX_SUB, 'c'},
    {"mixNoise", SH_MIX_NOISE, 'c'}, {"subType", SH_SUB_TYPE, 'i'}, {"cutoff", SH_CUTOFF, 'c'},
    {"res", SH_RES, 'c'}, {"envMod", SH_ENV_MOD, 'c'}, {"vcfMod", SH_VCF_MOD, 'c'}, {"kyb", SH_KYB, 'c'},
    {"vcaMode", SH_VCA_MODE, 'i'}, {"envTrig", SH_ENV_TRIG, 'i'}, {"attack", SH_ATTACK, 'c'},
    {"decay", SH_DECAY, 'c'}, {"sustain", SH_SUSTAIN, 'c'}, {"release", SH_RELEASE, 'c'},
};

static float *read_f32(const char *path, unsigned *count)
{
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END); long bytes = ftell(f); fseek(f, 0, SEEK_SET);
    float *data = malloc((size_t)bytes);
    *count = (unsigned)(fread(data, 4, (size_t)bytes / 4, f));
    fclose(f);
    return data;
}
static void write_wav(const char *path, const float *x, unsigned n)
{
    FILE *f = fopen(path, "wb");
    if (!f) return;
    unsigned data = n * 2, rate = 44100, byte_rate = rate * 2;
    unsigned short fmt[] = {1, 1};
    fwrite("RIFF", 1, 4, f); unsigned riff = 36 + data; fwrite(&riff, 4, 1, f);
    fwrite("WAVEfmt ", 1, 8, f); unsigned sixteen = 16; fwrite(&sixteen, 4, 1, f);
    fwrite(fmt, 2, 2, f); fwrite(&rate, 4, 1, f); fwrite(&byte_rate, 4, 1, f);
    unsigned short align = 2, bits = 16; fwrite(&align, 2, 1, f); fwrite(&bits, 2, 1, f);
    fwrite("data", 1, 4, f); fwrite(&data, 4, 1, f);
    for (unsigned i = 0; i < n; ++i) {
        float v = x[i] * 2.0f; /* +6 dB: the voice peaks near 0.35 */
        short s = (short)(v > 1 ? 32767 : v < -1 ? -32767 : v * 32767);
        fwrite(&s, 2, 1, f);
    }
    fclose(f);
}
static double rms(const float *x, unsigned from, unsigned to)
{
    double e = 0;
    for (unsigned i = from; i < to; ++i) e += (double)x[i] * x[i];
    return to > from ? sqrt(e / (to - from)) : 0;
}
/* Fundamental by normalized autocorrelation (first peak past the first
 * dip), refined by parabolic interpolation. */
static double pitch_hz(const float *x, unsigned from, unsigned to)
{
    unsigned n = to - from, max_lag = n / 2;
    double best = 0, prev2 = 0, prev = 0; unsigned lag_best = 0, dipped = 0;
    double r0 = 0;
    for (unsigned i = from; i < from + max_lag; ++i) r0 += (double)x[i] * x[i];
    if (r0 <= 0) return 0;
    double c[3] = {0};
    for (unsigned lag = 20; lag < max_lag; ++lag) {
        double r = 0;
        for (unsigned i = from; i < from + max_lag; ++i) r += (double)x[i] * x[i + lag];
        r /= r0;
        if (r < 0.2) dipped = 1;
        if (dipped && prev > r && prev >= prev2 && prev > 0.5) {
            best = prev; lag_best = lag - 1; c[0] = prev2; c[1] = prev; c[2] = r; break;
        }
        prev2 = prev; prev = r;
    }
    if (!lag_best) return 0;
    double den = c[0] - 2 * c[1] + c[2];
    double shift = den != 0 ? 0.5 * (c[0] - c[2]) / den : 0;
    (void)best;
    return 44100.0 / (lag_best + shift);
}

int main(int argc, char **argv)
{
    const char *ref = argc > 1 ? argv[1] : "build/reference";
    const char *out = argc > 2 ? argv[2] : ref;
    char path[1024];
    snprintf(path, sizeof path, "%s/scenarios.txt", ref);
    FILE *spec = fopen(path, "r");
    if (!spec) { printf("no reference renders in %s (run tools/ref_render.mjs)\n", ref); return 0; }
    char line[256], name[64] = "";
    unsigned frames = 0, n_events = 0;
    struct { unsigned at, on, note; } ev[32];
    while (fgets(line, sizeof line, spec)) {
        char key[64], kind[16]; double value; unsigned at, note;
        if (sscanf(line, "scenario %63s %u", name, &frames) == 2) {
            sh101_init();
            n_events = 0;
        } else if (sscanf(line, "p %63s %lf", key, &value) == 2) {
            for (unsigned i = 0; i < sizeof fields / sizeof fields[0]; ++i) {
                if (strcmp(fields[i].name, key)) continue;
                int v = 0;
                if (fields[i].kind == 'c') v = (int)lround(value * 127);
                else if (fields[i].kind == 'm') v = value != 1;          /* AUTO/ON glide, OFF not */
                else if (fields[i].kind == 't') v = 64 + (int)lround(value * 63);
                else if (fields[i].kind == 'd') { static const int order[8] = {1, 2, 3, 4, 5, 6, 7, 0}; v = order[(int)value & 7]; }
                else v = (int)value;
                sh101_param_set((unsigned)fields[i].param, v);
            }
        } else if (sscanf(line, "e %u %15s %u", &at, kind, &note) == 3 && n_events < 32) {
            ev[n_events].at = at; ev[n_events].on = !strcmp(kind, "on"); ev[n_events].note = note; ++n_events;
        } else if (!strncmp(line, "end", 3)) {
            unsigned count = 0;
            snprintf(path, sizeof path, "%s/%s.f32", ref, name);
            float *want = read_f32(path, &count);
            if (!want || count < frames) { printf("%s: missing reference\n", name); ++failures; continue; }
            float *got = calloc(frames, sizeof(float));
            int32_t block[FM1_BLOCK_WORDS];
            sh101_commit();
            for (unsigned at = 0; at < frames; at += FM1_BLOCK_FRAMES) {
                for (unsigned e = 0; e < n_events; ++e) {
                    if (ev[e].at == at) sh101_key(ev[e].note, ev[e].on);
                    if (ev[e].at == at + FM1_BLOCK_FRAMES) sh101_test_due();
                }
                sh101_commit();
                sh101_process(block);
                memcpy(got + at, sh101_test_voice(), FM1_BLOCK_FRAMES * sizeof(float));
            }
            /* RMS envelope over 4096-sample windows where the reference is
             * audible. A self-oscillation grows from random noise, so its
             * build-up time varies run to run: compare scream once settled. */
            int scream = !strcmp(name, "scream");
            double worst = 0, sum = 0; unsigned windows = 0;
            for (unsigned w = 0; w + 4096 <= frames; w += 2048) {
                double a = rms(want, w, w + 4096), b = rms(got, w, w + 4096);
                if (a < 3e-3) continue;
                if (scream && (w < ev[0].at + 11025 || w + 4096 > ev[1].at)) continue;
                double db = 20 * log10((b + 1e-12) / a);
                if (fabs(db) > worst) worst = fabs(db);
                sum += fabs(db); ++windows;
            }
            /* Waveform error: sample by sample, from 0.1 s after the first note. */
            double err_db = 1e9;
            for (int lag = 0; lag <= 0; lag += 1) {
                double e = 0, r = 0;
                for (unsigned i = ev[0].at + 4096; i + 256 < frames && i < ev[0].at + 4096 + 16384; ++i) {
                    double d = got[(int)i + lag] - want[i]; e += d * d; r += (double)want[i] * want[i];
                }
                double db = 10 * log10((e + 1e-20) / (r + 1e-20));
                if (db < err_db) err_db = db;
            }
            unsigned s0 = ev[0].at + 2048, s1 = s0 + 8192;
            double fw = pitch_hz(want, s0, s1), fg = pitch_hz(got, s0, s1);
            /* noise: random by nature; scream: self-oscillation grows from a
             * random seed, so only its pitch and level can match. */
            int noisy = !strcmp(name, "noise"), seeded = noisy || !strcmp(name, "scream");
            printf("%-13s level %5.2f dB worst, %5.2f dB mean | waveform error %6.1f dB | pitch %7.2f / %7.2f Hz\n",
                   name, worst, windows ? sum / windows : 0, err_db, fw, fg);
            CHECK(worst < (noisy ? 1.5 : 1.0), "%s: level differs by %.2f dB", name, worst);
            if (fw > 0) CHECK(fabs(fg / fw - 1) < 0.002, "%s: pitch %.2f vs %.2f Hz", name, fg, fw);
            if (!seeded) CHECK(err_db < -30, "%s: waveform differs (%.1f dB)", name, err_db);
            snprintf(path, sizeof path, "%s/%s_ref.wav", out, name); write_wav(path, want, frames);
            snprintf(path, sizeof path, "%s/%s_fm1.wav", out, name); write_wav(path, got, frames);
            free(want); free(got);
        }
    }
    fclose(spec);
    printf(failures ? "reference test: %d FAILED\n" : "reference test: all scenarios match\n", failures);
    return failures != 0;
}
