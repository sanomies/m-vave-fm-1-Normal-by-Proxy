/* SPDX-License-Identifier: GPL-3.0-only WITH GPL-3.0-linking-exception */
/* Panel integration test: links the complete browser simulator natively and
 * drives the real screen.c as the panel would. Writes LCD captures (raw
 * RGB565, 240x240) next to the binary. */
#include "instrument.h"
#include "dub_siren.h"
#include <math.h>
#include <stdio.h>
#include <string.h>

void sim_boot(unsigned clear);
void sim_control(unsigned kind, unsigned index, int value);
const float *sim_render(void);
const uint8_t *sim_state(void);
const uint16_t *sim_pixels(void);
const char *sim_knobs(void);

enum { OCT_DOWN, OCT_UP, FX, SCL, ENV, LFO, EDIT, GLO, HOME, SAVE, ARP, SEQ, PLAY, REC };
enum { PAGE_SIREN = 19 };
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
static void button(unsigned b, int down) { sim_control(0, b, down); render(0.02); }
static void tap(unsigned b) { button(b, 1); button(b, 0); }
static void key(unsigned k, int down) { sim_control(1, k, down); render(0.01); }
static void turn(unsigned encoder, int detents) { sim_control(2, encoder, detents); render(0.05); }
static unsigned page(void) { return sim_state()[1]; }
static unsigned led(unsigned index) { return sim_state()[168 + index]; }
static const char *knob_value(unsigned col) { return sim_knobs() + col * 32 + 16; }
static void capture(const char *name)
{
    render(0.25);
    char path[512];
    snprintf(path, sizeof path, "%s/%s.raw", dir, name);
    FILE *f = fopen(path, "wb");
    if (f) { fwrite(sim_pixels(), 2, 240 * 240, f); fclose(f); }
}

int main(int argc, char **argv)
{
    dir = argc > 1 ? argv[1] : ".";
    sim_boot(1);
    render(1.5); /* boot logo */
    CHECK(page() == PAGE_SIREN, "boot did not land on the siren (page %u)", page());
    CHECK(render(0.5) < 1e-6, "noise at idle");
    capture("lcd_idle");

    /* PLAY is the trigger; keys play it too. */
    button(PLAY, 1);
    double trig = render(1.0);
    CHECK(trig > 0.05 && led(PLAY), "PLAY trigger silent (rms %.4f)", trig);
    capture("lcd_trigger");
    button(PLAY, 0);
    double tail = render(1.0);
    printf("trigger rms %.3f, echo tail after release %.3f\n", trig, tail);
    CHECK(tail > trig * 0.2, "no echo tail");
    tap(HOME);
    CHECK(render(0.3) < 1e-6, "HOME did not kill");

    key(7, 1);
    double k = render(0.8);
    CHECK(k > 0.05 && led(14 + 7), "key silent");
    key(7, 0);
    tap(HOME);

    /* Knobs: K3 = echo time, K4 = feedback, SELECT = pitch, PRESETS = warble. */
    /* One detent at a time (multi-detent turns are accelerated). */
    turn(4, -1); turn(4, -1); turn(4, -1);
    CHECK(!strcmp(knob_value(2), "350MS"), "K3 echo: %s", knob_value(2));
    turn(5, 1); turn(5, 1);
    CHECK(!strcmp(knob_value(3), "82%"), "K4 feedback: %s", knob_value(3));
    turn(0, 2); turn(6, -35);

    /* ENV: hold + any knob sets the spring level; tap toggles off / back. */
    CHECK(dub_siren_param(DUB_SPRING) == 40, "spring default %u", dub_siren_param(DUB_SPRING));
    char rate[16]; strcpy(rate, knob_value(0));
    button(ENV, 1); turn(2, 1); turn(2, 1);
    capture("lcd_env_held");
    button(ENV, 0);
    CHECK(dub_siren_param(DUB_SPRING) == 42, "hold ENV + K1: spring %u", dub_siren_param(DUB_SPRING));
    CHECK(!strcmp(knob_value(0), rate), "K1 changed RATE while ENV was held");
    tap(ENV);
    CHECK(dub_siren_param(DUB_SPRING) == 0 && !led(ENV), "ENV tap did not turn the spring off");
    tap(ENV);
    CHECK(dub_siren_param(DUB_SPRING) == 42 && led(ENV), "ENV tap did not restore 42%%");

    /* LFO button = waveform, EDIT tap = LFO shape; boxes flash on change. */
    char before[12]; dub_siren_param_text(DUB_SHAPE, before);
    tap(LFO); render(0.1); /* 300 ms flash; capture() would wait past it */
    unsigned flash = 0;
    for (unsigned y = 142; y < 158; ++y) for (unsigned x = 5; x < 117; ++x) flash += sim_pixels()[y * 240 + x] == 0xfd80;
    {   /* keep a picture of the flash */
        char path[512]; snprintf(path, sizeof path, "%s/lcd_box_flash.raw", dir);
        FILE *f = fopen(path, "wb"); if (f) { fwrite(sim_pixels(), 2, 240 * 240, f); fclose(f); }
    }
    render(0.4); capture("lcd_edited");
    unsigned steady = 0;
    for (unsigned y = 142; y < 158; ++y) for (unsigned x = 5; x < 117; ++x) steady += sim_pixels()[y * 240 + x] == 0xfd80;
    printf("wave box: %u bright pixels while flashing, %u after\n", flash, steady);
    CHECK(flash > 1000 && steady < 500, "wave box flash (%u / %u)", flash, steady);
    char now_shape[12]; dub_siren_param_text(DUB_SHAPE, now_shape);
    CHECK(!strcmp(before, now_shape), "LFO button changed the LFO shape");
    tap(EDIT);
    dub_siren_param_text(DUB_SHAPE, now_shape);
    CHECK(strcmp(before, now_shape), "EDIT tap did not change the LFO shape");
    /* EDIT hold: LFO restart <-> free, without changing the shape. */
    CHECK(dub_siren_param(DUB_LFO_FREE) == 0, "LFO starts in restart mode");
    button(EDIT, 1); render(0.6);
    CHECK(dub_siren_param(DUB_LFO_FREE) == 1 && led(EDIT), "EDIT hold did not set FREE");
    capture("lcd_lfo_free");
    button(EDIT, 0);
    char after_hold[12]; dub_siren_param_text(DUB_SHAPE, after_hold);
    CHECK(!strcmp(after_hold, now_shape), "EDIT hold also changed the shape");
    button(EDIT, 1); render(0.6); button(EDIT, 0);
    CHECK(dub_siren_param(DUB_LFO_FREE) == 0 && !led(EDIT), "EDIT hold did not return to RESTART");

    /* Black keys: LFO rate slowest (left) to fastest (right); they don't play. */
    tap(HOME); render(0.2);
    key(1, 1); render(0.3);
    CHECK(!strcmp(knob_value(0), "0.05HZ") && !dub_siren_gate(), "black key 1: %s, gate %u", knob_value(0), dub_siren_gate());
    CHECK(led(14 + 1), "slowest black key LED");
    key(1, 0);
    key(25, 1); render(0.1); key(25, 0);
    CHECK(!strcmp(knob_value(0), "25.0HZ") && led(14 + 25) && !led(14 + 1), "black key 11: %s", knob_value(0));
    unsigned last = 0; int rising = 1;
    static const unsigned black[11] = {1, 3, 5, 8, 10, 13, 15, 17, 20, 22, 25};
    for (unsigned i = 0; i < 11; ++i) {
        key(black[i], 1); key(black[i], 0);
        if (i && dub_siren_param(DUB_RATE) <= last) rising = 0;
        last = dub_siren_param(DUB_RATE);
    }
    CHECK(rising, "black keys are not slowest-to-fastest");
    CHECK(render(0.3) < 1e-6, "black keys made sound");
    key(15, 1); render(0.1); key(15, 0); /* F#4: back to about 3 Hz */
    printf("black keys: middle key (F#4) = %s\n", knob_value(0));

    /* Latch and spiral. */
    tap(ARP); key(12, 1); render(0.1); key(12, 0);
    CHECK(render(1.0) > 0.05 && led(ARP), "latch did not hold");
    button(REC, 1); render(1.0);
    CHECK(led(REC), "spiral LED");
    capture("lcd_latch_spiral");
    button(REC, 0);
    tap(HOME);
    CHECK(!led(ARP) && render(0.3) < 1e-6, "HOME did not clear latch + echo");

    /* The groovebox engine is muted: start its sequencer on a demo project
     * behind the panel's back and the output must stay silent. */
    CHECK(groove_factory_load(1) == 0, "factory load");
    const uint8_t start = 0xfa, note[3] = {0x90, 60, 100};
    groove_midi_local(&start, 1); groove_midi_local(note, 3);
    double engine = render(2.0);
    printf("engine running behind the siren: rms %.6f\n", engine);
    CHECK(engine < 1e-6, "instrument audio leaked (rms %.6f)", engine);
    CHECK(page() == PAGE_SIREN, "page left the siren");

    /* Intro (bit 1 = play the startup screen): amber reels + name, then the
     * siren. The reel hub at (88, 88) is bright amber only during the intro. */
    sim_boot(3);
    render(0.2); capture("intro_1");
    CHECK(sim_pixels()[88 * 240 + 88] == 0xfd80, "intro reels not drawn");
    render(0.3); capture("intro_2_name");
    unsigned name = 0;
    for (unsigned y = 145; y < 172; ++y) for (unsigned x = 20; x < 220; ++x) name += sim_pixels()[y * 240 + x] == 0xfd80;
    CHECK(name > 400, "intro name not drawn (%u px)", name);
    render(1.8);
    CHECK(sim_pixels()[88 * 240 + 88] != 0xfd80, "intro did not hand over to the siren");
    sim_boot(3); render(0.3); tap(PLAY); render(0.3);
    CHECK(sim_pixels()[88 * 240 + 88] != 0xfd80, "a button did not skip the intro");

    printf(failures ? "\n%d FAILURE(S)\n" : "\nALL PANEL TESTS PASSED\n", failures);
    return failures != 0;
}
