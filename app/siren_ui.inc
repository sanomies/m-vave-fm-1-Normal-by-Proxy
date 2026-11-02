/* SPDX-License-Identifier: GPL-3.0-only WITH GPL-3.0-linking-exception */
/* FM1 Dub Siren panel: one amber screen, every control has one job.
 * Included by screen.c so it shares the LCD painter and caches. Control task.
 *
 *   PLAY (hold) / WHITE KEYS  sound the siren ARP    latch on/off
 *   BLACK KEYS          LFO rate, slowest (left) to fastest (right)
 *   REC (hold)          spiral (runaway echo)  HOME   kill siren + echo
 *   LFO   waveform      EDIT  LFO shape (tap) / LFO restart-free (hold)
 *   ENV   spring off/on (tap) / hold + any knob: spring level
 *   OCT -/+             keyboard octave
 *   SELECT pitch   ALGO decay   K1 rate   K2 depth   K3 echo   K4 feedback
 *   PRESETS warble          MASTER volume */
#include "dub_siren.h"
#include "silkscreen_font.inc"

/* ---- Amber monochrome palette (RGB565) ---------------------------------- */
enum {
    SIREN_BG = 0x0820,       /* warm black */
    AMBER_HI = 0xfd80,       /* bright amber: values, trace */
    AMBER_MID = 0xab60,      /* labels */
    AMBER_DIM = 0x59c0,      /* frames, rules */
    AMBER_FAINT = 0x3100,    /* scope centre line */
    GLOW_INNER = 0x5180,     /* halo next to bright pixels */
    GLOW_OUTER = 0x28a0      /* outer halo */
};

static const uint8_t siren_encoder_param[7] = {
    DUB_PITCH, DUB_DECAY, DUB_RATE, DUB_DEPTH, DUB_ECHO, DUB_FEEDBACK, DUB_WARBLE
};
enum { SCOPE_X = 8, SCOPE_Y = 35, SCOPE_W = 224, SCOPE_H = 102, SCOPE_MID = SCOPE_Y + SCOPE_H / 2 };
enum { HOLD_MS = 500 };
static uint8_t siren_scope_y[SCOPE_W];
static uint32_t siren_scope_gain = 4000;
static unsigned siren_trigger_on, siren_spiral_on, siren_env_down, siren_env_used, siren_spring_memory;
static unsigned siren_shape_down, siren_shape_long;
static uint32_t siren_shape_ms;
static uint8_t siren_box_seen[2];
static uint32_t siren_box_flash[2];
static int siren_octave;
static uint8_t siren_key_note[27];
/* The 11 black keys (F#3 .. F#5) as key indices, left to right. */
static const uint8_t siren_black_keys[11] = {1, 3, 5, 8, 10, 13, 15, 17, 20, 22, 25};
#define SIREN_BLACK_MASK ((1U << 1) | (1U << 3) | (1U << 5) | (1U << 8) | (1U << 10) | (1U << 13) | \
                          (1U << 15) | (1U << 17) | (1U << 20) | (1U << 22) | (1U << 25))
/* Black key i sets RATE evenly along its exponential curve: 0.05 .. 25 Hz. */
static unsigned siren_black_rate(unsigned i) { return (i * 127U + 5U) / 10U; }

static void siren_start(void)
{
    dub_siren_init();
    page = SIREN;
    siren_trigger_on = siren_spiral_on = siren_env_down = siren_env_used = 0;
    siren_shape_down = siren_shape_long = 0;
    siren_octave = 0;
    siren_spring_memory = dub_siren_param(DUB_SPRING);
    siren_box_seen[0] = (uint8_t)dub_siren_param(DUB_WAVE);
    siren_box_seen[1] = (uint8_t)dub_siren_param(DUB_SHAPE);
    siren_box_flash[0] = siren_box_flash[1] = 0;
    memset(siren_key_note, 0xff, sizeof siren_key_note);
    memset(siren_scope_y, SCOPE_MID, sizeof siren_scope_y); /* flat line until the first capture */
}
static void siren_controls(const struct fm1_controls *c, uint32_t now)
{
    uint32_t pressed = c->buttons & ~previous_buttons, released = previous_buttons & ~c->buttons;
    uint32_t key_down = c->keys & ~previous_keys & ~blocked_keys;
    previous_buttons = c->buttons;
    previous_keys = c->keys;
    blocked_keys &= c->keys;
    if (pressed) notice = NULL;

    if (pressed & BUTTON(HOME)) {
        dub_siren_kill();
        blocked_keys |= c->keys; /* held keys stay silent until released */
        memset(siren_key_note, 0xff, sizeof siren_key_note);
        notice = "KILLED"; notice_until = now + 1000U;
    }
    if (pressed & BUTTON(LFO)) dub_siren_param_cycle(DUB_WAVE);
    /* EDIT: tap = next LFO shape; hold = LFO restart / free-running. */
    if (pressed & BUTTON(EDIT)) { siren_shape_down = 1; siren_shape_long = 0; siren_shape_ms = now; }
    if (siren_shape_down && !siren_shape_long && now - siren_shape_ms >= HOLD_MS) {
        siren_shape_long = 1;
        dub_siren_param_cycle(DUB_LFO_FREE);
        notice = dub_siren_param(DUB_LFO_FREE) ? "LFO FREE" : "LFO RESTART";
        notice_until = now + 1500U;
    }
    if ((released & BUTTON(EDIT)) && siren_shape_down) {
        if (!siren_shape_long) dub_siren_param_cycle(DUB_SHAPE);
        siren_shape_down = 0;
    }
    /* ENV: tap toggles the spring (off <-> last level); hold + turn sets it. */
    if (pressed & BUTTON(ENV)) { siren_env_down = 1; siren_env_used = 0; }
    if ((released & BUTTON(ENV)) && siren_env_down) {
        siren_env_down = 0;
        if (!siren_env_used) {
            unsigned level = dub_siren_param(DUB_SPRING);
            if (level) { siren_spring_memory = level; dub_siren_param_edit(DUB_SPRING, -100); }
            else dub_siren_param_edit(DUB_SPRING, siren_spring_memory ? (int)siren_spring_memory : 40);
        }
    }
    if (pressed & BUTTON(ARP)) dub_siren_latch(!dub_siren_latched());
    if (pressed & (BUTTON(OCT_DOWN) | BUTTON(OCT_UP)))
        siren_octave = clamp(siren_octave + !!(pressed & BUTTON(OCT_UP)) - !!(pressed & BUTTON(OCT_DOWN)), -3, 3);
    siren_trigger_on = (c->buttons & BUTTON(PLAY)) != 0;
    siren_spiral_on = (c->buttons & BUTTON(REC)) != 0;
    dub_siren_trigger(siren_trigger_on);
    dub_siren_spiral(siren_spiral_on);

    if (siren_env_down) {
        int delta = 0;
        for (unsigned e = 0; e < 7; ++e)
            if (c->encoders[e]) delta += fm_encoder_delta(e, c->encoders[e]);
        if (delta) {
            dub_siren_param_edit(DUB_SPRING, delta);
            if (dub_siren_param(DUB_SPRING)) siren_spring_memory = dub_siren_param(DUB_SPRING);
            siren_env_used = 1;
        }
    } else for (unsigned e = 0; e < 7; ++e)
        if (c->encoders[e]) {
            unsigned param = siren_encoder_param[e];
            dub_siren_param_edit(param, param == DUB_PITCH || param == DUB_DEPTH
                ? c->encoders[e] : fm_encoder_delta(e, c->encoders[e]));
        }

    /* Black keys pick the LFO rate; they do not play. */
    for (unsigned i = 0; i < 11; ++i)
        if (key_down & (1U << siren_black_keys[i]))
            dub_siren_param_edit(DUB_RATE, (int)siren_black_rate(i) - (int)dub_siren_param(DUB_RATE));

    /* White keys: F3..G5 = MIDI 53..79, shifted by whole octaves. */
    uint32_t keys = c->keys & ~blocked_keys & ~SIREN_BLACK_MASK;
    for (unsigned key = 0; key < 27; ++key) {
        if (siren_key_note[key] != 0xff && !(keys & (1U << key))) {
            dub_siren_key(siren_key_note[key], 0);
            siren_key_note[key] = 0xff;
        }
        if ((keys & (1U << key)) && siren_key_note[key] == 0xff) {
            int note = clamp(53 + (int)key + 12 * siren_octave, 0, 127);
            dub_siren_key((unsigned)note, 1);
            siren_key_note[key] = (uint8_t)note;
        }
    }
    dub_siren_commit();
}

static void siren_leds(void)
{
    uint32_t bits = 0;
    for (unsigned key = 0; key < 27; ++key)
        if (siren_key_note[key] != 0xff) bits |= 1U << key;
    for (unsigned i = 0; i < 11; ++i)  /* the black key matching RATE */
        if (dub_siren_param(DUB_RATE) == siren_black_rate(i)) bits |= 1U << siren_black_keys[i];
    uint32_t changed = bits ^ led_cache;
    for (unsigned key = 0; key < 27; ++key)
        if (changed & (1U << key)) fm1_led_set(key + 14, (bits >> key) & 1U);
    led_cache = bits;
    bits = ((dub_siren_gate() != 0) << PLAY) | ((dub_siren_latched() != 0) << ARP)
        | ((siren_spiral_on != 0) << REC) | ((dub_siren_param(DUB_SPRING) != 0) << ENV)
        | ((dub_siren_param(DUB_LFO_FREE) != 0) << EDIT)
        | ((siren_octave < 0) << OCT_DOWN) | ((siren_octave > 0) << OCT_UP);
    changed = bits ^ button_led_cache;
    for (unsigned key = 0; key < 14; ++key)
        if (changed & (1U << key)) fm1_led_set(key, (bits >> key) & 1U);
    button_led_cache = (uint16_t)bits;
}

/* ---- Amber drawing helpers ---------------------------------------------- */
/* Silkscreen (SIL OFL): 5 px cap height, proportional widths. */
static const uint8_t *silk_glyph(char c)
{
    if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
    const char *at = c ? strchr(silk_chars, c) : NULL;
    return silk_glyphs[at ? (unsigned)(at - silk_chars) : 26U + 10U]; /* unknown: space */
}
static unsigned silk_width(const char *s, unsigned scale)
{
    unsigned w = 0;
    for (; *s; ++s) w += silk_glyph(*s)[0] + 1U;
    return w ? (w - 1U) * scale : 0;
}
/* Transparent Silkscreen text with an optional two-step halo: the amber
 * "glow". The caller has already cleared the area to SIREN_BG. */
static void glow_text(unsigned x, unsigned y, const char *s, unsigned scale, uint16_t color, unsigned glow)
{
    unsigned h = 5U * scale;
    if (paint_rendering && (y + h + 2U <= paint_top || y >= paint_top + PAINT_ROWS + 2U)) return;
    for (unsigned pass = glow ? 0U : 2U; pass < 3U; ++pass) {
        unsigned cx = x;
        for (const char *c = s; *c; ++c) {
            const uint8_t *g = silk_glyph(*c);
            for (unsigned col = 0; col < g[0]; ++col)
                for (unsigned row = 0; row < 5; ++row) {
                    if (!(g[1 + col] & (1U << row))) continue;
                    unsigned px = cx + col * scale, py = y + row * scale;
                    if (pass == 0) paint_fill(px - 2U, py - 2U, scale + 4U, scale + 4U, GLOW_OUTER);
                    else if (pass == 1) paint_fill(px - 1U, py - 1U, scale + 2U, scale + 2U, GLOW_INNER);
                    else paint_fill(px, py, scale, scale, color);
                }
            cx += (g[0] + 1U) * scale;
        }
    }
}
/* 12x9 waveform icons, one y per column (0 = top); runs join columns. */
static const uint8_t siren_icons[10][12] = {
    {1, 1, 1, 1, 1, 1, 7, 7, 7, 7, 7, 7},  /* square */
    {7, 6, 6, 5, 5, 4, 3, 3, 2, 2, 1, 7},  /* saw */
    {7, 6, 4, 3, 2, 1, 1, 2, 3, 4, 6, 7},  /* triangle */
    {4, 3, 1, 1, 1, 3, 4, 6, 7, 7, 7, 6},  /* sine */
    {1, 1, 1, 1, 1, 1, 7, 7, 7, 7, 7, 7},  /* LFO square */
    {7, 6, 4, 3, 2, 1, 1, 2, 3, 4, 6, 7},  /* LFO triangle */
    {4, 3, 1, 1, 1, 3, 4, 6, 7, 7, 7, 6},  /* LFO sine */
    {7, 7, 6, 6, 5, 4, 4, 3, 2, 2, 1, 1},  /* ramp up */
    {1, 1, 2, 2, 3, 4, 4, 5, 6, 6, 7, 7},  /* ramp down */
    {5, 5, 5, 2, 2, 2, 7, 7, 7, 3, 3, 3},  /* random steps */
};
static void siren_icon(unsigned x, unsigned y, unsigned icon, uint16_t color)
{
    const uint8_t *ys = siren_icons[icon];
    for (unsigned i = 0; i < 12; ++i) {
        unsigned a = ys[i], b = i ? ys[i - 1] : a;
        unsigned top = a < b ? a : b, bottom = a < b ? b : a;
        paint_fill(x + i, y + top, 1, bottom - top + 1U, color);
    }
}

/* ---- Screen --------------------------------------------------------------- */
/* Triggered, auto-scaled trace (2x decimated, about 10 ms across). */
static void siren_scope_update(void)
{
    const int16_t *pcm = dub_siren_scope();
    if (!pcm) return;
    enum { SPAN = SCOPE_W * 2 };
    unsigned start = 0, peak = 0;
    for (unsigned i = 1; i + SPAN < DUB_SCOPE_SAMPLES; ++i)
        if (pcm[i - 1] < 0 && pcm[i] >= 0) { start = i; break; }
    for (unsigned i = 0; i < SPAN; ++i) {
        unsigned a = (unsigned)(pcm[start + i] < 0 ? -pcm[start + i] : pcm[start + i]);
        if (a > peak) peak = a;
    }
    /* Fast attack, slow release: tails grow on screen without pumping. */
    siren_scope_gain = peak > siren_scope_gain ? peak : siren_scope_gain - (siren_scope_gain >> 4);
    if (siren_scope_gain < 1500U) siren_scope_gain = 1500U;
    int half = SCOPE_H / 2 - 5;
    for (unsigned x = 0; x < SCOPE_W; ++x) {
        int v = pcm[start + 2 * x] * half / (int)siren_scope_gain;
        siren_scope_y[x] = (uint8_t)clamp(SCOPE_MID - v, SCOPE_Y + 3, SCOPE_Y + SCOPE_H - 4);
    }
    dub_siren_scope_arm();
}
static void siren_scope_draw(void)
{
    paint_fill(SCOPE_X - 2, SCOPE_Y, SCOPE_W + 4, SCOPE_H, SIREN_BG);
    paint_fill(SCOPE_X, SCOPE_MID, SCOPE_W, 1, AMBER_FAINT);
    unsigned live = dub_siren_gate() != 0;
    /* Halo first (wider, dim), then the trace on top. */
    for (unsigned pass = 0; pass < 3; ++pass)
        for (unsigned x = 0; x < SCOPE_W; ++x) {
            unsigned y = siren_scope_y[x], p = x ? siren_scope_y[x - 1] : y;
            unsigned top = y < p ? y : p, bottom = y < p ? p : y;
            if (pass == 0) paint_fill(SCOPE_X + x - 2U, top - 2U, 5, bottom - top + 5U, GLOW_OUTER);
            else if (pass == 1) paint_fill(SCOPE_X + x - 1U, top - 1U, 3, bottom - top + 3U, live ? GLOW_INNER : GLOW_OUTER);
            else paint_fill(SCOPE_X + x, top, 1, bottom - top + 1U, live ? AMBER_HI : AMBER_MID);
        }
}
/* Footer: four even 56 px columns, one above each knob K1-K4. */
enum { COLUMN_W = 56 };
static unsigned column_x(unsigned col) { return 4U + 59U * col; }
/* Top row has no knobs to line up with: pack by real widest content
 * (PITCH 40, DECAY 50, WARBLE 56, SPRING 54 px at 2x) with even gaps. */
static const uint8_t top_x[4] = {4, 55, 116, 183}, top_w[4] = {40, 50, 56, 54};
static void siren_value(unsigned col, unsigned param, unsigned active)
{
    char value[12];
    dub_siren_param_text(param, value);
    uint32_t sig = signature(param + (active << 8), value, (unsigned)strlen(value));
    if (cache->row_cache[col] == sig) return;
    cache->row_cache[col] = sig;
    unsigned x = top_x[col], w = top_w[col];
    paint_fill(x - 2U, 0, w + 4U, 31, SIREN_BG);
    glow_text(x, 2, dub_siren_param_info(param)->name, 2, active ? AMBER_HI : AMBER_MID, 0);
    glow_text(x, 16, value, 2, AMBER_HI, 1);
    if (active) paint_fill(x, 28, w, 1, AMBER_HI);
}
/* Fixed-width box: icon + name. Inverts briefly after a change. */
enum { BOX_Y = 141, BOX_H = 18 };
static void siren_box(unsigned x, unsigned w, unsigned icon, const char *value, unsigned flash)
{
    uint16_t ink = flash ? SIREN_BG : AMBER_HI;
    paint_fill(x, BOX_Y, w, BOX_H, flash ? AMBER_HI : SIREN_BG);
    frame(x, BOX_Y, w, BOX_H, flash ? AMBER_HI : AMBER_DIM);
    siren_icon(x + 5, BOX_Y + 4, icon, ink);
    glow_text(x + 22, BOX_Y + 4, value, 2, ink, 0);
}
/* Footer: the four knobs under the screen. FEEDBACK is FDBK to fit 2x. */
static void siren_knob(unsigned col, const char *label, const char *value)
{
#ifdef FM1_HOST_TEST
    if (col < 4) {
        memset(web_knobs[col], 0, sizeof web_knobs[col]);
        unsigned n = (unsigned)strlen(label); if (n > 15) n = 15;
        memcpy(web_knobs[col][0], label, n);
        n = (unsigned)strlen(value); if (n > 15) n = 15;
        memcpy(web_knobs[col][1], value, n);
    }
#endif
    uint32_t sig = signature(signature(col, label, (unsigned)strlen(label)), value, (unsigned)strlen(value));
    if (cache->foot_cache[col] == sig) return;
    cache->foot_cache[col] = sig;
    unsigned x = column_x(col);
    paint_fill(x - 2U, 186, COLUMN_W + 4U, 40, SIREN_BG);
    paint_fill(x, 189, COLUMN_W, 2, AMBER_DIM);
    glow_text(x, 196, label, 2, AMBER_MID, 0);
    glow_text(x, 211, value, 2, AMBER_HI, 1);
}
static void siren_draw(void)
{
    if (!paint_rendering) { siren_leds(); siren_scope_update(); }
    if (cache->title_cache != 0xA3BE4U) {    /* background and rules */
        cache->title_cache = 0xA3BE4U;
        paint_fill(0, 0, 240, 240, SIREN_BG);
        paint_fill(4, 32, 232, 1, AMBER_DIM);
    }

    siren_value(0, DUB_PITCH, 0);
    siren_value(1, DUB_DECAY, 0);
    siren_value(2, DUB_WARBLE, 0);
    siren_value(3, DUB_SPRING, siren_env_down);

    uint32_t scope = signature(dub_siren_gate(), siren_scope_y, SCOPE_W);
    if (cache->middle_cache != scope) {
        cache->middle_cache = scope;
        siren_scope_draw();
    }

    /* WAVE and LFO boxes, flashing on change. */
    char wave[12], shape[12];
    unsigned wave_v = dub_siren_param(DUB_WAVE), shape_v = dub_siren_param(DUB_SHAPE);
    dub_siren_param_text(DUB_WAVE, wave);
    dub_siren_param_text(DUB_SHAPE, shape);
    if (!paint_rendering) {
        unsigned now_value[2] = {wave_v, shape_v};
        for (unsigned b = 0; b < 2; ++b)
            if (now_value[b] != siren_box_seen[b]) {
                siren_box_seen[b] = (uint8_t)now_value[b];
                siren_box_flash[b] = frame_time + 300U;
            }
    }
    unsigned flash = ((int32_t)(siren_box_flash[0] - frame_time) > 0) |
                     (((int32_t)(siren_box_flash[1] - frame_time) > 0) << 1);
    unsigned free_lfo = dub_siren_param(DUB_LFO_FREE);
    uint32_t boxes = flash | (wave_v << 2) | (shape_v << 5);
    if (cache->tile_cache[0] != boxes) {
        cache->tile_cache[0] = boxes;
        siren_box(4, 104, wave_v, wave, flash & 1U);
        siren_box(112, 124, 4U + shape_v, shape, flash & 2U);
    }

    /* One quiet line: only what is active right now. */
    if (notice && (int32_t)(frame_time - notice_until) >= 0) notice = NULL;
    unsigned flags = dub_siren_latched() | (siren_spiral_on << 1) | (free_lfo << 2) |
                     ((unsigned)(siren_octave + 3) << 3);
    uint32_t status = notice ? signature(flags, notice, (unsigned)strlen(notice)) : flags;
    if (cache->hint_cache != status) {
        cache->hint_cache = status;
        paint_fill(2, 162, 236, 20, SIREN_BG);
        if (notice) glow_text(6, 167, notice, 2, AMBER_HI, 1);
        else {
            unsigned x = 6;
            if (free_lfo) { glow_text(x, 167, "FREE", 2, AMBER_HI, 1); x += silk_width("FREE", 2) + 12U; }
            if (dub_siren_latched()) { glow_text(x, 167, "LATCH", 2, AMBER_HI, 1); x += silk_width("LATCH", 2) + 12U; }
            if (siren_spiral_on) { glow_text(x, 167, "SPIRAL", 2, AMBER_HI, 1); x += silk_width("SPIRAL", 2) + 12U; }
            if (siren_octave) {
                char oct[6] = {'O', 'C', 'T', siren_octave < 0 ? '-' : '+',
                               (char)('0' + (siren_octave < 0 ? -siren_octave : siren_octave)), 0};
                if (x + silk_width(oct, 2) <= 236U) glow_text(x, 167, oct, 2, AMBER_HI, 1);
            }
        }
    }

    for (unsigned i = 0; i < 4; ++i) {
        char value[12];
        dub_siren_param_text(siren_encoder_param[2 + i], value);
        static const char *const labels[4] = {"RATE", "DEPTH", "ECHO", "FDBK"};
        siren_knob(i, labels[i], value);
    }
}

/* ---- Intro: two amber reels turning, the name fades in ------------------ */
enum { INTRO_MS = 2200 };
static const int8_t intro_cos[24] = {64, 62, 55, 45, 32, 17, 0, -17, -32, -45, -55, -62,
                                     -64, -62, -55, -45, -32, -17, 0, 17, 32, 45, 55, 62};
static void intro_disk(int cx, int cy, int r, uint16_t color)
{
    for (int dy = -r; dy <= r; ++dy) {
        int y = cy + dy;
        if (paint_rendering && (y < (int)paint_top || y >= (int)(paint_top + PAINT_ROWS))) continue;
        int rr = r * r + r - dy * dy, dx = r; /* +r: rounder poles, no spikes */
        while (dx > 0 && dx * dx > rr) --dx;
        paint_fill((unsigned)(cx - dx), (unsigned)y, (unsigned)(2 * dx + 1), 1, color);
    }
}
static void intro_reel(int cx, int cy, unsigned angle)
{
    intro_disk(cx, cy, 25, GLOW_OUTER);
    intro_disk(cx, cy, 24, AMBER_MID);
    intro_disk(cx, cy, 22, SIREN_BG);
    for (unsigned spoke = 0; spoke < 3; ++spoke) {
        unsigned a = (angle + spoke * 8U) % 24U;
        int c = intro_cos[a], s = intro_cos[(a + 18U) % 24U];
        line(cx + c * 6 / 64, cy + s * 6 / 64, cx + c * 21 / 64, cy + s * 21 / 64, AMBER_HI);
    }
    intro_disk(cx, cy, 5, AMBER_HI);
    intro_disk(cx, cy, 2, SIREN_BG);
}
static void siren_intro_draw(void)
{
    uint32_t t = frame_time - boot_started;
    if (cache->title_cache != 0x1A7E1U) {
        cache->title_cache = 0x1A7E1U;
        paint_fill(0, 0, 240, 240, SIREN_BG);
        paint_fill(88, 117, 65, 1, AMBER_DIM); /* tape between the reels */
    }
    unsigned angle = (t / 45U) % 24U;
    if (cache->header_cache != angle) {
        cache->header_cache = angle;
        paint_fill(60, 66, 120, 51, SIREN_BG);
        intro_reel(88, 92, angle);
        intro_reel(152, 92, (angle + 5U) % 24U);
    }
    /* Name fades in through the amber steps, then gets its glow. */
    unsigned stage = t < 250U ? 0U : t < 400U ? 1U : t < 550U ? 2U : 3U;
    if (cache->middle_cache != stage) {
        cache->middle_cache = stage;
        paint_fill(0, 140, 240, 34, SIREN_BG);
        static const uint16_t fade[4] = {SIREN_BG, AMBER_DIM, AMBER_MID, AMBER_HI};
        if (stage) glow_text((240U - silk_width("BOMBACLAART", 4)) / 2U, 150, "BOMBACLAART", 4, fade[stage], stage == 3);
    }
}
