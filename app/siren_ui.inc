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

static void siren_start(void)
{
    dub_siren_init();
    page = SIREN;
    siren_trigger_on = siren_spiral_on = 0;
    siren_octave = 0;
    memset(siren_key_note, 0xff, sizeof siren_key_note);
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
static void siren_chip(unsigned x, const char *label, unsigned on, uint16_t color)
{
    paint_fill(x, 168, 54, 13, on ? color : BACK);
    frame(x, 168, 54, 13, on ? color : PANEL);
    text(x + (54U - 6U * (unsigned)strlen(label)) / 2U, 171, label, 1, on ? BACK : DIM, on ? color : BACK);
}
static void siren_draw(void)
{
    char line[16];
    if (!paint_rendering) siren_leds();
    if (cache->title_cache != 0x5157E4U) {
        cache->title_cache = 0x5157E4U;
        text(8, 7, "DUB SIREN", 2, ACCENT, BACK);
    }
    unsigned gate = dub_siren_gate(), note = (dub_siren_pitch_q8() + 128U) >> 8;
    unsigned head = gate ? note + 1U : 0;
    if (cache->header_cache != head) {
        cache->header_cache = head;
        paint_fill(150, 4, 86, 22, BACK);
        if (gate) { note_name(note, line); text(232 - 12U * (unsigned)strlen(line), 7, line, 2, GREEN, BACK); }
    }

    for (unsigned i = 0; i < 6; ++i) {
        unsigned param = siren_row_param[i];
        const char *label = dub_siren_param_info(param)->name;
        char value[12];
        dub_siren_param_text(param, value);
        uint32_t row = signature(signature(param, label, (unsigned)strlen(label)), value, (unsigned)strlen(value));
        if (cache->row_cache[i] != row) {
            cache->row_cache[i] = row;
            unsigned y = 36 + i * 21U, scale = strlen(value) <= 8 ? 2U : 1U;
            paint_fill(0, y, 240, 20, BACK);
            paint_fill(8, y + 2, 3, 16, i < 3 ? AMBER : ACCENT);
            text(16, y + 2, label, 1, TEXT, BACK);
            text(16, y + 11, siren_row_control[i], 1, DIM, BACK);
            text(232 - 6U * scale * (unsigned)strlen(value), scale == 2 ? y + 3 : y + 7, value, scale, ACCENT, BACK);
        }
    }
    for (unsigned i = 0; i < 4; ++i) {
        char value[12];
        dub_siren_param_text(siren_encoder_param[2 + i], value);
        knob(i, dub_siren_param_info(siren_encoder_param[2 + i])->name, value, colors[i]);
    }

    unsigned latched = dub_siren_latched();
    unsigned chips = gate | (latched << 1) | (siren_spiral_on << 2) | (siren_trigger_on << 3);
    if (cache->tile_cache[0] != chips) {
        cache->tile_cache[0] = chips;
        siren_chip(8, "SIREN", gate, GREEN);
        siren_chip(65, "LATCH", latched, AMBER);
        siren_chip(122, "SPIRAL", siren_spiral_on, 0xf800);
        siren_chip(179, "TRIG", siren_trigger_on, ACCENT);
    }
    unsigned peak = dub_siren_peak(), width = peak >= 24576U ? 152U : peak * 152U / 24576U;
    unsigned meter = width | ((unsigned)(siren_octave + 3) << 8);
    if (cache->meter_cache[0] != meter) {
        cache->meter_cache[0] = meter;
        paint_fill(8, 184, 228, 8, BACK);
        memcpy(line, "OCT", 3); line[3] = siren_octave < 0 ? '-' : '+';
        line[4] = (char)('0' + (siren_octave < 0 ? -siren_octave : siren_octave)); line[5] = 0;
        text(8, 184, line, 1, siren_octave ? AMBER : DIM, BACK);
        paint_fill(80, 185, 152, 6, PANEL);
        if (width) paint_fill(80, 185, width, 6, width > 132 ? AMBER : GREEN);
    }

    if (notice && (int32_t)(frame_time - notice_until) >= 0) notice = NULL;
    const char *hint = notice ? notice : "PLAY SIREN ARP LATCH REC SPIRAL";
    uint32_t hint_sig = signature(1, hint, (unsigned)strlen(hint));
    if (hint_sig != cache->hint_cache) {
        cache->hint_cache = hint_sig;
        paint_fill(6, 231, 228, 7, BACK);
        text(6, 231, hint, 1, DIM, BACK);
    }
}
