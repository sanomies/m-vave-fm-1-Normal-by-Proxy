/* SPDX-License-Identifier: GPL-3.0-only WITH GPL-3.0-linking-exception */
/* FM1 Dub Siren panel: one screen, every control has one job. Included by
 * screen.c so it shares the LCD painter and caches. Control task only.
 *
 *   PLAY (hold) / KEYS  sound the siren      ARP    latch on/off
 *   REC (hold)          spiral (runaway echo) HOME   kill siren + echo
 *   EDIT  wave          LFO  LFO shape        ENV    spring on/off (tap)
 *   ENV (hold) + any knob  spring level
 *   OCT -/+             keyboard octave
 *   SELECT pitch   ALGO decay   K1 rate   K2 depth   K3 echo   K4 feedback
 *   PRESETS warble          MASTER volume */
#include "dub_siren.h"

static const uint8_t siren_encoder_param[7] = {
    DUB_PITCH, DUB_DECAY, DUB_RATE, DUB_DEPTH, DUB_ECHO, DUB_FEEDBACK, DUB_WARBLE
};
static unsigned siren_trigger_on, siren_spiral_on, siren_env_down, siren_env_used, siren_spring_memory;
static uint8_t siren_box_seen[2];
static uint32_t siren_box_flash[2];
static int siren_octave;
static uint8_t siren_key_note[27];

/* ---- Screen: three values, a big waveform, one status line, knobs ---- */
enum { SCOPE_X = 8, SCOPE_Y = 32, SCOPE_W = 224, SCOPE_H = 128, SCOPE_MID = SCOPE_Y + SCOPE_H / 2 };
static uint8_t siren_scope_y[SCOPE_W];
static uint32_t siren_scope_gain = 4000;

static void siren_start(void)
{
    dub_siren_init();
    page = SIREN;
    siren_trigger_on = siren_spiral_on = 0;
    siren_octave = 0;
    memset(siren_key_note, 0xff, sizeof siren_key_note);
    memset(siren_scope_y, SCOPE_MID, sizeof siren_scope_y); /* flat line until the first capture */
    siren_env_down = siren_env_used = 0;
    siren_spring_memory = dub_siren_param(DUB_SPRING);
    siren_box_seen[0] = (uint8_t)dub_siren_param(DUB_WAVE);
    siren_box_seen[1] = (uint8_t)dub_siren_param(DUB_SHAPE);
    siren_box_flash[0] = siren_box_flash[1] = 0;
}
static void siren_controls(const struct fm1_controls *c, uint32_t now)
{
    uint32_t pressed = c->buttons & ~previous_buttons, released = previous_buttons & ~c->buttons;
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
    if (pressed & BUTTON(EDIT)) dub_siren_param_cycle(DUB_WAVE);
    if (pressed & BUTTON(LFO)) dub_siren_param_cycle(DUB_SHAPE);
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

    /* Keys: F3..G5 = MIDI 53..79, shifted by whole octaves. */
    uint32_t keys = c->keys & ~blocked_keys;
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
    uint32_t changed = bits ^ led_cache;
    for (unsigned key = 0; key < 27; ++key)
        if (changed & (1U << key)) fm1_led_set(key + 14, (bits >> key) & 1U);
    led_cache = bits;
    bits = ((dub_siren_gate() != 0) << PLAY) | ((dub_siren_latched() != 0) << ARP)
        | ((siren_spiral_on != 0) << REC) | ((dub_siren_param(DUB_SPRING) != 0) << ENV)
        | ((siren_octave < 0) << OCT_DOWN) | ((siren_octave > 0) << OCT_UP);
    changed = bits ^ button_led_cache;
    for (unsigned key = 0; key < 14; ++key)
        if (changed & (1U << key)) fm1_led_set(key, (bits >> key) & 1U);
    button_led_cache = (uint16_t)bits;
}
/* ---- Screen: three values, a big waveform, one status line, knobs ---- */

/* Control side, once per frame: triggered, auto-scaled trace (2x decimated,
 * about 10 ms across the screen). The capture is then re-armed. */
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
    int half = SCOPE_H / 2 - 4;
    for (unsigned x = 0; x < SCOPE_W; ++x) {
        int v = pcm[start + 2 * x] * half / (int)siren_scope_gain;
        siren_scope_y[x] = (uint8_t)clamp(SCOPE_MID - v, SCOPE_Y + 1, SCOPE_Y + SCOPE_H - 2);
    }
    dub_siren_scope_arm();
}
static void siren_scope_draw(void)
{
    paint_fill(SCOPE_X, SCOPE_Y, SCOPE_W, SCOPE_H, BACK);
    paint_fill(SCOPE_X, SCOPE_MID, SCOPE_W, 1, PANEL);
    uint16_t trace = dub_siren_gate() ? ACCENT : 0x0451; /* dimmer while only echo rings */
    for (unsigned x = 0; x < SCOPE_W; ++x) {
        unsigned y = (unsigned)clamp(siren_scope_y[x], SCOPE_Y, SCOPE_Y + SCOPE_H - 1);
        unsigned p = x ? (unsigned)clamp(siren_scope_y[x - 1], SCOPE_Y, SCOPE_Y + SCOPE_H - 1) : y;
        unsigned top = y < p ? y : p, bottom = y < p ? p : y;
        paint_fill(SCOPE_X + x, top, 1, bottom - top + 1, trace);
    }
}
/* Top row: label + value, columns sized to their longest values. */
static const uint8_t siren_value_x[4] = {8, 62, 130, 184}, siren_value_w[4] = {52, 66, 52, 52};
static void siren_value(unsigned col, unsigned param, unsigned active)
{
    char value[12];
    dub_siren_param_text(param, value);
    uint32_t sig = signature(param + (active << 8), value, (unsigned)strlen(value));
    if (cache->row_cache[col] == sig) return;
    cache->row_cache[col] = sig;
    unsigned x = siren_value_x[col], w = siren_value_w[col], n = (unsigned)strlen(value);
    paint_fill(x, 2, w, 26, BACK);
    text(x, 3, dub_siren_param_info(param)->name, 1, active ? ACCENT : DIM, BACK);
    text(x, 13, value, 12U * n <= w + 2U ? 2 : 1, active ? ACCENT : TEXT, BACK);
}
/* Fixed-width box; flashes briefly after its value changes. */
static void siren_box(unsigned x, const char *value, unsigned flash)
{
    enum { BOX_W = 70, BOX_Y = 165, BOX_H = 15 };
    paint_fill(x, BOX_Y, BOX_W, BOX_H, flash ? ACCENT : BACK);
    frame(x, BOX_Y, BOX_W, BOX_H, flash ? ACCENT : PANEL);
    text(x + (BOX_W - 6U * (unsigned)strlen(value)) / 2U, BOX_Y + 4, value, 1, flash ? BACK : TEXT, flash ? ACCENT : BACK);
}
static void siren_draw(void)
{
    if (!paint_rendering) { siren_leds(); siren_scope_update(); }

    siren_value(0, DUB_PITCH, 0);
    siren_value(1, DUB_DECAY, 0);
    siren_value(2, DUB_WARBLE, 0);
    siren_value(3, DUB_SPRING, siren_env_down);

    uint32_t gate = dub_siren_gate();
    uint32_t scope = signature(gate, siren_scope_y, SCOPE_W);
    if (cache->middle_cache != scope) {
        cache->middle_cache = scope;
        siren_scope_draw();
    }

    /* Status: WAVE and LFO in fixed boxes, then only what is active now. */
    char wave[12], shape[12];
    dub_siren_param_text(DUB_WAVE, wave);
    dub_siren_param_text(DUB_SHAPE, shape);
    if (!paint_rendering) {
        unsigned now_value[2] = {dub_siren_param(DUB_WAVE), dub_siren_param(DUB_SHAPE)};
        for (unsigned b = 0; b < 2; ++b)
            if (now_value[b] != siren_box_seen[b]) {
                siren_box_seen[b] = (uint8_t)now_value[b];
                siren_box_flash[b] = frame_time + 300U;
            }
    }
    unsigned flash = ((int32_t)(siren_box_flash[0] - frame_time) > 0) |
                     (((int32_t)(siren_box_flash[1] - frame_time) > 0) << 1);
    uint32_t boxes = signature(signature(flash, wave, (unsigned)strlen(wave)), shape, (unsigned)strlen(shape));
    if (cache->tile_cache[0] != boxes) {
        cache->tile_cache[0] = boxes;
        siren_box(8, wave, flash & 1U);
        siren_box(82, shape, flash & 2U);
    }
    if (notice && (int32_t)(frame_time - notice_until) >= 0) notice = NULL;
    unsigned flags = dub_siren_latched() | (siren_spiral_on << 1) | ((unsigned)(siren_octave + 3) << 2);
    uint32_t status = notice ? signature(flags, notice, (unsigned)strlen(notice)) : flags;
    if (cache->hint_cache != status) {
        cache->hint_cache = status;
        paint_fill(154, 165, 86, 15, BACK);
        unsigned x = 232;
        if (notice) { x -= 6U * (unsigned)strlen(notice); text(x, 169, notice, 1, 0xf800, BACK); }
        else {
            /* Right-aligned; anything that would reach the boxes is dropped. */
            if (siren_spiral_on) { x -= 36; text(x, 169, "SPIRAL", 1, 0xf800, BACK); x -= 6; }
            if (dub_siren_latched() && x >= 158 + 30) { x -= 30; text(x, 169, "LATCH", 1, AMBER, BACK); x -= 6; }
            if (siren_octave && x >= 158 + 30) {
                char oct[6] = {'O', 'C', 'T', siren_octave < 0 ? '-' : '+',
                               (char)('0' + (siren_octave < 0 ? -siren_octave : siren_octave)), 0};
                x -= 30; text(x, 169, oct, 1, AMBER, BACK);
            }
        }
    }

    for (unsigned i = 0; i < 4; ++i) {
        char value[12];
        dub_siren_param_text(siren_encoder_param[2 + i], value);
        knob(i, dub_siren_param_info(siren_encoder_param[2 + i])->name, value, colors[i]);
    }
}

/* ---- Intro: tape-echo panel, spinning reels, three heads, echoing title ---- */
enum { INTRO_MS = 2600 };
enum {
    INTRO_PANEL = 0x1943,  /* dark olive */
    INTRO_CREAM = 0xf739, INTRO_CREAM_DIM = 0xad10, INTRO_TAPE = 0x4163, INTRO_SILVER = 0xbdf7,
    INTRO_GHOST1 = 0x9366, INTRO_GHOST2 = 0x6aa5, INTRO_GHOST3 = 0x4205, INTRO_INK = 0x2104
};
/* The title hits, then echoes three times, like the repeats of a tape echo. */
static const uint16_t intro_hit_ms[4] = {250, 700, 1150, 1600};
static const uint8_t intro_hit_level[4] = {100, 72, 52, 37};
static const int8_t intro_cos[24] = {64, 62, 55, 45, 32, 17, 0, -17, -32, -45, -55, -62,
                                     -64, -62, -55, -45, -32, -17, 0, 17, 32, 45, 55, 62};

static void intro_disk(int cx, int cy, int r, uint16_t color)
{
    for (int dy = -r; dy <= r; ++dy) {
        int y = cy + dy;
        if (paint_rendering && (y < (int)paint_top || y >= (int)(paint_top + PAINT_ROWS))) continue;
        int rr = r * r - dy * dy, dx = r;
        while (dx > 0 && dx * dx > rr) --dx;
        paint_fill((unsigned)(cx - dx), (unsigned)y, (unsigned)(2 * dx + 1), 1, color);
    }
}
static void intro_reel(int cx, int cy, int pack, unsigned angle)
{
    intro_disk(cx, cy, 34, INTRO_CREAM_DIM);
    intro_disk(cx, cy, 32, INTRO_PANEL);
    intro_disk(cx, cy, pack, INTRO_TAPE);
    for (unsigned spoke = 0; spoke < 3; ++spoke) {
        unsigned a = (angle + spoke * 8U) % 24U;
        int c = intro_cos[a], s = intro_cos[(a + 18U) % 24U];
        int x0 = cx + c * 9 / 64, y0 = cy + s * 9 / 64, x1 = cx + c * 31 / 64, y1 = cy + s * 31 / 64;
        line(x0, y0, x1, y1, INTRO_CREAM);
        line(x0 + 1, y0, x1 + 1, y1, INTRO_CREAM);
    }
    intro_disk(cx, cy, 8, INTRO_SILVER);
    intro_disk(cx, cy, 3, INTRO_PANEL);
}
/* Transparent glyphs (A-Z, space), so echo copies can overlap. */
static void intro_glyphs(unsigned x, unsigned y, const char *s, unsigned scale, uint16_t color)
{
    for (; *s; ++s, x += 6U * scale) {
        if (*s < 'A' || *s > 'Z') continue;
        const uint8_t *shape = font[10 + *s - 'A'];
        for (unsigned col = 0; col < 5; ++col)
            for (unsigned row = 0; row < 7; ++row)
                if (shape[col] & (1U << row))
                    paint_fill(x + col * scale, y + row * scale, scale, scale, color);
    }
}
static void siren_intro_draw(void)
{
    uint32_t t = frame_time - boot_started;
    unsigned stage = 0, lit = 0, level = 0;
    for (unsigned k = 0; k < 4; ++k) {
        if (t < intro_hit_ms[k]) continue;
        stage = k + 1;
        uint32_t since = t - intro_hit_ms[k];
        if (k && since < 220U) lit |= 1U << (k - 1);
        if (since < 300U) level += intro_hit_level[k] * (300U - since) / 300U;
    }
    if (level > 100) level = 100;

    if (cache->title_cache != 0x1A7E0U) {        /* static panel */
        cache->title_cache = 0x1A7E0U;
        paint_fill(0, 0, 240, 240, INTRO_PANEL);
        paint_fill(8, 6, 224, 1, INTRO_CREAM_DIM);
        paint_fill(8, 233, 224, 1, INTRO_CREAM_DIM);
        text(45, 166, "TAPE ECHO + SPRING REVERB", 1, INTRO_CREAM_DIM, INTRO_PANEL);
    }
    unsigned angle = (t / 40U) % 24U;            /* reels: one spoke step per 40 ms */
    if (cache->header_cache != angle) {
        cache->header_cache = angle;
        paint_fill(30, 22, 180, 82, INTRO_PANEL);
        intro_reel(70, 60, 28, angle);
        intro_reel(170, 60, 16, angle);
        /* Tape path from both packs, across the heads. */
        paint_fill(42, 60, 2, 42, INTRO_TAPE);
        paint_fill(185, 60, 2, 42, INTRO_TAPE);
        paint_fill(42, 100, 145, 2, INTRO_TAPE);
        intro_disk(43, 100, 3, INTRO_SILVER);
        intro_disk(186, 100, 3, INTRO_SILVER);
    }
    if (cache->seq_cache != lit) {               /* playback heads light per repeat */
        cache->seq_cache = lit;
        for (unsigned k = 0; k < 3; ++k)
            paint_fill(96 + k * 17U, 104, 11, 8, (lit >> k) & 1U ? AMBER : INTRO_SILVER);
    }
    if (cache->middle_cache != stage) {          /* title with echo ghosts */
        cache->middle_cache = stage;
        paint_fill(0, 116, 240, 46, INTRO_PANEL);
        static const uint16_t ghost[3] = {INTRO_GHOST1, INTRO_GHOST2, INTRO_GHOST3};
        for (unsigned k = 3; k >= 1; --k)
            if (stage > k) intro_glyphs(10 + 3U * k, 120 + 3U * k, "DUB SIREN", 4, ghost[k - 1]);
        if (stage) intro_glyphs(10, 120, "DUB SIREN", 4, INTRO_CREAM);
    }
    unsigned tip = 58 + level * 124U / 100U;     /* VU needle bounces with each repeat */
    if (cache->hint_cache != tip) {
        cache->hint_cache = tip;
        paint_fill(44, 182, 152, 44, INTRO_CREAM);
        frame(44, 182, 152, 44, INTRO_INK);
        for (unsigned i = 0; i <= 10; ++i)
            paint_fill(58 + i * 12U, 187, 1, i & 1U ? 4 : 7, i >= 8 ? 0xf800 : INTRO_INK);
        text(176, 214, "VU", 1, INTRO_INK, INTRO_CREAM);
        line(120, 224, (int)tip, 192, INTRO_INK);
        line(121, 224, (int)tip + 1, 192, INTRO_INK);
    }
}
