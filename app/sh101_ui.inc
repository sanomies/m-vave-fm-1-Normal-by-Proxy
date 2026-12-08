/* SPDX-License-Identifier: GPL-3.0-only WITH GPL-3.0-linking-exception */
/* normalbyproxy synth panel: the app's synth page on the FM1's 240x240 LCD.
 * Included by screen.c so it shares the LCD painter and caches. Control task.
 *
 *   Page buttons: LFO lfo   EDIT oscillator <-> mixer   SCL filter
 *   ENV envelope <-> modes   GLO main   FX fx <-> delay   SEQ sequence
 *   K1-K4: everything on the page    ALGO: next/previous page
 *   SELECT: bpm    PRESETS: steps through the saved presets
 *   Sequence page: K1 cursor, K2 length, K3 note, K4 bars; keys write the
 *   note at the cursor (REC toggles writing), HOME clears the step (hold: all)
 *   PLAY start/stop   ARP: tap asks randomize patch? (ARP yes), hold init patch? (OCT+ yes)
 *   OCT -/+ keyboard octave   SAVE save slot (hold: load)   MASTER volume
 *
 * Look (normalbyproxy src/ui/panels2.css): near-black, cream #fff8f3 text,
 * orange #e56916 accents, cream 20 %/40 % for inactive parts, General Sans
 * (anti-aliased, app/gs_font.inc). */
#include "sh101.h"
#include "sh101_math.h"
#include "sh101_store.h"
#include "gs_font.inc"

/* ---- Palette (RGB565) -------------------------------------------------------- */
enum {
    UI_BG = 0x0861,       /* #0d0d0d */
    UI_CREAM = 0xFFDE,    /* #fff8f3 */
    UI_CREAM85 = 0xDEBA,
    UI_CREAM65 = 0xAD34,
    UI_CREAM40 = 0x6B4D,  /* inactive text */
    UI_CREAM20 = 0x39E7,  /* tracks, boxes, knob discs */
    UI_CREAM10 = 0x2124,
    UI_ROW = 0x10A2,      /* piano-roll white-key row */
    UI_ORANGE = 0xE342,   /* #e56916 */
    UI_ORANGE50 = 0x79C2,
    UI_DEEP = 0x79C1      /* #7f3a0c, fader fill bottom */
};
static uint16_t ui_mix(uint16_t a, uint16_t b, unsigned t /* 0..256 */)
{
    unsigned ra = a >> 11, ga = (a >> 5) & 63U, ba = a & 31U, rb = b >> 11, gb = (b >> 5) & 63U, bb = b & 31U;
    return (uint16_t)((((ra * (256U - t) + rb * t) >> 8) << 11) | (((ga * (256U - t) + gb * t) >> 8) << 5) |
                      ((ba * (256U - t) + bb * t) >> 8));
}
static int ui_band_out(int y, int h)
{
    return paint_rendering && (y >= (int)(paint_top + PAINT_ROWS) || y + h <= (int)paint_top);
}
/* One pixel straight into the band being composed (render pass only). */
static void ui_px(int x, int y, uint16_t c)
{
    x += paint_dx;
    if (y < (int)paint_top || y >= (int)(paint_top + PAINT_ROWS) || x < (int)paint_x || x >= (int)paint_end) return;
    paint_pixels[(unsigned)(y - (int)paint_top) * (paint_end - paint_x) + (unsigned)x - paint_x] = paint_faded(c);
}

/* ---- General Sans text ------------------------------------------------------------ */
static const struct gs_glyph *gs_find(const struct gs_font *f, char c)
{
    const char *at = c ? strchr(f->chars, c) : NULL;
    if (!at && c >= 'A' && c <= 'Z') at = strchr(f->chars, c - 'A' + 'a');
    return &f->glyphs[at ? (unsigned)(at - f->chars) : 0U]; /* unknown: space (first) */
}
static unsigned gs_width(const struct gs_font *f, const char *s)
{
    int w = 0;
    for (; *s; ++s) w += gs_find(f, *s)->advance;
    return w > 0 ? (unsigned)w : 0U;
}
/* Text on a known background colour (anti-aliasing blends toward it). */
static void gs_text(const struct gs_font *f, int x, int baseline, const char *s, uint16_t fg, uint16_t bg)
{
    int top = baseline - f->baseline;
    if (ui_band_out(top, f->height)) return;
    if (!paint_rendering) {
        unsigned w = gs_width(f, s);
        if (w) paint_fill((unsigned)(x > 0 ? x : 0), (unsigned)(top > 0 ? top : 0), w + 2U, f->height, bg);
        return;
    }
    uint16_t ramp[16];
    for (unsigned a = 0; a < 16; ++a) ramp[a] = ui_mix(bg, fg, a * 256U / 15U);
    for (; *s; ++s) {
        const struct gs_glyph *g = gs_find(f, *s);
        int stride = (g->width + 1) / 2, gx = x + g->left;
        for (int r = 0; r < g->rows; ++r) {
            int y = top + g->top + r;
            if (y < (int)paint_top || y >= (int)(paint_top + PAINT_ROWS)) continue;
            const uint8_t *row = f->bits + g->offset + r * stride;
            for (int c = 0; c < g->width; ++c) {
                unsigned a = (c & 1) ? row[c >> 1] & 15U : row[c >> 1] >> 4;
                if (a) ui_px(gx + c, y, ramp[a]);
            }
        }
        x += g->advance;
    }
}
static void gs_center(const struct gs_font *f, int cx, int baseline, const char *s, uint16_t fg, uint16_t bg)
{
    gs_text(f, cx - (int)gs_width(f, s) / 2, baseline, s, fg, bg);
}
static const char *const ui_note_names[12] = {"c", "c#", "d", "d#", "e", "f", "f#", "g", "g#", "a", "a#", "b"};
static void ui_note_name(char out[6], unsigned note)
{
    const char *n = ui_note_names[note % 12U];
    int octave = (int)note / 12 - 1;
    unsigned k = 0;
    while (*n) out[k++] = *n++;
    if (octave < 0) { out[k++] = '-'; octave = -octave; }
    out[k++] = (char)('0' + octave);
    out[k] = 0;
}

/* ---- Shapes -------------------------------------------------------------------------- */
static void ui_disc(int cx, int cy, int r, uint16_t color)
{
    for (int dy = -r; dy <= r; ++dy) {
        int y = cy + dy;
        if (y < 0 || ui_band_out(y, 1)) continue;
        int rr = r * r + r - dy * dy, dx = r;
        while (dx > 0 && dx * dx > rr) --dx;
        paint_fill((unsigned)(cx - dx), (unsigned)y, (unsigned)(2 * dx + 1), 1, color);
    }
}
static void ui_box(int x, int y, int w, int h, const char *label, unsigned on)
{
    uint16_t bg = on ? UI_ORANGE : UI_CREAM20;
    paint_fill((unsigned)x, (unsigned)y, (unsigned)w, (unsigned)h, bg);
    gs_center(&font_text, x + w / 2, y + h / 2 + 5, label, on ? UI_BG : UI_CREAM, bg);
}
static float ui_atan2(float y, float x)
{
    float ax = sh_abs(x), ay = sh_abs(y), mx = sh_max(ax, ay), mn = sh_min(ax, ay);
    if (mx == 0) return 0;
    float a = mn / mx, s = a * a;
    float r = ((-0.0464964749f * s + 0.15931422f) * s - 0.327622764f) * s * a + a;
    if (ay > ax) r = 1.57079637f - r;
    if (x < 0) r = 3.14159265f - r;
    return y < 0 ? -r : r;
}
/* The app's knob (styles.css .sh-knob): a cream-20 % disc, the orange value
 * ring on its outer 11 %, sweeping 270 degrees from 7:30, and a straight
 * cream pointer bar (7 x 22 on a 70 px knob) in from the rim. Anti-aliased:
 * each pixel averages 4 x 4 samples. */
enum { KNOB_R = 26 };
static void ui_knob(int cx, int cy, float value)
{
    const int R = KNOB_R;
    if (!paint_rendering) { paint_fill((unsigned)(cx - R - 1), (unsigned)(cy - R - 1), 2 * R + 3, 2 * R + 3, UI_BG); return; }
    const float rf = (float)R, ring = rf * (8.0f / 35.0f) * 0.5f * 2.0f;   /* 8 px of a 35 px radius */
    const float ptr_half = rf * (3.5f / 35.0f), ptr_len = rf * (22.0f / 35.0f);
    float angle = -2.35619449f + value * 4.71238898f;                    /* clockwise from 12 o'clock */
    float ps = sh_sin_cycles(angle * (1.0f / 6.28318531f)), pc = sh_sin_cycles(angle * (1.0f / 6.28318531f) + 0.25f);
    unsigned bg_r = UI_BG >> 11, bg_g = (UI_BG >> 5) & 63U, bg_b = UI_BG & 31U;
    for (int y = cy - R - 1; y <= cy + R + 1; ++y) {
        if (ui_band_out(y, 1)) continue;
        for (int x = cx - R - 1; x <= cx + R + 1; ++x) {
            unsigned r = 0, g = 0, b = 0;
            for (int sy = 0; sy < 4; ++sy)
                for (int sx = 0; sx < 4; ++sx) {
                    float dx = (float)(x - cx) + ((float)sx - 1.5f) * 0.25f, dy = (float)(y - cy) + ((float)sy - 1.5f) * 0.25f;
                    float d2 = dx * dx + dy * dy;
                    uint16_t c = UI_BG;
                    if (d2 <= rf * rf) {
                        c = UI_CREAM20;
                        /* pointer: rotate into the pointer's frame (v = toward the rim) */
                        float u = dx * pc + dy * ps, v = dx * ps - dy * pc;
                        if (u >= -ptr_half && u <= ptr_half && v >= rf - ptr_len) c = UI_CREAM;
                        else if (d2 >= (rf - ring) * (rf - ring) && value > 0.002f) {
                            float th = ui_atan2(dx, -dy);
                            if (th >= -2.35619449f && th <= angle) c = UI_ORANGE;
                        }
                    }
                    r += c >> 11; g += (c >> 5) & 63U; b += c & 31U;
                }
            uint16_t px = (uint16_t)(((r >> 4) << 11) | ((g >> 4) << 5) | (b >> 4));
            if (px != UI_BG || (r >> 4) != bg_r || (g >> 4) != bg_g || (b >> 4) != bg_b) ui_px(x, y, px);
            else ui_px(x, y, UI_BG);
        }
    }
}
/* The app's fader: cream-20 % track, orange gradient fill up to the thumb,
 * an orange thumb with a dark notch. */
enum { FADER_TOP = 62, FADER_BOTTOM = 150, FADER_W = 14, THUMB_W = 26, THUMB_H = 14 };
static uint16_t ui_fill_color(int y, int fill_top, int span)
{
    return ui_mix(UI_ORANGE, UI_DEEP, span ? (unsigned)((y - fill_top) * 256 / span) : 0U);
}
static void ui_fader(int cx, float value)
{
    int x = cx - FADER_W / 2;
    paint_fill((unsigned)(cx - THUMB_W / 2 - 1), FADER_TOP, THUMB_W + 2, FADER_BOTTOM - FADER_TOP + 4, UI_BG);
    paint_fill((unsigned)x, FADER_TOP, FADER_W, FADER_BOTTOM - FADER_TOP, UI_CREAM20);
    int travel = FADER_BOTTOM - FADER_TOP - THUMB_H;
    int thumb = FADER_BOTTOM - THUMB_H - (int)(value * (float)travel + 0.5f);
    int fill_top = thumb + THUMB_H / 2, span = FADER_BOTTOM - fill_top;
    if (paint_rendering) {
        for (int y = fill_top; y < FADER_BOTTOM; ++y)
            if (!ui_band_out(y, 1)) paint_fill((unsigned)x, (unsigned)y, FADER_W, 1, ui_fill_color(y, fill_top, span));
        /* a very slight drop shadow under the thumb, over whatever is below */
        static const uint8_t shade[3] = {110, 60, 25};
        for (int k = 0; k < 3; ++k) {
            int y = thumb + THUMB_H + k;
            if (ui_band_out(y, 1)) continue;
            for (int px = cx - THUMB_W / 2 + 1; px < cx + THUMB_W / 2 - 1 + (k == 0); ++px) {
                uint16_t under = px >= x && px < x + FADER_W
                    ? (y < FADER_BOTTOM ? ui_fill_color(y, fill_top, span) : UI_BG) : UI_BG;
                ui_px(px, y, ui_mix(under, 0x0000, shade[k]));
            }
        }
    } else paint_fill((unsigned)x, (unsigned)fill_top, FADER_W, (unsigned)span, UI_ORANGE);
    paint_fill((unsigned)(cx - THUMB_W / 2), (unsigned)thumb, THUMB_W, THUMB_H, UI_ORANGE);
    paint_fill((unsigned)(cx - 7), (unsigned)thumb + 4U, 14, 3, UI_BG);
}

/* ---- Pages and controls ------------------------------------------------------------- */
enum { PG_LFO, PG_OSC, PG_MIX, PG_MODES, PG_FILTER, PG_ENV, PG_MAIN, PG_VOICE, PG_FX, PG_DLY, PG_SEQ, PG_SAVE, PG_LOAD, PG_PRESETS, PG_COUNT };
enum { C_NONE, C_FADER, C_LIST, C_KNOB, C_SWITCH, C_SEQ, C_CURSOR, C_LENGTH, C_NOTE };
struct ui_ctl { uint8_t kind, id; };
#define P(k, id) {k, id}
/* Four controls per page, on K1-K4. */
static const struct ui_ctl ui_pages[PG_SAVE][4] = {
    [PG_LFO] = {P(C_FADER, SH_LFO_RATE), P(C_LIST, SH_LFO_WAVE), P(C_SWITCH, SH_LFO_QUANT), P(C_FADER, SH_VCF_MOD)},
    [PG_OSC] = {P(C_FADER, SH_VCO_MOD), P(C_LIST, SH_RANGE), P(C_FADER, SH_PW), P(C_LIST, SH_PWM_MODE)},
    [PG_MIX] = {P(C_FADER, SH_MIX_PULSE), P(C_FADER, SH_MIX_SAW), P(C_FADER, SH_MIX_SUB), P(C_FADER, SH_MIX_NOISE)},
    [PG_FILTER] = {P(C_FADER, SH_CUTOFF), P(C_FADER, SH_RES), P(C_FADER, SH_ENV_MOD), P(C_FADER, SH_KYB)},
    [PG_ENV] = {P(C_FADER, SH_ATTACK), P(C_FADER, SH_DECAY), P(C_FADER, SH_SUSTAIN), P(C_FADER, SH_RELEASE)},
    [PG_MODES] = {P(C_LIST, SH_SUB_TYPE), P(C_LIST, SH_ENV_TRIG), P(C_NONE, 0), P(C_NONE, 0)},
    [PG_MAIN] = {P(C_KNOB, SH_VOLUME), P(C_SEQ, SEQ_SWING), P(C_KNOB, SH_PORTA), P(C_SWITCH, SH_PORTA_ON)},
    [PG_VOICE] = {P(C_SWITCH, SH_POLY), P(C_KNOB, SH_ANALOG), P(C_NONE, 0), P(C_NONE, 0)},
    [PG_FX] = {P(C_KNOB, SH_LPF), P(C_KNOB, SH_HPF), P(C_KNOB, SH_DIST), P(C_KNOB, SH_VERB)},
    [PG_DLY] = {P(C_KNOB, SH_DLY_SEND), P(C_KNOB, SH_DLY_DIV), P(C_KNOB, SH_DLY_FDBK), P(C_NONE, 0)},
    [PG_SEQ] = {P(C_CURSOR, 0), P(C_LENGTH, 0), P(C_NOTE, 0), P(C_SEQ, SEQ_BARS)},
};
static const char *const ui_titles[PG_COUNT] = {
    "lfo", "oscillator", "mixer", "modes", "filter", "envelope", "main", "voice", "fx", "delay", "sequence", "save", "load", "presets"
};
static const uint8_t ui_page_button[PG_COUNT] = {LFO, EDIT, EDIT, EDIT, SCL, ENV, GLO, GLO, FX, FX, SEQ, SAVE, SAVE, 14 /* none */};

static unsigned ui_page, ui_cursor, ui_len = 1, ui_write = 1, ui_preset, ui_follow = 1, ui_slot, ui_roll_lo = 36, ui_last_note = 41;
static int ui_octave;
static uint8_t ui_key_note[27];
static unsigned ui_home_down, ui_home_long, ui_save_down, ui_save_long, ui_arp_used;
static unsigned ui_arp_down, ui_arp_long, ui_rec_down, ui_rec_long;
static unsigned ui_confirm;   /* the card that is open: CONFIRM_* */
enum { CONFIRM_NONE, CONFIRM_INIT, CONFIRM_CLEAR, CONFIRM_RANDOM };
static unsigned ui_random_ok;   /* "randomize patch?" answered yes on this page: ARP no longer asks */
static uint32_t ui_rec_ms;
static uint32_t ui_write_keys; static unsigned ui_chord_step; /* POLY chord writing */ /* ui_confirm: "init patch?" is open */
static uint32_t ui_arp_ms;
static uint32_t ui_home_ms, ui_save_ms, ui_dice, ui_nudge_ms;
static int ui_nudge;
static unsigned ui_nudge_kind;
static char ui_notice[40];
static unsigned ui_battery_raw, ui_battery_level = 4; /* raw ADC; 0..4 bars */
/* animations: page fade-in, notice rise, the init card */
static uint32_t ui_page_ms, ui_notice_ms, ui_confirm_ms;
static unsigned ui_notice_seen;
/* Ease-out over `ms`: 0 at the start, 256 when done. */
static unsigned ui_ease(uint32_t since, uint32_t ms)   /* cubic ease-out */
{
    if (since >= ms) return 256U;
    unsigned t = since * 256U / ms, inv = 256U - t;
    return 256U - inv * inv / 256U * inv / 256U;
}
static unsigned ui_prev_page;   /* the page the last transition came from */
static int ui_slide;            /* this frame's slide offset */
static unsigned ui_dim = 256;   /* the card's dimming alone, 256 = none */
static unsigned ui_browse_from; static uint32_t ui_browse_ms;   /* the preset list */

enum { INTRO_MS = 3600, UI_HOLD_MS = 600 };

static const char *ui_label(const struct ui_ctl *c)
{
    if (c->kind == C_SEQ) {
        static const char *const names[SEQ_SETTINGS] = {"bpm", "swing", "rate", "bars"};
        return names[c->id];
    }
    if (c->kind == C_CURSOR) return "step";
    if (c->kind == C_LENGTH) return "length";
    if (c->kind == C_NOTE) return "note";
    if (c->kind == C_SWITCH && c->id == SH_LFO_QUANT) return "sync";
    if (c->kind == C_FADER && c->id == SH_VCF_MOD) return "vcf mod";
    if (c->kind == C_LIST && c->id == SH_SUB_TYPE) return "sub";
    if (c->kind == C_FADER && c->id == SH_VCO_MOD) return "vco mod";
    if (c->kind == C_KNOB && c->id == SH_DLY_DIV) return sh101_param_info(SH_DLY_DIV)->options[sh101_param(SH_DLY_DIV)];
    if (c->kind == C_FADER && c->id == SH_LFO_RATE && sh101_param(SH_LFO_QUANT))
        return sh101_param_info(SH_LFO_DIV)->options[sh101_param(SH_LFO_DIV)];
    if (c->kind == C_SWITCH && c->id == SH_PORTA_ON) return "glide";
    if (c->kind == C_SWITCH && c->id == SH_POLY) return "voices";
    return sh101_param_info(c->id)->name;
}
static void ui_slot_name(char out[4], unsigned slot)   /* "1" .. "16" */
{
    unsigned n = slot + 1U;
    if (n >= 10U) { out[0] = (char)('0' + n / 10U); out[1] = (char)('0' + n % 10U); out[2] = 0; }
    else { out[0] = (char)('0' + n); out[1] = 0; }
}
static void ui_say(const char *a, const char *b, uint32_t now)
{
    unsigned n = 0;
    for (; a && *a && n < sizeof ui_notice - 1U; ++a) ui_notice[n++] = *a;
    if (b && *b && n < sizeof ui_notice - 2U) ui_notice[n++] = ' ';
    for (; b && *b && n < sizeof ui_notice - 1U; ++b) ui_notice[n++] = *b;
    ui_notice[n] = 0;
    notice = ui_notice;
    notice_until = now + 1200U;
}

/* ---- Layout (sound pages): columns sized by content, spread evenly ----------------- */
enum { LABEL_BASE = 52, AREA_TOP = 58, AREA_BOTTOM = 154, AREA_MID = 106, LIST_LINE = 17, COL_W = 60 };
struct ui_col { int16_t x, w; };
static unsigned ui_option_lines(const char *s, char lines[2][12])
{
    /* "gate+trig" stacks as "gate+" / "trig", as in the app. */
    const char *plus = strchr(s, '+');
    unsigned n = plus && plus[1] ? (unsigned)(plus - s + 1) : (unsigned)strlen(s);
    if (n > 11) n = 11;
    memcpy(lines[0], s, n); lines[0][n] = 0;
    if (!plus || !plus[1]) { lines[1][0] = 0; return 1; }
    strncpy(lines[1], plus + 1, 11); lines[1][11] = 0;
    return 2;
}
/* Fixed columns, one over each of K1-K4: a control never moves between pages. */
static void ui_layout(unsigned page, struct ui_col col[4])
{
    for (unsigned i = 0; i < 4; ++i) {
        unsigned used = ui_pages[page][i].kind != C_NONE;
        col[i].x = (int16_t)(i * COL_W);
        col[i].w = (int16_t)(used ? COL_W : 0);
    }
}
static float ui_unit(const struct ui_ctl *c)
{
    if (c->kind == C_SEQ) return (float)sh101_seq_setting(SEQ_SWING) / 127.0f;
    if (c->id == SH_LFO_RATE && sh101_param(SH_LFO_QUANT)) return (float)sh101_param(SH_LFO_DIV) / 7.0f;
    if (c->kind == C_KNOB && c->id == SH_DLY_DIV) return (float)sh101_param(c->id) / 3.0f;
    return (float)sh101_param(c->id) / (float)sh101_param_info(c->id)->max;
}
static uint32_t ui_ctl_sig(unsigned page, unsigned i, const struct ui_col *col)
{
    const struct ui_ctl *c = &ui_pages[page][i];
    unsigned value = c->kind == C_SEQ ? sh101_seq_setting(c->id) : sh101_param(c->id);
    uint32_t s[5] = {page, i, value, (uint32_t)col->x | ((uint32_t)col->w << 16),
                     c->id == SH_LFO_RATE ? sh101_param(SH_LFO_QUANT) * 256U + sh101_param(SH_LFO_DIV) : 0U};
    return signature(0x5A17U, s, sizeof s);
}
static void ui_draw_ctl(unsigned page, unsigned i, const struct ui_col *col)
{
    const struct ui_ctl *c = &ui_pages[page][i];
    int x = col->x, w = col->w, cx = x + w / 2;
    paint_fill((unsigned)x, 36, (unsigned)w, AREA_BOTTOM - 36, UI_BG);
    {   /* a label wider than its column wraps at its last space */
        const char *label = ui_label(c);
        const char *space = strrchr(label, ' ');
        if (space && (int)gs_width(&font_text, label) > COL_W - 4) {
            char first[24];
            size_t n = (size_t)(space - label) < sizeof first - 1 ? (size_t)(space - label) : sizeof first - 1;
            memcpy(first, label, n); first[n] = 0;
            gs_center(&font_text, cx, LABEL_BASE, first, UI_ORANGE, UI_BG);
            gs_center(&font_text, cx, LABEL_BASE + 15, space + 1, UI_ORANGE, UI_BG);
        } else gs_center(&font_text, cx, LABEL_BASE, label, UI_ORANGE, UI_BG);
    }
    if (ui_band_out(AREA_TOP, AREA_BOTTOM - AREA_TOP)) return;
    if (c->kind == C_FADER) ui_fader(cx, ui_unit(c));
    else if (c->kind == C_KNOB || c->kind == C_SEQ) ui_knob(cx, AREA_MID, ui_unit(c));
    else if (c->kind == C_LIST) {
        const struct sh_param_info *info = sh101_param_info(c->id);
        char lines[2][12];
        unsigned total = 0;
        for (unsigned o = 0; o <= info->max; ++o) total += ui_option_lines(info->options[o], lines);
        int widest = 0;
        for (unsigned o = 0; o <= info->max; ++o) {
            unsigned n = ui_option_lines(info->options[o], lines);
            for (unsigned l = 0; l < n; ++l) {
                int lw = (int)gs_width(&font_text, lines[l]) + (c->id == SH_SUB_TYPE ? 14 : 0);
                if (lw > widest) widest = lw;
            }
        }
        x = cx - widest / 2;
        int base = AREA_MID - (int)total * LIST_LINE / 2 + 12;
        for (unsigned o = 0; o <= info->max; ++o) {
            unsigned n = ui_option_lines(info->options[o], lines);
            uint16_t ink = o == sh101_param(c->id) ? UI_CREAM : UI_CREAM40;
            for (unsigned l = 0; l < n; ++l, base += LIST_LINE) {
                gs_text(&font_text, x, base, lines[l], ink, UI_BG);
                if (c->id == SH_SUB_TYPE) {   /* one square cycle; narrow for the 25 % pulse */
                    int ix = x + (int)gs_width(&font_text, lines[l]) + 5, hi = o == 2U ? 3 : 5, y = base - 10;
                    paint_fill((unsigned)ix, (unsigned)y, 1, 10, ink);
                    paint_fill((unsigned)ix, (unsigned)y, (unsigned)hi, 1, ink);
                    paint_fill((unsigned)(ix + hi), (unsigned)y, 1, 10, ink);
                    paint_fill((unsigned)(ix + hi), (unsigned)(y + 9), (unsigned)(10 - hi), 1, ink);
                }
            }
        }
    } else if (c->kind == C_SWITCH) {
        /* two options stacked inside the column: on above off, mono above poly */
        const char *const *opt = sh101_param_info(c->id)->options;
        unsigned value = sh101_param(c->id), top = strcmp(opt[0], "off") == 0;
        ui_box(cx - 26, AREA_MID - 27, 52, 24, opt[top], value == top);
        ui_box(cx - 26, AREA_MID + 1, 52, 24, opt[!top], value != top);
    }
}
static void ui_draw_controls(void)
{
    struct ui_col col[4];
    ui_layout(ui_page, col);
    uint32_t shape = signature(0xC01AU, col, sizeof col) + ui_page;
    if (cache->middle_shape != shape) {
        cache->middle_shape = shape;
        memset(cache->row_cache, 0xff, sizeof cache->row_cache);
        cache->foot_cache[1] = ~0U;
        paint_fill(0, 34, 240, AREA_BOTTOM - 34U, UI_BG);
        if (ui_page == PG_DLY)                    /* the app's links: dly - 1/8 - fdbk */
            for (unsigned i = 1; i < 3; ++i) {
                int a = col[i - 1].x + col[i - 1].w / 2 + KNOB_R + 2, b = col[i].x + col[i].w / 2 - KNOB_R - 2;
                if (b > a) paint_fill((unsigned)a, AREA_MID - 2U, (unsigned)(b - a), 4, UI_ORANGE);
            }
    }
    for (unsigned i = 0; i < 4; ++i) {
        if (!col[i].w) continue;
        uint32_t sig = ui_ctl_sig(ui_page, i, &col[i]);
        if (cache->row_cache[i] == sig) continue;
        cache->row_cache[i] = sig;
        ui_draw_ctl(ui_page, i, &col[i]);
    }
}

/* ---- Oscilloscope under the controls (sound pages) ------------------------------- */
enum { SCOPE_X = 6, SCOPE_W = 228, SCOPE_TOP = 160, SCOPE_H = 50, SCOPE_MID = SCOPE_TOP + SCOPE_H / 2 };
static uint8_t ui_scope_y[SCOPE_W];
static uint32_t ui_scope_gain = 3000;
/* Triggered on a rising zero crossing, auto-scaled (fast up, slow down),
 * about 41 ms across (11 kHz capture, 2 points per pixel). Marking pass only. */
static void ui_scope_update(void)
{
    const int16_t *pcm = sh101_scope();
    if (!pcm) return;
    enum { SPAN = SCOPE_W * 2 };
    unsigned start = 0, peak = 0;
    for (unsigned i = 1; i + SPAN < SH_SCOPE_SAMPLES; ++i)
        if (pcm[i - 1] < 0 && pcm[i] >= 0) { start = i; break; }
    for (unsigned i = 0; i < SPAN; ++i) {
        int v = pcm[start + i];
        unsigned a = (unsigned)(v < 0 ? -v : v);
        if (a > peak) peak = a;
    }
    ui_scope_gain = peak > ui_scope_gain ? peak : ui_scope_gain - (ui_scope_gain >> 4);
    if (ui_scope_gain < 1200U) ui_scope_gain = 1200U;
    int half = SCOPE_H / 2 - 3;
    for (unsigned x = 0; x < SCOPE_W; ++x) {
        int v = pcm[start + 2 * x] * half / (int)ui_scope_gain;
        ui_scope_y[x] = (uint8_t)clamp(SCOPE_MID - v, SCOPE_TOP + 2, SCOPE_TOP + SCOPE_H - 3);
    }
    sh101_scope_arm();
}
static void ui_draw_scope(void)
{
    unsigned live = sh101_gate() != 0;
    uint32_t sig = signature(0x5C0FU + live, ui_scope_y, SCOPE_W);
    if (cache->foot_cache[0] == sig) return;
    cache->foot_cache[0] = sig;
    paint_fill(0, SCOPE_TOP, 240, SCOPE_H, UI_BG);
    if (ui_band_out(SCOPE_TOP, SCOPE_H)) return;
    paint_fill(SCOPE_X, SCOPE_MID, SCOPE_W, 1, UI_CREAM10);
    uint16_t ink = live ? UI_ORANGE : UI_CREAM40;
    for (unsigned x = 0; x < SCOPE_W; ++x) {
        unsigned y = ui_scope_y[x], p = x ? ui_scope_y[x - 1] : y;
        unsigned top = y < p ? y : p, bottom = y < p ? p : y;
        paint_fill(SCOPE_X + x, top, 2, bottom - top + 2U, ink);
    }
}

/* ---- Sequence page: tool strip + piano roll --------------------------------------- */
enum { ROLL_TOP = 64, ROLL_ROWS = 16, ROW_H = 9, ROLL_X = 26, STEP_W = 13, ROLL_BOTTOM = ROLL_TOP + ROLL_ROWS * ROW_H };
static const uint8_t ui_black[12] = {0, 1, 0, 1, 0, 0, 1, 0, 1, 0, 1, 0};
static void ui_draw_tools(void)
{
    /* four cells, one over each knob: step, length, note, bars */
    struct sh_step st = sh101_step(ui_cursor);
    unsigned on = st.len != 0;
    char v[4][8];
    v[0][0] = (char)('1' + ui_cursor / 16U); v[0][1] = '.';
    v[0][2] = (char)('0' + (ui_cursor % 16U + 1U) / 10U); v[0][3] = (char)('0' + (ui_cursor % 16U + 1U) % 10U); v[0][4] = 0;
    unsigned len = on ? st.len : ui_len;
    if (len >= 10U) { v[1][0] = (char)('0' + len / 10U); v[1][1] = (char)('0' + len % 10U); v[1][2] = 0; }
    else { v[1][0] = (char)('0' + len); v[1][1] = 0; }
    if (on) {
        ui_note_name(v[2], st.note);
        unsigned extra = (st.chord[0] != SH_NO_NOTE) + (st.chord[1] != SH_NO_NOTE);
        if (extra) { size_t n = strlen(v[2]); v[2][n] = '+'; v[2][n + 1] = (char)('0' + extra); v[2][n + 2] = 0; }
    } else { v[2][0] = '-'; v[2][1] = 0; }
    sh101_seq_setting_text(SEQ_BARS, v[3]);
    uint32_t s[5] = {ui_cursor, len | (on << 8), on ? st.note : 255U, sh101_seq_setting(SEQ_BARS),
                     (uint32_t)st.chord[0] | ((uint32_t)st.chord[1] << 8)};
    uint32_t sig = signature(0x7002U, s, sizeof s);
    if (cache->middle_cache == sig) return;
    cache->middle_cache = sig;
    paint_fill(0, 34, 240, 28, UI_BG);
    if (ui_band_out(34, 28)) return;
    static const char *const labels[4] = {"step", "len", "note", "bars"};
    for (int k = 0; k < 4; ++k) {
        int x = 2 + k * 60;
        paint_fill((unsigned)x, 36, 56, 24, UI_CREAM10);
        gs_text(&font_small, x + 4, 52, labels[k], UI_ORANGE, UI_CREAM10);
        int vw = (int)gs_width(&font_text, v[k]);
        gs_text(&font_text, x + 52 - vw, 53, v[k], k == 2 && !on ? UI_CREAM40 : UI_CREAM, UI_CREAM10);
    }
}
/* Keeps the 16-semitone window on the notes of the bar in view and on the
 * note being edited (control task, before drawing). */
static void ui_roll_follow(void)
{
    unsigned bar = ui_cursor / 16U, lo = 127, hi = 0, len = sh101_seq_length();
    for (unsigned i = bar * 16U; i < bar * 16U + 16U && i < len; ++i) {
        struct sh_step st = sh101_step(i);
        if (!st.len) continue;
        for (unsigned c = 0; c <= SH_CHORD_EXTRA; ++c) {
            unsigned note = c ? st.chord[c - 1U] : st.note;
            if (note > 127U) continue;
            if (note < lo) lo = note;
            if (note > hi) hi = note;
        }
    }
    struct sh_step at = sh101_step(ui_cursor);
    unsigned focus = at.len ? at.note : ui_last_note;
    int base = (int)ui_roll_lo;
    if (hi >= lo && hi - lo < ROLL_ROWS) {           /* fit the bar's notes */
        if ((int)lo < base) base = (int)lo;
        if ((int)hi > base + ROLL_ROWS - 1) base = (int)hi - (ROLL_ROWS - 1);
    }
    if ((int)focus < base) base = (int)focus;
    if ((int)focus > base + ROLL_ROWS - 1) base = (int)focus - (ROLL_ROWS - 1);
    ui_roll_lo = (unsigned)clamp(base, 0, 127 - (ROLL_ROWS - 1));
}
static uint32_t ui_roll_sig(unsigned bar)
{
    uint32_t s[6] = {bar, ui_roll_lo, ui_cursor, sh101_playing() ? sh101_play_step() + 1U : 0U, sh101_seq_length(), ui_write};
    uint32_t sig = signature(0x9011U, s, sizeof s);
    for (unsigned i = bar ? bar * 16U - 16U : 0U; i < bar * 16U + 16U; ++i) {
        struct sh_step st = sh101_step(i);
        uint32_t cell[4] = {st.note, st.len, i, (uint32_t)st.chord[0] | ((uint32_t)st.chord[1] << 8)};
        sig = signature(sig, cell, sizeof cell);
    }
    return sig;
}
static void ui_draw_roll(void)
{
    unsigned bar = ui_cursor / 16U, len = sh101_seq_length(), first = bar * 16U;
    uint32_t sig = ui_roll_sig(bar);
    if (cache->seq_cache == sig) return;
    cache->seq_cache = sig;
    paint_fill(0, ROLL_TOP - 2U, 240, ROLL_BOTTOM - ROLL_TOP + 5U, UI_BG);
    if (ui_band_out(ROLL_TOP - 2, ROLL_BOTTOM - ROLL_TOP + 5)) return;
    unsigned cur = ui_cursor - first;
    /* rows: keyboard strip + lanes (the cursor's column is lit) */
    for (int r = 0; r < ROLL_ROWS; ++r) {
        unsigned note = ui_roll_lo + (unsigned)(ROLL_ROWS - 1 - r);
        int y = ROLL_TOP + r * ROW_H;
        if (ui_band_out(y, ROW_H)) continue;
        unsigned black = ui_black[note % 12U];
        paint_fill(0, (unsigned)y, ROLL_X - 2U, ROW_H - 1U, black ? UI_CREAM20 : UI_CREAM65);
        uint16_t lane = black ? UI_BG : UI_ROW;
        paint_fill(ROLL_X, (unsigned)y, 16U * STEP_W, ROW_H, lane);
        paint_fill(ROLL_X + cur * STEP_W, (unsigned)y, STEP_W, ROW_H, ui_mix(lane, UI_CREAM, 36));
        if (note % 12U == 0U) {   /* C: label, and a line under the octave */
            char t[6]; ui_note_name(t, note);
            gs_text(&font_small, 2, y + ROW_H - 1, t, UI_BG, UI_CREAM65);
            paint_fill(ROLL_X, (unsigned)(y + ROW_H - 1), 16U * STEP_W, 1, UI_CREAM20);
        }
    }
    /* beat lines; steps past the pattern end are blanked */
    for (unsigned k = 0; k <= 16U; ++k) {
        paint_fill(ROLL_X + k * STEP_W, ROLL_TOP, 1, ROLL_ROWS * ROW_H, (k % 4U) == 0U ? UI_CREAM20 : UI_CREAM10);
        if (k < 16U && first + k >= len) paint_fill(ROLL_X + k * STEP_W + 1U, ROLL_TOP, STEP_W - 1U, ROLL_ROWS * ROW_H, UI_BG);
    }
    /* notes: an orange bar over each note's length. Notes may overlap (a long
     * note held into the next glides); notes from earlier bars that still
     * hold start at the left edge; notes out of view mark the edge. */
    for (unsigned i = first >= 16U ? first - 16U : 0U; i < first + 16U && i < len; ++i) {
        struct sh_step st = sh101_step(i);
        if (!st.len || i + st.len <= first) continue;
        unsigned k = i < first ? 0U : i - first;
        unsigned span = i + st.len - first - k;
        if (k + span > 16U) span = 16U - k;
        int x = ROLL_X + (int)(k * STEP_W) + 1, w = (int)(span * STEP_W) - 1;
        for (unsigned c = 0; c <= SH_CHORD_EXTRA; ++c) {   /* the note, then its chord */
            unsigned note = c ? st.chord[c - 1U] : st.note;
            if (note > 127U) continue;
            int r = (int)ui_roll_lo + ROLL_ROWS - 1 - (int)note;
            if (r < 0 || r >= ROLL_ROWS) {
                paint_fill((unsigned)x + 3U, (unsigned)(r < 0 ? ROLL_TOP - 2 : ROLL_BOTTOM), STEP_W - 7U, 2, UI_ORANGE);
                continue;
            }
            int y = ROLL_TOP + r * ROW_H;
            if (ui_cursor == i) paint_fill((unsigned)x - 1U, (unsigned)y, (unsigned)w + 2U, ROW_H, UI_CREAM);
            paint_fill((unsigned)x, (unsigned)y + 1U, (unsigned)w, ROW_H - 2U, UI_ORANGE);
            if (i >= first) paint_fill((unsigned)x, (unsigned)y + 1U, 2, ROW_H - 2U, UI_CREAM85); /* note start */
        }
    }
    if (sh101_playing() && sh101_play_step() / 16U == bar)   /* playhead */
        paint_fill(ROLL_X + (sh101_play_step() - first) * STEP_W, ROLL_TOP - 2U, 2, ROLL_ROWS * ROW_H + 4U, UI_CREAM);
    /* cursor mark under the lanes, orange while writing */
    paint_fill(ROLL_X + cur * STEP_W + 1U, ROLL_BOTTOM + 1U, STEP_W - 1U, 3, ui_write ? UI_ORANGE : UI_CREAM);
}

/* ---- Header and footer ------------------------------------------------------------- */
/* Battery: the SDK gives the raw ADC of the battery divider (0..1023). No
 * calibration is published, so these two points are placeholders until
 * measured on an FM1 (GLO twice shows the raw value). */
#ifndef SH_BATTERY_EMPTY
#define SH_BATTERY_EMPTY 700
#endif
#ifndef SH_BATTERY_FULL
#define SH_BATTERY_FULL 880
#endif
static void ui_battery_update(unsigned adc)
{
    /* smooth the reading, and move the bars with a little hysteresis */
    static unsigned filt;
    filt = filt ? (filt * 15U + adc * 16U + 8U) / 16U : adc * 16U;
    ui_battery_raw = filt / 16U;
    int span = SH_BATTERY_FULL - SH_BATTERY_EMPTY;
    int level4 = ((int)ui_battery_raw - SH_BATTERY_EMPTY) * 40 / (span > 0 ? span : 1); /* tenths of a bar */
    if (level4 >= (int)ui_battery_level * 10 + 12 && ui_battery_level < 4) ++ui_battery_level;
    else if (level4 < (int)ui_battery_level * 10 - 8 && ui_battery_level > 0) --ui_battery_level;
}
static void ui_draw_header(void)
{
    char bpm[8];
    sh101_seq_setting_text(SEQ_BPM, bpm);
    uint32_t s[4] = {ui_page, (uint32_t)bpm[0] | ((uint32_t)bpm[1] << 8) | ((uint32_t)bpm[2] << 16),
                     sh101_playing(), ui_battery_level};
    uint32_t sig = signature(0x4EAEU, s, sizeof s);
    if (cache->header_cache == sig) return;
    cache->header_cache = sig;
    paint_fill(0, 0, 240, 34, UI_BG);
    if (ui_band_out(0, 34)) return;
    paint_dx = ui_slide / 2;   /* the title moves half as far as the page */
    gs_text(&font_title, 6, 26, ui_titles[ui_page], UI_CREAM, UI_BG);
    paint_dx = 0;
    {   /* pages that share a button (EDIT x3, GLO x2, FX x2): tabs under the
         * title; the orange one glides from the previous tab */
        static const int8_t part[PG_COUNT] = {-1, 0, 1, 2, -1, -1, 0, 1, 0, 1, -1, -1, -1, -1};
        static const int8_t parts[PG_COUNT] = {0, 3, 3, 3, 0, 0, 2, 2, 2, 2, 0, 0, 0, 0};
        static const uint8_t group[PG_COUNT] = {0, 1, 1, 1, 2, 3, 4, 4, 5, 5, 6, 7, 8, 9};
        for (int k = 0; k < parts[ui_page]; ++k) paint_fill((unsigned)(7 + k * 19), 30, 16, 3, UI_CREAM20);
        if (parts[ui_page]) {
            int to = 7 + part[ui_page] * 19, from = to;
            if (group[ui_prev_page] == group[ui_page]) from = 7 + part[ui_prev_page] * 19;
            int at = from + (to - from) * (int)ui_ease(frame_time - ui_page_ms, 220U) / 256;
            paint_fill((unsigned)at, 30, 16, 3, UI_ORANGE);
        }
    }
    /* bpm and battery stay put through page changes (only the card dims them) */
    unsigned page_fade = paint_fade;
    paint_fade = ui_dim;
    /* battery, top right: an outline, a tip and four bars */
    {
        unsigned bx = 212, by = 11, low = ui_battery_level <= 1U;
        uint16_t edge = low ? UI_ORANGE : UI_CREAM65;
        paint_fill(bx, by, 20, 1, edge); paint_fill(bx, by + 11U, 20, 1, edge);
        paint_fill(bx, by, 1, 12, edge); paint_fill(bx + 19U, by, 1, 12, edge);
        paint_fill(bx + 20U, by + 3U, 2, 6, edge);
        for (unsigned k = 0; k < 4U; ++k)
            if (k < ui_battery_level) paint_fill(bx + 2U + k * 4U, by + 2U, 3, 8, low ? UI_ORANGE : UI_CREAM);
    }
    /* bpm, small, left of the battery */
    int x = 204 - (int)gs_width(&font_text, bpm);
    gs_text(&font_text, x, 22, bpm, UI_CREAM, UI_BG);
    x -= (int)gs_width(&font_text, "bpm") + 4;
    gs_text(&font_text, x, 22, "bpm", UI_ORANGE, UI_BG);
    if (sh101_playing()) {               /* play triangle */
        int tx = x - 11;
        for (int r = 0; r < 9; ++r) {
            int w = r < 5 ? r + 1 : 9 - r;
            paint_fill((unsigned)tx, (unsigned)(12 + r), (unsigned)w, 1, UI_ORANGE);
        }
    }
    paint_fade = page_fade;
}
static void ui_draw_footer(void)
{
    if (notice && (int32_t)(frame_time - notice_until) >= 0) notice = NULL;
    if (!paint_rendering) {   /* a notice that appears rises 6 px and fades in */
        if (notice && !ui_notice_seen) ui_notice_ms = frame_time;
        ui_notice_seen = notice != NULL;
    }
    unsigned rise = notice ? ui_ease(frame_time - ui_notice_ms, 160U) : 256U;
    int lift = 6 - (int)(rise * 6U / 256U);
    unsigned seq = ui_page == PG_SEQ;
    unsigned bar = ui_cursor / 16U, bars = sh101_seq_setting(SEQ_BARS);
    unsigned play_bar = sh101_playing() ? sh101_play_step() / 16U : 9U;
    struct sh_step st = sh101_step(ui_cursor);
    unsigned cover = sh101_step_cover(ui_cursor);
    uint32_t s[9] = {ui_cursor, st.note, st.len, cover, ui_len, ui_write, bars | (play_bar << 8), ui_page, rise};
    uint32_t sig = signature(0xF007U, s, sizeof s);
    if (notice) sig = signature(sig, notice, (unsigned)strlen(notice));
    if (cache->hint_cache == sig) return;
    cache->hint_cache = sig;
    paint_fill(0, 214, 240, 26, UI_BG);
    if (ui_band_out(214, 26)) return;
    int x = 6;
    if (ui_page == PG_SAVE || ui_page == PG_LOAD) {
        gs_text(&font_text, x, 232, notice ? notice : (SH101_SAVE || ui_page == PG_LOAD) ? "save: ok    home: back" : "saving is off",
                UI_CREAM65, UI_BG);
        return;
    }
    uint16_t ink = ui_mix(UI_BG, UI_CREAM, rise);
    if (!seq) { if (notice) gs_text(&font_text, x, 232 + lift, notice, ink, UI_BG); return; }
    for (unsigned b = 0; b < 4; ++b) {   /* bars, right */
        uint16_t ink = b >= bars ? UI_CREAM10 : b == play_bar ? UI_ORANGE : b == bar ? UI_CREAM : UI_CREAM40;
        paint_fill(181U + b * 15U, 219, 12, 12, ink);   /* right edge in line with the cells above */
    }
    if (notice) { gs_text(&font_text, x, 232 + lift, notice, ink, UI_BG); return; }
    /* writing on/off (REC); the step details are in the strip above */
    /* one size for both states, centred in the footer, in line with the cells */
    uint16_t pill = ui_write ? UI_ORANGE : UI_CREAM20;
    paint_fill(2, 215, 76, 20, pill);
    gs_center(&font_text, 2 + 38, 230, ui_write ? "rec" : "play only", ui_write ? UI_BG : UI_CREAM, pill);
    (void)st; (void)cover;
}

/* ---- "init patch?" card: rises 8 px and fades in over the page ------------------ */
static void ui_draw_confirm(void)
{
    if (!ui_confirm) return;
    unsigned in = ui_ease(frame_time - ui_confirm_ms, 180U);
    uint32_t sig = signature(0xC0F1U, &in, sizeof in);
    if (cache->hold_cache == sig && !paint_rendering) return;
    cache->hold_cache = sig;
    int lift = 8 - (int)(in * 8U / 256U);
    int x = 8, y = 78 + lift, w = 224, h = 86;
    if (!paint_rendering) { paint_fill((unsigned)x, 76, (unsigned)w, (unsigned)h + 10U, UI_BG); return; }
    unsigned fade = paint_fade;
    paint_fade = 64U + in * 192U / 256U;   /* the card fades in on top, at full brightness */
    paint_fill((unsigned)x, (unsigned)y, (unsigned)w, (unsigned)h, UI_CREAM10);
    paint_fill((unsigned)x, (unsigned)y, (unsigned)w, 3, UI_ORANGE);
    gs_center(&font_title, x + w / 2, y + 36, ui_confirm == CONFIRM_CLEAR ? "clear sequence?" :
              ui_confirm == CONFIRM_RANDOM ? "randomize patch?" : "init patch?",
              UI_CREAM, UI_CREAM10);
    int bw = (w - 12 * 2 - 8) / 2;   /* the two answers fill the card's width */
    ui_box(x + 12, y + 50, bw, 26, "oct- no", 0);
    ui_box(x + 12 + bw + 8, y + 50, bw, 26, ui_confirm == CONFIRM_RANDOM ? "arp yes" : "oct+ yes", 1);
    paint_fade = fade;
}

/* ---- Preset list (PRESETS): the sounds by type, then the user slots ----------- */
enum { LIST_TOP = 40, LIST_ROW = 19, LIST_ROWS = 9 };
static unsigned ui_list_rows(int16_t rows[128])  /* >= 0: preset index; < 0: -(section + 1) */
{
    unsigned n = 0, count = sh101_factory_count();
    const char *section = NULL;
    for (unsigned i = 0; i < count; ++i) {
        const char *type = sh101_factory_type(i);
        if (type != section) { section = type; rows[n++] = (int16_t)-(int)(i + 1); }
        rows[n++] = (int16_t)i;
    }
    rows[n++] = (int16_t)-(int)(count + 1);   /* "user" */
    for (unsigned s = 0; s < SH101_SLOTS; ++s)
        if (sh101_store_used(s)) rows[n++] = (int16_t)(count + s);
    return n;
}
static void ui_draw_list(void)
{
    int16_t rows[128];
    unsigned n = ui_list_rows(rows), count = sh101_factory_count(), sel = 0;
    for (unsigned r = 0; r < n; ++r) if (rows[r] == (int16_t)ui_preset) sel = r;
    int top = (int)sel - 3;                    /* keep the selection near the top third */
    if (top > (int)n - LIST_ROWS) top = (int)n - LIST_ROWS;
    if (top < 0) top = 0;
    uint32_t s2[3] = {ui_preset, (uint32_t)top, n};
    uint32_t sig = signature(0x11570U, s2, sizeof s2);
    if (cache->middle_cache == sig) return;
    cache->middle_cache = sig;
    paint_fill(0, 34, 240, 180, UI_BG);   /* the list runs down to the footer */
    if (ui_band_out(34, 180)) return;
    for (int k = 0; k < LIST_ROWS && top + k < (int)n; ++k) {
        int16_t row = rows[top + k];
        int y = LIST_TOP + k * LIST_ROW;
        if (row < 0) {                         /* a section: orange label and a rule */
            unsigned first = (unsigned)(-row - 1);
            const char *name = first < count ? sh101_factory_type(first) : "user";
            gs_text(&font_small, 10, y + 13, name, UI_ORANGE, UI_BG);
            int w = (int)gs_width(&font_small, name);
            paint_fill((unsigned)(16 + w), (unsigned)(y + 9), (unsigned)(224 - 16 - w), 1, UI_CREAM20);
            continue;
        }
        unsigned on = (unsigned)row == ui_preset;
        char user[10] = "user ";
        if ((unsigned)row >= count) ui_slot_name(user + 5, (unsigned)row - count);
        const char *name = (unsigned)row < count ? sh101_factory_name((unsigned)row) : user;
        if (on) paint_fill(6, (unsigned)y, 228, LIST_ROW - 2U, UI_ORANGE);
        gs_text(&font_text, 16, y + 14, name, on ? UI_BG : UI_CREAM, on ? UI_ORANGE : UI_BG);
    }
    if (n > LIST_ROWS) {                       /* where in the list */
        int track = LIST_ROWS * LIST_ROW, h = track * LIST_ROWS / (int)n, y = LIST_TOP + (track - h) * top / ((int)n - LIST_ROWS);
        paint_fill(236, LIST_TOP, 2, (unsigned)track, UI_CREAM10);
        paint_fill(236, (unsigned)y, 2, (unsigned)h, UI_CREAM40);
    }
}

/* ---- Save / load page -------------------------------------------------------------- */
static void ui_draw_slots(void)
{
    uint32_t s[3] = {ui_page, ui_slot, 0};
    for (unsigned i = 0; i < SH101_SLOTS; ++i) s[2] |= sh101_store_used(i) << i;
    uint32_t sig = signature(0x5A0EU, s, sizeof s);
    if (cache->middle_cache == sig) return;
    cache->middle_cache = sig;
    paint_fill(0, 34, 240, 180, UI_BG);   /* the grid runs down to the footer */
    if (ui_band_out(34, 180)) return;
    for (unsigned i = 0; i < SH101_SLOTS; ++i) {   /* 4 x 4 */
        int x = 8 + (int)(i % 4U) * 57, y = 40 + (int)(i / 4U) * 43;
        unsigned used = sh101_store_used(i), on = i == ui_slot;
        uint16_t bg = on ? UI_ORANGE : UI_CREAM20;
        paint_fill((unsigned)x, (unsigned)y, 52, 39, bg);
        char t[4];
        ui_slot_name(t, i);
        gs_center(&font_title, x + 26, y + 27, t, on ? UI_BG : used ? UI_CREAM : UI_CREAM40, bg);
        if (used) paint_fill((unsigned)x + 20U, (unsigned)y + 33U, 12, 3, on ? UI_BG : UI_ORANGE);
    }
}

/* ---- The page ------------------------------------------------------------------------- */
static void synth_leds(void)
{
    uint32_t bits = 0;
    for (unsigned key = 0; key < 27; ++key) if (ui_key_note[key] != 0xff) bits |= 1U << key;
    uint32_t changed = bits ^ led_cache;
    for (unsigned key = 0; key < 27; ++key) if (changed & (1U << key)) fm1_led_set(key + 14, (bits >> key) & 1U);
    led_cache = bits;
    unsigned beat = sh101_playing() && (sh101_play_step() & 3U) == 0U;
    bits = (1U << ui_page_button[ui_page]) | (beat << PLAY) | ((ui_write != 0) << REC) |
           ((ui_octave < 0 || ui_confirm) << OCT_DOWN) |
           ((ui_octave > 0 || (ui_confirm && ui_confirm != CONFIRM_RANDOM)) << OCT_UP) |
           ((ui_confirm == CONFIRM_RANDOM) << ARP);
    changed = bits ^ button_led_cache;
    for (unsigned key = 0; key < 14; ++key) if (changed & (1U << key)) fm1_led_set(key, (bits >> key) & 1U);
    button_led_cache = (uint16_t)bits;
}
static void ui_draw_confirm(void);
static void synth_draw(void)
{
    static unsigned shown;
    if (!paint_rendering && !shown) { shown = 1; ui_page_ms = frame_time; ui_prev_page = ui_page; } /* after the splash */
    if (!paint_rendering) { synth_leds(); ui_scope_update(); }
    /* A page fades in (from 35 %) over 180 ms: the whole page is repainted
     * each frame until it is done. */
    /* Page change: the new page slides in 14 px from the side you are going
     * (forward from the right, back from the left) and fades up from 35 %,
     * easing out over 220 ms. The whole page is repainted each frame. */
    uint32_t since = frame_time - ui_page_ms;
    unsigned move = ui_ease(since, 220U);
    unsigned fade = since < 220U ? 90U + move * 166U / 256U : 256U;
    int slide = since < 220U ? (ui_page > ui_prev_page ? 1 : -1) * (int)((256U - move) * 14U / 256U) : 0;
    static unsigned last_fade = 256;
    /* Behind a question card the page dims to 20 % as the card comes in. */
    ui_dim = ui_confirm ? 256U - ui_ease(frame_time - ui_confirm_ms, 180U) * 205U / 256U : 256U;   /* to 20 % */
    fade = fade * ui_dim / 256U;
    static int last_slide;
    if (!paint_rendering && (fade != last_fade || slide != last_slide)) cache->title_cache = ~0U;
    if (!paint_rendering) last_slide = slide;
    if (!paint_rendering) last_fade = fade;
    paint_fade = fade;
    if (cache->title_cache != 0x5B102U + ui_page) {   /* page change: clear everything */
        cache->title_cache = 0x5B102U + ui_page;
        paint_fill(0, 0, 240, 240, UI_BG);
        cache->middle_shape = cache->middle_cache = cache->seq_cache = ~0U;
        memset(cache->row_cache, 0xff, sizeof cache->row_cache);
        cache->foot_cache[0] = ~0U;
    }
    ui_slide = slide;
    ui_draw_header();
    paint_dx = slide;
    if (ui_page == PG_SAVE || ui_page == PG_LOAD) ui_draw_slots();
    else if (ui_page == PG_PRESETS) ui_draw_list();
    else if (ui_page == PG_SEQ) { ui_draw_tools(); ui_draw_roll(); }
    else { ui_draw_controls(); ui_draw_scope(); }
    paint_dx = 0;
    ui_draw_footer();
    ui_draw_confirm();
    paint_fade = 256;
#ifdef FM1_HOST_TEST
    for (unsigned k = 0; k < 4; ++k) {
        memset(web_knobs[k], 0, sizeof web_knobs[k]);
        if (ui_page >= PG_SAVE) continue;
        const struct ui_ctl *c = &ui_pages[ui_page][k];
        if (c->kind == C_NONE) continue;
        char value[16] = "";
        if (c->kind == C_SEQ) sh101_seq_setting_text(c->id, value);
        else if (c->kind < C_CURSOR) sh101_param_text(c->id, value);
        strncpy(web_knobs[k][0], ui_label(c), 15);
        strncpy(web_knobs[k][1], value[0] ? value : "-", 15);
    }
#endif
}

/* ---- Startup: the normalbyproxy splash (Figma "240x240px", app/splash.inc) ---------
 *   0 ms     the room photo fades up from black, slowly zooming 108 % -> 100 %
 *   250 ms   the logo is revealed left to right behind a soft edge, rising 8 px
 *   900 ms   www.normalbyproxy.com fades in, rising 5 px
 *   3100 ms  everything fades out into the panel, which then fades in itself.
 * Any button or key skips it (screen.c). Drawn straight into each LCD band. */
#include "splash.inc"
static void splash_rle_row(const uint16_t *rows, const uint8_t *rle, int h, int w, int r, uint8_t *out)
{
    if (r < 0 || r >= h) { memset(out, 0, (size_t)w); return; }
    const uint8_t *p = rle + rows[r];
    for (int x = 0; x < w; ++p) { int n = (*p & 15) + 1; memset(out + x, *p >> 4, (size_t)n); x += n; }
}
static unsigned splash_mix(unsigned a, unsigned b, unsigned t) /* 565 blend, t 0..256 */
{
    return ui_mix((uint16_t)a, (uint16_t)b, t);
}
static void synth_intro_draw(void)
{
    uint32_t t = frame_time - boot_started;
    if (!paint_rendering) { paint_fill(0, 0, 240, 240, UI_BG); return; }   /* every band, every frame */
    unsigned bg_in = ui_ease(t, 700U);
    unsigned zoom_q = 256U + (256U - ui_ease(t, 3400U)) * 20U / 256U;      /* 1.08 -> 1.0, Q8 */
    unsigned logo_in = t > 250U ? ui_ease(t - 250U, 800U) : 0U;
    int rise = 8 - (int)(logo_in * 8U / 256U);
    int edge = -24 + (int)(logo_in * (unsigned)(LOGO_W + 48) / 256U);      /* reveal front, logo x */
    unsigned url_in = t > 900U ? ui_ease(t - 900U, 500U) : 0U;
    int url_rise = 5 - (int)(url_in * 5U / 256U);
    unsigned out = t > 3100U ? 256U - ui_ease(t - 3100U, 450U) : 256U;
    /* background sampling: screen x,y -> the SPLASH_BG source, Q16, centred zoom */
    int step = (int)((65536LL * SPLASH_BG / 240) * 256 / zoom_q);           /* source px per screen px */
    int origin = (int)(SPLASH_BG / 2 * 65536) - 120 * step;
    static uint8_t row_logo[LOGO_W], row_shadow[LOGO_W], row_url[URL_W];
    unsigned stride = paint_end - paint_x;
    for (unsigned y = paint_top; y < paint_top + PAINT_ROWS; ++y) {
        int ly = (int)y - LOGO_Y - rise, uy = (int)y - URL_Y - url_rise;
        splash_rle_row(logo_row, logo_rle, LOGO_H, LOGO_W, ly, row_logo);
        splash_rle_row(logo_row, logo_rle, LOGO_H, LOGO_W, ly - 2, row_shadow);
        splash_rle_row(url_row, url_rle, URL_H, URL_W, uy, row_url);
        int sy = origin + (int)y * step - 32768;
        if (sy < 0) sy = 0;
        int iy = sy >> 16, fy = (sy >> 8) & 255;
        if (iy >= SPLASH_BG - 1) { iy = SPLASH_BG - 2; fy = 255; }
        uint16_t *dst = paint_pixels + (y - paint_top) * stride;
        for (unsigned x = paint_x; x < paint_end; ++x) {
            int sx = origin + (int)x * step - 32768;
            if (sx < 0) sx = 0;
            int ix = sx >> 16, fx = (sx >> 8) & 255;
            if (ix >= SPLASH_BG - 1) { ix = SPLASH_BG - 2; fx = 255; }
            const uint8_t *s0 = splash_bg + iy * SPLASH_BG + ix, *s1 = s0 + SPLASH_BG;
            unsigned top = splash_mix(splash_pal[s0[0]], splash_pal[s0[1]], (unsigned)fx);
            unsigned bot = splash_mix(splash_pal[s1[0]], splash_pal[s1[1]], (unsigned)fx);
            unsigned c = splash_mix(splash_mix(top, bot, (unsigned)fy), 0x0000, 256U - bg_in);
            int lx = (int)x - LOGO_X;
            if (logo_in && lx >= -1 && lx < LOGO_W + 1) {
                int reveal = (edge - lx) * 256 / 24;                         /* soft front */
                unsigned r = reveal <= 0 ? 0U : reveal >= 256 ? 256U : (unsigned)reveal;
                r = r * logo_in / 256U;
                unsigned sh = lx - 1 >= 0 && lx - 1 < LOGO_W ? row_shadow[lx - 1] : 0U;
                unsigned sa = lx >= 0 && lx < LOGO_W ? row_logo[lx] : 0U;
                if (sh) c = splash_mix(c, 0x0000, sh * 256U / 15U * r / 256U);
                if (sa) c = splash_mix(c, UI_CREAM, sa * 256U / 15U * r / 256U);
            }
            int ux = (int)x - URL_X;
            if (url_in && ux >= 0 && ux < URL_W && row_url[ux]) c = splash_mix(c, UI_CREAM, row_url[ux] * 256U / 15U * url_in / 256U);
            dst[x - paint_x] = (uint16_t)splash_mix(UI_BG, c, out);
        }
    }
}

/* ---- Controls ------------------------------------------------------------------------- */
static void synth_start(void)
{
    sh101_init();
    int slot = sh101_store_init();
    if (slot >= 0 && !sh101_store_load((unsigned)slot)) ui_slot = (unsigned)slot;
    else ui_slot = 0;
    ui_preset = slot >= 0 ? sh101_factory_count() + ui_slot : sh101_factory_count() - 1U;
    sh101_commit();
    ui_page = PG_FILTER;
    ui_cursor = 0; ui_len = 1; ui_write = 1; ui_follow = 1; ui_octave = -1;
    ui_home_down = ui_save_down = ui_arp_used = 0;
    ui_arp_down = ui_arp_long = ui_rec_down = ui_rec_long = 0;
    ui_confirm = CONFIRM_NONE;
    ui_nudge = 0; ui_nudge_ms = 0; ui_roll_lo = 36; ui_last_note = 41;
    ui_dice = 0x1234567U;
    memset(ui_scope_y, SCOPE_MID, sizeof ui_scope_y);
    memset(ui_key_note, 0xff, sizeof ui_key_note);
    page = SYNTH;
}
static void ui_open(unsigned target)
{
    if (target == ui_page) return;
    ui_prev_page = ui_page;
    ui_page = target;
    ui_page_ms = fm1_millis();
    ui_random_ok = 0;                                      /* ARP asks again on the new page */
    if (ui_confirm == CONFIRM_RANDOM) ui_confirm = CONFIRM_NONE;
    if (target != PG_SEQ) ui_write = 0;   /* step writing lives on the sequence page */
}
static void ui_edit_ctl(unsigned idx, int detents, unsigned encoder, uint32_t now)
{
    const struct ui_ctl *c = &ui_pages[ui_page][idx];
    char value[16] = "";
    if (c->kind == C_NONE) return;
    if (c->kind == C_CURSOR) {                    /* sequence: the cursor */
        int n = (int)sh101_seq_length();
        ui_cursor = (unsigned)((((int)ui_cursor + detents) % n + n) % n);
        ui_follow = 0;
        return;
    }
    if (c->kind == C_LENGTH) {                    /* the step's length */
        struct sh_step st = sh101_step(ui_cursor);
        if (st.len) {
            sh101_step_length(ui_cursor, (unsigned)clamp((int)st.len + detents, 1, SH_MAX_LEN));
            ui_len = sh101_step(ui_cursor).len;
        } else ui_len = (unsigned)clamp((int)ui_len + detents, 1, SH_MAX_LEN);
        return;
    }
    if (c->kind == C_NOTE) {                      /* the step's pitch */
        struct sh_step st = sh101_step(ui_cursor);
        if (st.len) sh101_step_transpose(ui_cursor, detents);
        else sh101_step_write(ui_cursor, ui_last_note, ui_len);   /* turning on a rest adds a note */
        ui_last_note = sh101_step(ui_cursor).note;
        return;
    }
    if (c->kind == C_SEQ) {
        int d = c->id == SEQ_SWING ? fm_encoder_delta(encoder, (int16_t)detents) : detents;
        sh101_seq_setting_edit(c->id, d);
        sh101_seq_setting_text(c->id, value);
        if (ui_cursor >= sh101_seq_length()) ui_cursor = sh101_seq_length() - 1U;
        ui_say(ui_label(c), value, now);
        return;
    }
    unsigned id = c->id;
    if (id == SH_LFO_RATE && sh101_param(SH_LFO_QUANT)) id = SH_LFO_DIV;
    const struct sh_param_info *info = sh101_param_info(id);
    int d = info->max == 127U ? fm_encoder_delta(encoder, (int16_t)detents) : detents > 0 ? 1 : -1;
    sh101_param_edit(id, d);
    sh101_param_text(id, value);
    ui_say(ui_label(c), value, now);
}
/* PRESETS: the factory sounds, then the user slots that hold something.
 * Turning loads the sound at once (the pattern keeps playing). */
static void ui_preset_step(int dir, uint32_t now)
{
    unsigned factory_n = sh101_factory_count(), total = factory_n + SH101_SLOTS;
    for (unsigned k = 1; k <= total; ++k) {
        unsigned at = (unsigned)(((int)ui_preset + dir * (int)k) % (int)total + (int)total) % total;
        if (at >= factory_n && !sh101_store_used(at - factory_n)) continue;
        if (at < factory_n) sh101_factory_load(at);
        else {
            if (sh101_store_load_sound(at - factory_n)) continue;
            ui_slot = at - factory_n;
        }
        (void)now;
        sh101_all_off();
        ui_preset = at;
        return;
    }
}
/* Writes the note at the cursor; the cursor stays (K1 moves it). */
static void ui_step_write(unsigned note)
{
    sh101_step_write(ui_cursor, note, ui_len);
}
static void synth_controls(const struct fm1_controls *c, uint32_t now)
{
    uint32_t pressed = c->buttons & ~previous_buttons, released = previous_buttons & ~c->buttons;
    ui_battery_update(c->battery);
    previous_buttons = c->buttons;
    previous_keys = c->keys;
    blocked_keys &= c->keys;
    if (pressed && ui_page != PG_SAVE && ui_page != PG_LOAD && !ui_confirm) notice = NULL;

    if (pressed & BUTTON(LFO)) ui_open(PG_LFO);
    if (pressed & BUTTON(EDIT)) ui_open(ui_page == PG_OSC ? PG_MIX : ui_page == PG_MIX ? PG_MODES : PG_OSC);
    if (pressed & BUTTON(SCL)) ui_open(PG_FILTER);
    if (pressed & BUTTON(ENV)) ui_open(PG_ENV);
    if (pressed & BUTTON(GLO)) ui_open(ui_page == PG_MAIN ? PG_VOICE : PG_MAIN);
    if (pressed & BUTTON(FX)) ui_open(ui_page == PG_FX ? PG_DLY : PG_FX);
    if (pressed & BUTTON(SEQ)) { if (ui_page != PG_SEQ) ui_write = 1; ui_open(PG_SEQ); }

    /* SAVE: tap opens the save page (SAVE again stores); hold opens load. */
    if (pressed & BUTTON(SAVE)) { ui_save_down = 1; ui_save_long = 0; ui_save_ms = now; }
    if (ui_save_down && !ui_save_long && now - ui_save_ms >= UI_HOLD_MS) {
        ui_save_long = 1;
        if (ui_page != PG_LOAD) { ui_open(PG_LOAD); notice = NULL; }
    }
    if ((released & BUTTON(SAVE)) && ui_save_down) {
        ui_save_down = 0;
        if (!ui_save_long) {
            char n[4];
            ui_slot_name(n, ui_slot);
            if (ui_page == PG_SAVE) {
                int r = sh101_store_save(ui_slot);
                if (!r) ui_preset = sh101_factory_count() + ui_slot;
                ui_open(PG_FILTER);
                ui_say(r ? (r == -7 ? "saving is off" : "save failed") : "saved to slot", r ? NULL : n, now);
                notice_until = now + 2000U;
            } else if (ui_page == PG_LOAD) {
                if (!sh101_store_load(ui_slot)) {
                    ui_preset = sh101_factory_count() + ui_slot;
                    sh101_all_off();
                    ui_cursor = 0;
                    ui_open(PG_FILTER);
                    ui_say("loaded slot", n, now);
                } else ui_say("slot", "is empty", now);
            } else { ui_open(PG_SAVE); notice = NULL; }
        }
    }
    unsigned seq = ui_page == PG_SEQ;

    /* ARP: a tap asks "randomize patch?" (ARP again: yes, OCT-: no); once
     * answered yes, taps randomize at once until you change page. A hold
     * asks "init patch?" (OCT+ yes, OCT- no). */
    if (pressed & BUTTON(ARP)) { ui_arp_down = 1; ui_arp_long = 0; ui_arp_ms = now; }
    if (ui_arp_down && !ui_arp_long && now - ui_arp_ms >= UI_HOLD_MS) {
        ui_arp_long = 1;
        ui_confirm = CONFIRM_INIT;
        ui_confirm_ms = now;
        notice = NULL;
    }
    if ((released & BUTTON(ARP)) && ui_arp_down) {
        ui_arp_down = 0;
        if (!ui_arp_long && (ui_confirm == CONFIRM_RANDOM || (!ui_confirm && ui_random_ok))) {
            sh101_random_patch(ui_dice += 0x9E3779B9U ^ now);
            ui_say("randomize patch", NULL, now);
            if (ui_confirm == CONFIRM_RANDOM) ui_confirm = CONFIRM_NONE;
            ui_random_ok = 1;
        } else if (!ui_arp_long && !ui_confirm) {
            ui_confirm = CONFIRM_RANDOM;
            ui_confirm_ms = now;
            notice = NULL;
        }
    }
    if (ui_confirm == CONFIRM_RANDOM && (pressed & (BUTTON(OCT_UP) | BUTTON(OCT_DOWN)))) {
        if (pressed & BUTTON(OCT_DOWN)) {        /* no; OCT+ is not an answer here */
            ui_say("patch kept", NULL, now);
            ui_confirm = CONFIRM_NONE;
        }
        pressed &= ~(BUTTON(OCT_UP) | BUTTON(OCT_DOWN));
    }
    if (ui_confirm && (pressed & (BUTTON(OCT_UP) | BUTTON(OCT_DOWN)))) {
        unsigned yes = (pressed & BUTTON(OCT_UP)) != 0;
        if (ui_confirm == CONFIRM_CLEAR) {
            if (yes) sh101_pattern_clear();
            ui_say(yes ? "sequence cleared" : "sequence kept", NULL, now);
        } else {
            if (yes) sh101_init_patch();
            ui_say(yes ? "init patch" : "patch kept", NULL, now);
        }
        ui_confirm = CONFIRM_NONE;
        /* the page comes straight back: no transition after an answer */
        pressed &= ~(BUTTON(OCT_UP) | BUTTON(OCT_DOWN));   /* the answer is not an octave change */
    }

    /* HOME: on the sequence page, tap clears the step, hold the pattern.
     * On save/load: back. */
    if (pressed & BUTTON(HOME)) { ui_home_down = 1; ui_home_long = 0; ui_home_ms = now; ui_arp_used = 0; }
    if (ui_home_down && !ui_home_long && !ui_arp_used && now - ui_home_ms >= UI_HOLD_MS && seq) {
        ui_home_long = 1;
        sh101_pattern_clear();
        ui_say("clear all", NULL, now);
    }
    if ((released & BUTTON(HOME)) && ui_home_down) {
        ui_home_down = 0;
        if (!ui_home_long && !ui_arp_used) {
            if (ui_page == PG_SAVE || ui_page == PG_LOAD) { ui_open(PG_FILTER); notice = NULL; }
            else if (ui_page == PG_PRESETS) ui_open(ui_browse_from);
            else if (seq) sh101_step_clear(ui_cursor);
        }
    }

    /* REC: on the sequence page, keys write (default) or just play;
     * elsewhere it opens the sequence page. */
    if (pressed & BUTTON(REC)) {
        if (!seq) { ui_open(PG_SEQ); seq = 1; ui_write = 1; }
        else ui_write = !ui_write;
    }
    /* SEQ: opens the sequence page; held, it asks "clear sequence?". */
    if (pressed & BUTTON(SEQ)) { ui_rec_down = 1; ui_rec_long = 0; ui_rec_ms = now; }
    if (ui_rec_down && !ui_rec_long && now - ui_rec_ms >= UI_HOLD_MS) {
        ui_rec_long = 1;
        ui_confirm = CONFIRM_CLEAR;
        ui_confirm_ms = now;
        notice = NULL;
    }
    if (released & BUTTON(SEQ)) ui_rec_down = 0;
    if (pressed & BUTTON(PLAY)) {
        sh101_play(!sh101_playing());
    }
    if (pressed & (BUTTON(OCT_DOWN) | BUTTON(OCT_UP)))
        ui_octave = clamp(ui_octave + !!(pressed & BUTTON(OCT_UP)) - !!(pressed & BUTTON(OCT_DOWN)), -2, 2);

    /* SELECT: bpm.  ALGO: pages.  PRESETS: saved presets. */
    if (c->encoders[0]) {
        char t[8];
        sh101_seq_setting_edit(SEQ_BPM, fm_encoder_delta(0, c->encoders[0]));
        sh101_seq_setting_text(SEQ_BPM, t);
        ui_say("bpm", t, now);
    }
    if (c->encoders[1] && ui_page <= PG_SEQ) {
        unsigned next = (unsigned)clamp((int)ui_page + (c->encoders[1] > 0 ? 1 : -1), 0, PG_SEQ);
        ui_open(next);
        if (next == PG_SEQ) ui_write = 1;
        seq = ui_page == PG_SEQ;
    }
    /* PRESETS: the first detent opens the list, the next ones load sounds.
     * The list goes back to the page it came from 3 s after the last turn. */
    if (c->encoders[6] && ui_page != PG_SAVE && ui_page != PG_LOAD) {
        if (ui_page != PG_PRESETS) { ui_browse_from = ui_page; ui_open(PG_PRESETS); notice = NULL; }
        else ui_preset_step(c->encoders[6] > 0 ? 1 : -1, now);
        ui_browse_ms = now;
    }
    if (ui_page == PG_PRESETS && now - ui_browse_ms >= 3000U) ui_open(ui_browse_from);
    /* K1-K4: the page (or the slot on save/load). */
    for (unsigned e = 2; e < 6; ++e) {
        if (!c->encoders[e]) continue;
        if (ui_page == PG_SAVE || ui_page == PG_LOAD)
            ui_slot = (unsigned)clamp((int)ui_slot + c->encoders[e], 0, SH101_SLOTS - 1);
        else ui_edit_ctl(e - 2U, c->encoders[e], e, now);
    }

    /* Keys: F3..G5 shifted by octaves (default one down: F2..G4). */
    uint32_t keys = c->keys & ~blocked_keys;
    for (unsigned key = 0; key < 27; ++key) {
        if (ui_key_note[key] != 0xff && !(keys & (1U << key))) {
            sh101_key(ui_key_note[key], 0);
            ui_key_note[key] = 0xff;
            ui_write_keys &= ~(1U << key);
        }
        if ((keys & (1U << key)) && ui_key_note[key] == 0xff) {
            int note = clamp(53 + (int)key + 12 * ui_octave, 0, 127);
            sh101_key((unsigned)note, 1);
            ui_key_note[key] = (uint8_t)note;
            ui_last_note = (unsigned)note;
            if (ui_write && seq) {
                /* POLY: a key pressed while an earlier written key is still
                 * down joins that step as a chord (the app's heldChord). */
                if (sh101_param(SH_POLY) && ui_write_keys) sh101_step_add_note(ui_chord_step, (unsigned)note);
                else { ui_chord_step = ui_cursor; ui_step_write((unsigned)note); }
                ui_write_keys |= 1U << key;
            }
        }
    }
    ui_roll_follow();
    sh101_commit();
}
