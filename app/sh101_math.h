/* SPDX-License-Identifier: GPL-3.0-only WITH GPL-3.0-linking-exception */
/* Float helpers for the SH-101 voice. Every function is inline, divides
 * nothing and calls nothing, so the audio ISR can use them while Flash is
 * being written (fm1.h: audio code must stay in SRAM). The control task uses
 * the same helpers, so the host build and the FM1 compute identical curves. */
#ifndef SH101_MATH_H
#define SH101_MATH_H
#include <stdint.h>

#define SH_INLINE static inline __attribute__((always_inline))
#define SH_PI 3.14159265358979323846f

SH_INLINE float sh_min(float a, float b) { return a < b ? a : b; }
SH_INLINE float sh_max(float a, float b) { return a > b ? a : b; }
SH_INLINE float sh_clamp(float x, float a, float b) { return x < a ? a : x > b ? b : x; }
SH_INLINE float sh_abs(float x) { return x < 0 ? -x : x; }
SH_INLINE uint32_t sh_bits(float x) { union { float f; uint32_t u; } v; v.f = x; return v.u; }
SH_INLINE float sh_float(uint32_t u) { union { float f; uint32_t u; } v; v.u = u; return v.f; }
SH_INLINE int sh_floor(float x) { int i = (int)x; return (float)i > x ? i - 1 : i; }

/* 2^x, |relative error| < 2e-7 over the clamped range. */
SH_INLINE float sh_exp2(float x)
{
    x = sh_clamp(x, -126.0f, 126.0f);
    int n = sh_floor(x + 0.5f);
    float a = (x - (float)n) * 0.693147180559945f; /* |a| <= ln2/2 */
    float p = 1.0f + a * (1.0f + a * (0.5f + a * (0.166666667f + a * (0.0416666667f +
              a * (0.00833333333f + a * 0.00138888889f)))));
    return p * sh_float((uint32_t)(n + 127) << 23);
}
/* 1/x for x > 0: exponent trick, then three Newton steps (full precision). */
SH_INLINE float sh_rcp(float x)
{
    float y = sh_float(0x7EF311C3u - sh_bits(x));
    y = y * (2.0f - x * y);
    y = y * (2.0f - x * y);
    y = y * (2.0f - x * y);
    return y;
}
/* log2(x) for x > 0, error < 1e-6. */
SH_INLINE float sh_log2(float x)
{
    if (!(x > 1e-30f)) x = 1e-30f;
    uint32_t bits = sh_bits(x);
    int e = (int)(bits >> 23) - 127;
    float m = sh_float((bits & 0x7fffffu) | 0x3f800000u); /* 1 <= m < 2 */
    if (m > 1.41421356f) { m *= 0.5f; ++e; }
    float z = (m - 1.0f) * sh_rcp(m + 1.0f), q = z * z;
    return (float)e + 2.88539008f * z * (1.0f + q * (0.333333333f + q * (0.2f + q * (0.142857143f + q * 0.111111111f))));
}
SH_INLINE float sh_pow(float base, float e) { return sh_exp2(e * sh_log2(base)); }
SH_INLINE float sh_exp(float x) { return sh_exp2(x * 1.44269504f); }
/* sin(2*pi*ph) for any ph (cycles). */
SH_INLINE float sh_sin_cycles(float ph)
{
    ph -= (float)sh_floor(ph);                 /* 0..1 */
    float x = ph < 0.5f ? ph : ph - 1.0f;      /* -0.5..0.5 */
    if (x > 0.25f) x = 0.5f - x;
    else if (x < -0.25f) x = -0.5f - x;        /* -0.25..0.25 */
    float a = x * (2.0f * SH_PI), q = a * a;
    return a * (1.0f + q * (-0.166666667f + q * (0.00833333333f + q * (-0.000198412698f + q * 2.75573192e-6f))));
}
SH_INLINE float sh_tanh(float x)
{
    /* tanh = (e^2x - 1)/(e^2x + 1); exact enough for table building and the
     * control task. The ISR uses the table version below. */
    if (x > 9.0f) return 1.0f;
    if (x < -9.0f) return -1.0f;
    float e = sh_exp(2.0f * x);
    return (e - 1.0f) * sh_rcp(e + 1.0f);
}
/* xorshift32 white noise in [-1, 1). */
SH_INLINE float sh_noise(uint32_t *state)
{
    uint32_t x = *state;
    x ^= x << 13; x ^= x >> 17; x ^= x << 5;
    *state = x;
    return (float)(int32_t)x * 4.65661287e-10f;
}
#endif
