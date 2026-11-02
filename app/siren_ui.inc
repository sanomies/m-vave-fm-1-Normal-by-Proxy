/* SPDX-License-Identifier: GPL-3.0-only WITH GPL-3.0-linking-exception */
/* FM1 Dub Siren panel: one screen, every control has one job. Included by
 * screen.c so it shares the LCD painter and caches. Control task only.
 *
 *   PLAY (hold) / KEYS  sound the siren      ARP    latch on/off
 *   REC (hold)          spiral (runaway echo) HOME   kill siren + echo
 *   EDIT  wave          LFO  LFO shape        ENV    dive on/off
 *   OCT -/+             keyboard octave
 *   SELECT pitch   ALGO decay   K1 rate   K2 depth   K3 echo   K4 feedback
 *   PRESETS warble          MASTER volume */
#include "dub_siren.h"

static const uint8_t siren_encoder_param[7] = {
    DUB_PITCH, DUB_DECAY, DUB_RATE, DUB_DEPTH, DUB_ECHO, DUB_FEEDBACK, DUB_WARBLE
};
/* Screen rows: parameter and the control that changes it. */
static const uint8_t siren_row_param[6] = {DUB_PITCH, DUB_DECAY, DUB_WARBLE, DUB_WAVE, DUB_SHAPE, DUB_DIVE};
static const char *const siren_row_control[6] = {"SELECT", "ALGO", "PRESETS", "EDIT", "LFO", "ENV"};
static unsigned siren_trigger_on, siren_spiral_on;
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
}
static void siren_controls(const struct fm1_controls *c, uint32_t now)
{
    uint32_t pressed = c->buttons & ~previous_buttons;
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
    if (pressed & BUTTON(ENV)) dub_siren_param_cycle(DUB_DIVE);
    if (pressed & BUTTON(ARP)) dub_siren_latch(!dub_siren_latched());
    if (pressed & (BUTTON(OCT_DOWN) | BUTTON(OCT_UP)))
        siren_octave = clamp(siren_octave + !!(pressed & BUTTON(OCT_UP)) - !!(pressed & BUTTON(OCT_DOWN)), -3, 3);
    siren_trigger_on = (c->buttons & BUTTON(PLAY)) != 0;
    siren_spiral_on = (c->buttons & BUTTON(REC)) != 0;
    dub_siren_trigger(siren_trigger_on);
    dub_siren_spiral(siren_spiral_on);

    for (unsigned e = 0; e < 7; ++e)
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
        | ((siren_spiral_on != 0) << REC) | ((dub_siren_param(DUB_DIVE) != 0) << ENV)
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
static void siren_value(unsigned col, unsigned param)
{
    char value[12];
    dub_siren_param_text(param, value);
    uint32_t sig = signature(param, value, (unsigned)strlen(value));
    if (cache->row_cache[col] == sig) return;
    cache->row_cache[col] = sig;
    unsigned x = 8 + col * 80U;
    paint_fill(x, 2, 78, 26, BACK);
    text(x, 3, dub_siren_param_info(param)->name, 1, DIM, BACK);
    text(x, 13, value, strlen(value) <= 6 ? 2 : 1, TEXT, BACK);
}
static void siren_draw(void)
{
    if (!paint_rendering) { siren_leds(); siren_scope_update(); }

    siren_value(0, DUB_PITCH);
    siren_value(1, DUB_DECAY);
    siren_value(2, DUB_WARBLE);

    uint32_t gate = dub_siren_gate();
    uint32_t scope = signature(gate, siren_scope_y, SCOPE_W);
    if (cache->middle_cache != scope) {
        cache->middle_cache = scope;
        siren_scope_draw();
    }

    /* Status: wave / LFO shape, then only what is active right now. */
    char wave[12], shape[12], line[40];
    dub_siren_param_text(DUB_WAVE, wave);
    dub_siren_param_text(DUB_SHAPE, shape);
    if (notice && (int32_t)(frame_time - notice_until) >= 0) notice = NULL;
    unsigned flags = dub_siren_latched() | (dub_siren_param(DUB_DIVE) << 1) | (siren_spiral_on << 2) |
                     ((unsigned)(siren_octave + 3) << 3);
    uint32_t status = signature(signature(flags, wave, (unsigned)strlen(wave)), shape, (unsigned)strlen(shape));
    if (notice) status = signature(status, notice, (unsigned)strlen(notice));
    if (cache->hint_cache != status) {
        cache->hint_cache = status;
        paint_fill(0, 166, 240, 22, BACK);
        strcpy(line, wave); strcat(line, " / "); strcat(line, shape);
        text(8, 170, line, 1, TEXT, BACK);
        unsigned x = 232;
        if (notice) { x -= 6U * (unsigned)strlen(notice); text(x, 170, notice, 1, 0xf800, BACK); }
        else {
            if (siren_spiral_on) { x -= 36; text(x, 170, "SPIRAL", 1, 0xf800, BACK); x -= 6; }
            if (dub_siren_latched()) { x -= 30; text(x, 170, "LATCH", 1, AMBER, BACK); x -= 6; }
            if (dub_siren_param(DUB_DIVE)) { x -= 24; text(x, 170, "DIVE", 1, AMBER, BACK); x -= 6; }
            if (siren_octave) {
                char oct[6] = {'O', 'C', 'T', siren_octave < 0 ? '-' : '+',
                               (char)('0' + (siren_octave < 0 ? -siren_octave : siren_octave)), 0};
                x -= 30; text(x, 170, oct, 1, AMBER, BACK);
            }
        }
    }

    for (unsigned i = 0; i < 4; ++i) {
        char value[12];
        dub_siren_param_text(siren_encoder_param[2 + i], value);
        knob(i, dub_siren_param_info(siren_encoder_param[2 + i])->name, value, colors[i]);
    }
}
