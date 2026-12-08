/* SPDX-License-Identifier: GPL-3.0-only WITH GPL-3.0-linking-exception */
/* Panel integration test: links the complete simulator natively and drives
 * the real screen.c + sh101_ui.inc as the FM1 panel would. Writes a PNG of
 * every page next to the binary. */
#include "instrument.h"
#include "sh101.h"
#include "sh101_store.h"
#include <math.h>
#include <stdio.h>
#include <string.h>

void sim_boot(unsigned clear);
void sim_control(unsigned kind, unsigned index, int value);
const float *sim_render(void);
const uint8_t *sim_state(void);
const uint16_t *sim_pixels(void);
uint8_t *sim_flash(void);
uint8_t *sim_file(void);
int sim_midi_from(unsigned source, unsigned bytes);

enum { OCT_DOWN, OCT_UP, FX, SCL, ENV, LFO, EDIT, GLO, HOME, SAVE, ARP, SEQ, PLAY, REC };
enum { PAGE_SYNTH = 19 };
enum { ENC_SELECT, ENC_ALGO, ENC_K1, ENC_K2, ENC_K3, ENC_K4, ENC_PRESETS };
static int failures;
static const char *dir;
#define CHECK(cond, ...) do { if (!(cond)) { ++failures; printf("FAIL: "); printf(__VA_ARGS__); printf("\n"); } } while (0)

static double render(double seconds)
{
    unsigned blocks = (unsigned)(seconds * 44100 / FM1_BLOCK_FRAMES);
    double e = 0;
    for (unsigned b = 0; b < blocks; ++b) {
        const float *pcm = sim_render();
        for (unsigned i = 0; i < FM1_BLOCK_WORDS; ++i) e += (double)pcm[i] * pcm[i];
    }
    return blocks ? sqrt(e / (blocks * FM1_BLOCK_WORDS)) : 0;
}
static void button(unsigned b, int down) { sim_control(0, b, down); render(0.03); }
static void tap(unsigned b) { button(b, 1); button(b, 0); }
static void key(unsigned k, int down) { sim_control(1, k, down); render(0.03); }
static void turn(unsigned encoder, int detents) { sim_control(2, encoder, detents); render(0.05); }
static unsigned page(void) { return sim_state()[1]; }
static unsigned led(unsigned index) { return sim_state()[168 + index]; }

/* ---- PNG (stored deflate: no zlib needed) ---- */
static uint32_t crc_table[256];
static uint32_t crc(uint32_t c, const uint8_t *p, size_t n)
{
    if (!crc_table[1]) for (uint32_t i = 0; i < 256; ++i) { uint32_t v = i; for (int k = 0; k < 8; ++k) v = v & 1 ? 0xEDB88320U ^ (v >> 1) : v >> 1; crc_table[i] = v; }
    c = ~c; while (n--) c = crc_table[(c ^ *p++) & 255] ^ (c >> 8); return ~c;
}
static void be32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v; }
static void chunk(FILE *f, const char *type, const uint8_t *data, uint32_t n)
{
    uint8_t h[8]; be32(h, n); memcpy(h + 4, type, 4); fwrite(h, 1, 8, f);
    if (n) fwrite(data, 1, n, f);
    uint32_t c = crc(0, (const uint8_t *)type, 4); c = crc(c, data, n);
    uint8_t t[4]; be32(t, c); fwrite(t, 1, 4, f);
}
static void write_png(const char *path, const uint16_t *rgb565, unsigned scale)
{
    unsigned w = 240 * scale, h = 240 * scale, row = 1 + w * 3;
    static uint8_t raw[(1 + 720 * 3) * 720], z[(1 + 720 * 3) * 720 + 720 * 8 + 64];
    for (unsigned y = 0; y < h; ++y) {
        raw[y * row] = 0;
        for (unsigned x = 0; x < w; ++x) {
            uint16_t p = rgb565[(y / scale) * 240 + x / scale];
            uint8_t *o = raw + y * row + 1 + x * 3;
            o[0] = (uint8_t)(((p >> 11) & 31) * 255 / 31); o[1] = (uint8_t)(((p >> 5) & 63) * 255 / 63); o[2] = (uint8_t)((p & 31) * 255 / 31);
        }
    }
    size_t n = (size_t)row * h, at = 0, zn = 0;
    z[zn++] = 0x78; z[zn++] = 0x01;
    while (at < n) {
        size_t len = n - at > 65535 ? 65535 : n - at;
        z[zn++] = at + len == n; z[zn++] = (uint8_t)len; z[zn++] = (uint8_t)(len >> 8);
        z[zn++] = (uint8_t)~len; z[zn++] = (uint8_t)(~len >> 8);
        memcpy(z + zn, raw + at, len); zn += len; at += len;
    }
    uint32_t a = 1, b = 0;
    for (size_t i = 0; i < n; ++i) { a = (a + raw[i]) % 65521; b = (b + a) % 65521; }
    be32(z + zn, (b << 16) | a); zn += 4;
    FILE *f = fopen(path, "wb");
    if (!f) return;
    fwrite("\x89PNG\r\n\x1a\n", 1, 8, f);
    uint8_t ihdr[13]; be32(ihdr, w); be32(ihdr + 4, h); ihdr[8] = 8; ihdr[9] = 2; ihdr[10] = ihdr[11] = ihdr[12] = 0;
    chunk(f, "IHDR", ihdr, 13); chunk(f, "IDAT", z, (uint32_t)zn); chunk(f, "IEND", NULL, 0);
    fclose(f);
}
static void capture(const char *name)
{
    render(0.3);
    char path[512];
    snprintf(path, sizeof path, "%s/%s.png", dir, name);
    write_png(path, sim_pixels(), 2);
}
static unsigned count_color(uint16_t color, unsigned x0, unsigned y0, unsigned x1, unsigned y1)
{
    unsigned n = 0;
    for (unsigned y = y0; y < y1; ++y) for (unsigned x = x0; x < x1; ++x) n += sim_pixels()[y * 240 + x] == color;
    return n;
}

int main(int argc, char **argv)
{
    dir = argc > 1 ? argv[1] : ".";
    sim_boot(1);
    render(2.5); /* intro */
    CHECK(page() == PAGE_SYNTH, "boot did not land on the synth (page %u)", page());
    CHECK(render(0.5) == 0, "noise at idle");
    capture("page_filter");
    CHECK(count_color(0xFFDE, 0, 0, 120, 30) > 100, "title not drawn in cream");
    CHECK(count_color(0xE342, 0, 56, 240, 150) > 500, "no orange faders");

    /* A page change is instant (no transition): the new title is already
     * full cream on the next frame, and nothing changes after. */
    tap(ENV);
    unsigned early = count_color(0xFFDE, 0, 0, 160, 30);
    render(0.3);
    unsigned late = count_color(0xFFDE, 0, 0, 160, 30);
    printf("page change: %u cream title pixels at 60 ms, %u at 360 ms\n", early, late);
    CHECK(early == late && late > 100, "page change not instant (%u / %u)", early, late);

    /* Pages. */
    static const struct { unsigned button; const char *name; } pages[] = {
        {LFO, "page_lfo"}, {EDIT, "page_oscillator"}, {EDIT, "page_mixer"}, {EDIT, "page_modes"}, {ENV, "page_envelope"},
        {GLO, "page_main"}, {GLO, "page_voice"}, {FX, "page_fx"}, {FX, "page_delay"}, {SEQ, "page_sequence"}, {SCL, "page_filter2"},
    };
    for (unsigned i = 0; i < sizeof pages / sizeof pages[0]; ++i) {
        tap(pages[i].button);
        CHECK(led(pages[i].button), "%s: page LED off", pages[i].name);
        capture(pages[i].name);
    }

    /* Keys play the voice; the scope under the controls shows it. */
    tap(SCL);
    key(7, 1);
    double k = render(0.6);
    capture("page_filter_scope");
    CHECK(count_color(0xE342, 0, 160, 240, 210) > 150, "scope trace not drawn");
    CHECK(k > 0.02 && led(14 + 7), "key silent (rms %.4f)", k);
    key(7, 0);
    render(1.0);

    /* POLY on the voice page (GLO twice): a chord written on the sequence
     * page lands on one step. */
    tap(GLO); tap(GLO);
    turn(ENC_K1, 1);
    CHECK(sh101_param(SH_POLY) == 1, "K1 on the voice page did not select poly");
    tap(SEQ);
    key(7, 1); key(11, 1); key(14, 1); key(14, 0); key(11, 0); key(7, 0);
    {
        struct sh_step st = sh101_step(0);
        CHECK(st.len && st.chord[0] != SH_NO_NOTE && st.chord[1] != SH_NO_NOTE, "chord not written: %u %u %u",
              st.note, st.chord[0], st.chord[1]);
        capture("poly_chord_roll");
    }
    tap(HOME);                            /* clear it again (the cursor stayed on step 0) */
    tap(GLO); tap(GLO);
    turn(ENC_K1, -1);
    CHECK(sh101_param(SH_POLY) == 0, "back to mono");
    tap(SCL);

    /* MIDI in (USB) plays the synth. */
    {
        uint8_t *m = sim_file();
        m[0] = 0x92; m[1] = 45; m[2] = 100;
        CHECK(sim_midi_from(1, 3) == 0, "midi post");
        double midi = render(0.5);
        CHECK(midi > 0.02, "MIDI note silent (rms %.4f)", midi);
        m[0] = 0x82; m[1] = 45; m[2] = 0;
        sim_midi_from(1, 3);
        render(1.0);
        CHECK(render(0.3) < 0.01, "MIDI note-off did not release");
    }

    /* Filter page: K1 = cutoff. */
    unsigned cut = sh101_param(SH_CUTOFF);
    turn(ENC_K1, -3);
    CHECK(sh101_param(SH_CUTOFF) < cut, "K1 did not lower the cutoff");
    turn(ENC_K2, 5);
    CHECK(sh101_param(SH_RES) > 6, "K2 did not raise the resonance");
    capture("page_filter_edited");

    /* Sequence page: keys write at the cursor and advance it; K1 moves the
     * cursor, K2 sets the length, K3 the note, HOME clears. */
    tap(SEQ);
    CHECK(led(SEQ) && led(REC), "sequence page opens writing");
    turn(ENC_K2, 1);                      /* next notes 2 steps long */
    key(0, 1); key(0, 0);                 /* F3 - 12 = F2 (41) at step 0 */
    CHECK(sh101_step(0).note == 41, "key did not write at the cursor");
    key(2, 1); key(2, 0);                 /* the cursor stays: G2 replaces it */
    CHECK(sh101_step(0).note == 43 && sh101_step(1).len == 0, "cursor moved after writing");
    key(0, 1); key(0, 0);                 /* back to F2 */
    turn(ENC_K1, 2);
    key(4, 1); key(4, 0);                 /* A2 (45) at step 2 */
    turn(ENC_K2, -1);                     /* ... and length 1 again */
    turn(ENC_K1, 2);
    key(7, 1); key(7, 0);                 /* C3 (48) at step 4 */
    CHECK(sh101_step(0).note == 41 && sh101_step(0).len == 2, "step 0: %u/%u", sh101_step(0).note, sh101_step(0).len);
    CHECK(sh101_step(2).note == 45 && sh101_step(4).note == 48, "steps 2/4: %u %u", sh101_step(2).note, sh101_step(4).note);
    turn(ENC_K1, 4);                      /* cursor 4 -> 8 */
    key(12, 1); key(12, 0);               /* 53 at step 8 */
    turn(ENC_K2, 3);
    turn(ENC_K3, 2);                      /* pitch up two semitones */
    CHECK(sh101_step(8).note == 55 && sh101_step(8).len == 4, "step 8: %u/%u", sh101_step(8).note, sh101_step(8).len);
    capture("steps_written");
    turn(ENC_K1, -4);                     /* step 4 */
    tap(HOME);
    CHECK(sh101_step(4).len == 0, "HOME did not clear step 4");
    /* SELECT sets the tempo; ALGO steps through the pages. */
    turn(ENC_SELECT, 1);
    CHECK(sh101_seq_setting(SEQ_BPM) == 121, "SELECT bpm: %u", sh101_seq_setting(SEQ_BPM));
    turn(ENC_SELECT, -1);
    turn(ENC_ALGO, -1);
    CHECK(led(GLO) || led(FX), "ALGO did not leave the sequence page");
    tap(SEQ);

    /* PLAY runs the pattern. */
    tap(PLAY);
    double seq = render(2.0);
    CHECK(sh101_playing() && seq > 0.01, "sequence silent (rms %.4f)", seq);
    capture("playing");
    tap(PLAY);
    CHECK(!sh101_playing(), "PLAY did not stop");
    render(1.0);

    /* Dice, init patch. */
    uint8_t before[SH101_STATE_BYTES], after[SH101_STATE_BYTES];
    sh101_state_save(before);
    tap(ARP);                             /* asks first */
    sh101_state_save(after);
    CHECK(!memcmp(before, after, SH_PARAMS) && led(ARP), "ARP randomized without asking");
    capture("random_question");
    tap(OCT_DOWN);                        /* no */
    sh101_state_save(after);
    CHECK(!memcmp(before, after, SH_PARAMS), "OCT- (no) randomized");
    tap(ARP); tap(ARP);                   /* ask, then ARP again: yes */
    sh101_state_save(after);
    CHECK(memcmp(before, after, SH_PARAMS), "dice did not change the patch");
    memcpy(before, after, sizeof before);
    tap(ARP);                             /* answered on this page: no question now */
    sh101_state_save(after);
    CHECK(memcmp(before, after, SH_PARAMS), "second ARP on the same page asked again");
    tap(GLO); tap(SEQ);                   /* another page: it asks again */
    memcpy(before, after, sizeof before);
    tap(ARP);
    sh101_state_save(after);
    CHECK(!memcmp(before, after, SH_PARAMS), "ARP did not ask again after a page change");
    tap(OCT_DOWN);
    CHECK(sh101_param(SH_VOLUME) == before[SH_VOLUME], "dice touched the volume");
    /* Hold ARP: "init patch?" - OCT- answers no, OCT+ yes (no octave change). */
    uint8_t dice[SH101_STATE_BYTES]; sh101_state_save(dice);
    button(ARP, 1); render(0.8); button(ARP, 0);
    CHECK(led(OCT_UP) && led(OCT_DOWN), "init question: OCT LEDs");
    tap(OCT_DOWN);
    sh101_state_save(after);
    CHECK(!memcmp(dice, after, SH_PARAMS), "OCT- (no) changed the patch");
    button(ARP, 1); render(0.8); button(ARP, 0);
    capture("init_question");
    tap(OCT_UP);
    CHECK(sh101_param(SH_CUTOFF) == sh101_param_info(SH_CUTOFF)->def, "OCT+ (yes): no init patch");
    CHECK(sh101_step(0).len == 2, "init patch cleared a step");
    key(0, 1); key(0, 0);   /* the octave is unchanged: key 0 is still F2 */
    CHECK(sh101_step(5).note == 41 || sh101_step(0).note == 41, "answering changed the octave");

    /* Save to slot 3, change things, reboot: the newest slot comes back. */
    sh101_param_set(SH_RES, 99);
    tap(SAVE);
    CHECK(led(SAVE), "save page LED");
    turn(ENC_K1, 2);
    capture("page_save");
    tap(SAVE);
    CHECK(sh101_store_used(2), "slot 3 not saved");
    {   /* slots 3 and 4 share a sector: saving 4 keeps 3; 16 slots in all */
        uint8_t before3[SH101_STATE_BYTES]; sh101_state_save(before3);
        CHECK(sh101_store_save(3) == 0 && sh101_store_used(2) && sh101_store_used(3), "partner slot lost");
        CHECK(sh101_store_save(15) == 0 && sh101_store_used(15), "slot 16");
        CHECK(sh101_store_load(2) == 0, "slot 3 unreadable after its partner was saved");
        tap(SAVE); capture("page_save16"); tap(HOME);
    }
    unsigned saved_res = sh101_param(SH_RES);
    sh101_param_set(SH_RES, 3);
    sh101_pattern_clear();
    sim_boot(2);                            /* reboot, keep Flash */
    render(2.5);
    CHECK(sh101_param(SH_RES) == saved_res && sh101_step(0).note == 41 && sh101_step(8).len == 4,
          "reboot did not restore slot 3 (res %u, step0 %u)", sh101_param(SH_RES), sh101_step(0).note);
    /* PRESETS: past the last user slot it wraps to the factory sounds, and
     * back again to user 3; only the sound changes, not the pattern. */
    turn(ENC_PRESETS, 1);                 /* first detent: opens the list, loads nothing */
    CHECK(sh101_param(SH_RES) == saved_res, "opening the list changed the sound");
    turn(ENC_PRESETS, 1);
    CHECK(sh101_param(SH_MIX_SUB) == 127 && sh101_step(0).note == 41, "PRESETS did not load factory 1 (sub bass)");
    capture("preset_list");
    sh101_param_set(SH_RES, 1);
    turn(ENC_PRESETS, -1);
    CHECK(sh101_param(SH_RES) == saved_res, "PRESETS did not load user 3");
    render(3.5);                          /* the list closes by itself */
    CHECK(led(SCL), "the list did not go back to the page it came from (filter)");
    turn(ENC_PRESETS, 1);                 /* open the list again */
    for (unsigned i = 0; i < sh101_factory_count(); ++i) {   /* every factory sound plays */
        turn(ENC_PRESETS, 1);
        key(7, 1);
        double level = render(0.4);
        key(7, 0);
        render(0.6);
        CHECK(level > 0.005 || !strcmp(sh101_factory_name(i), "noise hat"), "factory sound %u silent (%.4f)", i, level);
    }
    sh101_init_patch();                   /* let the last sound's echo die out */
    render(14.0);
    /* Hold SEQ: "clear sequence?" - OCT- keeps it, OCT+ clears it. */
    tap(SEQ);
    button(SEQ, 1); render(0.8); button(SEQ, 0);
    capture("clear_question");
    tap(OCT_DOWN);
    CHECK(sh101_step(0).len != 0, "OCT- (no) cleared the sequence");
    CHECK(led(REC), "holding SEQ toggled writing");
    button(SEQ, 1); render(0.8); button(SEQ, 0);
    tap(OCT_UP);
    CHECK(sh101_step(0).len == 0 && sh101_step(8).len == 0, "OCT+ (yes) did not clear the sequence");
    /* Load page: hold SAVE. */
    button(SAVE, 1); render(0.8); button(SAVE, 0);
    capture("page_load");
    tap(HOME);
    CHECK(page() == PAGE_SYNTH, "HOME from load");

    /* The groovebox engine is muted behind the panel. */
    CHECK(groove_factory_load(1) == 0, "factory load");
    const uint8_t start = 0xfa, note[3] = {0x90, 60, 100};
    groove_midi_local(&start, 1); groove_midi_local(note, 3);
    double engine = render(2.0);
    CHECK(engine < 1e-6, "instrument audio leaked (rms %.6f)", engine);

    /* Splash: the room fades up, the logo comes in, the URL, then the panel. */
    sim_boot(3);
    render(0.15); capture("splash_1_start");
    render(0.35); capture("splash_2_logo");
    render(0.6); capture("splash_3_full");
    unsigned cream = count_color(0xFFDE, 18, 60, 222, 182);
    printf("splash: %u cream logo pixels at full\n", cream);
    CHECK(cream > 3000, "splash logo not drawn (%u)", cream);
    render(2.9); capture("splash_4_panel");
    CHECK(count_color(0xFFDE, 18, 60, 222, 182) < cream / 4, "the splash did not hand over to the panel");
    sim_boot(3); render(0.3); tap(PLAY); render(0.5);
    CHECK(count_color(0xFFDE, 0, 0, 240, 30) > 50, "a button did not skip the splash");

    printf(failures ? "\n%d FAILURE(S)\n" : "\nALL PANEL TESTS PASSED\n", failures);
    return failures != 0;
}
