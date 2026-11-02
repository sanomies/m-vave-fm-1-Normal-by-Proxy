# FM1 Dub Siren firmware

Turns the M-VAVE FM1 into a dedicated dub siren: one screen and no sequencer.
It has a tape echo that keeps repeating and a tape warble on the master output.

## Controls

| Control | Does |
| --- | --- |
| **PLAY** (hold) | Sound the siren at PITCH: the big red button |
| **Keys** | Sound the siren at the key's pitch (mono; OCT −/+ shifts ±3 octaves) |
| **ARP** | Latch on/off: the siren keeps going, and keys still change pitch |
| **REC** (hold) | Spiral: the echo runs away into howling self-oscillation |
| **HOME** | Kill: silence the siren and wipe the echo instantly |
| **LFO** | Waveform: square, saw, triangle, sine |
| **EDIT** | Tap: LFO shape: square (two-tone), triangle, sine, ramp up, ramp down (whoop), random. Hold ½ s: LFO restart ↔ free-running (EDIT light = free) |
| **ENV** | Tap: spring reverb off / back on. Hold + turn any knob: spring level 0–100% (40% at power-on) |
| **SELECT** | Pitch |
| **ALGO** | Decay (10 ms – 6 s) |
| **K1 / K2** | LFO rate (0.05–25 Hz) / LFO depth (0–36 semitones) |
| **K3 / K4** | Echo time (40–740 ms; glides smoothly and bends pitch like a tape motor while you turn it) / Echo feedback (shown as FDBK) |
| **PRESETS** | Warble: cassette-style pitch drift on the whole output |
| **MASTER** | Volume |

## Intro

At power-on, two amber tape reels turn while BOMBACLAART fades in, for about 2.2 seconds.
Any button, key or knob skips it.

## Screen

Amber monochrome with a soft glow on the bright parts, like an old amber terminal. Text is set in
[Silkscreen](https://github.com/googlefonts/silkscreen) (SIL OFL), a pixel font, at 2× size.

- **Top:** PITCH, DECAY, WARBLE and SPRING. SPRING is underlined while ENV is held.
- **Middle:** a live oscilloscope of what you hear. It locks onto the waveform so it stands
  still, and zooms in automatically so the echo tail stays visible as it fades. The trace
  dims once the siren is released and only the echo is ringing.
- **Wave / LFO:** two equal boxes across the width; a box inverts briefly when it changes. FREE appears next to them while the LFO is free-running. One quiet line
  below shows LATCH, SPIRAL and OCT only while they're active.
- **Bottom:** RATE, DEPTH, ECHO and FEEDBACK, above K1–K4.

Power-on sound is a classic square-wave whoop with a 380 ms echo at 80% feedback and a
little tape warble. Settings are not saved; power-on always starts from that sound.

## LFO restart vs free

- **Restart (default):** every fresh note starts the LFO from the top of its cycle, so each hit
  has the same shape.
- **Free-running:** the LFO keeps going between notes, so each press lands somewhere different
  in the sweep.

Both are found on real dub sirens. Gliding between held keys never restarts it.

## The sound

- **Siren:** an alias-free (polyBLEP) oscillator rounded off with a 7 kHz two-pole lowpass.
  Triangle and sine are driven into a soft clip (so they're about as loud as the square) and
  bit-reduced to 5 bits, which gives them a little lo-fi grit. Then a 4 ms attack and an adjustable decay. The LFO only bends pitch upward from the played
  note, so the key you press is always the lowest note of the siren.
- **Echo:** a tape-style delay. In the feedback loop, a 160 Hz high-pass keeps the repeats
  from turning muddy, a 2.3 kHz low-pass makes each one darker, and tape saturation stops
  them clipping. The tape speed drifts a little all the time.
  At the default setting each repeat is about 2 dB quieter: roughly 24 audible repeats over
  9 seconds. At 100% feedback the echo never dies away. Spiral pushes it past that into
  saturated runaway.
- **Spring reverb (after the echo):** two springs of different lengths (33 and 41 ms). Each
  runs through a chain of 12 dispersive allpass filters, so high frequencies arrive later,
  which gives the metallic "drip". A 4.2 kHz low-pass in the feedback loop keeps it dark, and a
  220 Hz high-pass on the input keeps the low end out. The tail lasts about a second and sits
  about 14 dB under the siren at the default 40%; 100% is about 8 dB louder. The two springs are
  cross-panned.
- **Stereo:** the siren itself stays centred. Each side gets its own tape stage and its own echo
  output, and each wanders on a slow random drift (a couple of cents; more with WARBLE). The
  springs are cross-panned. Left/right correlation is about 0.8, the image stays centred, and the
  mono sum loses less than half a dB. The echo feedback loop itself stays mono, so the repeats
  never smear apart.
- **Master tape:** drive, then a cassette stage, then a 9.5 kHz high cut. The output peaks at
  about −2.5 dBFS. The cassette stage is a short delay with no feedback whose time drifts on
  smooth random noise, so the pitch wanders up and down irregularly like a worn cassette rather
  than in a regular vibrato cycle. Slow wow (mostly 0.3–2 Hz) plus a faint faster flutter.
  WARBLE sets the depth: about 30 cents of drift at the default 35%, up to about 90 cents at 100%.

The siren also comes out over USB audio, so you can record it on a computer.

## Building and flashing

You need Windows x64 and JieLi toolchain 2.5.3, as described in the upstream [README](README.md).

~~~powershell
.\sdk\Build.ps1 -FirmwareOnly -Toolchain 'C:\JL\pi32'
# -> build\dx7\generated\FM1_OFFICIAL_OPEN.fwsc
~~~

Flash that file with the [workbench](https://open.m-vave.com/fm1-workbench). The workbench
can still put the original M-VAVE V15 firmware back.

- **Mac files:** delete any `.DS_Store` files before building. The build refuses unexpected
  files under `sdk/`.
- **Memory:** if the link reports a runtime heap under 48 KiB, change `DUB_ECHO_LOG2` in
  `app/dub_siren.c` from 14 to 13. The longest echo then becomes 370 ms.

## Why the groovebox engine is still in there

The SDK's build script verifies that the closed engine library and its callbacks are linked.
Removing the engine would mean rewriting the M-VAVE SDK. Instead the panel never talks to the
engine, and `fm1_output_mix()` overwrites its audio block with the siren. The test suite
proves this by starting the sequencer over MIDI behind the siren's back: the output stays
exactly silent.

## Files

| File | Role |
| --- | --- |
| `app/dub_siren.c/.h` | Siren, echo and tape DSP, plus control logic |
| `app/dub_siren_tables.inc` | Generated by `tools/gen_dub_siren_tables.py` |
| `app/siren_ui.inc` | The panel: controls, LEDs and screen (included by `screen.c`) |
| `app/screen.c` | Boots into the siren and sends all controls to it |
| `app/audio_output.c` | One call to `dub_siren_process()` |

The audio code runs in the audio interrupt, which keeps running while Flash is being written.
So it never reads Flash: no library calls, no division, no switch statements (jump tables live
in Flash) and no struct copies. Its lookup tables are kept in SRAM.

## Testing without hardware

~~~sh
tests/run_host_tests.sh      # macOS / Linux, any C11 compiler; writes to build/host-test/
~~~

- **DSP tests:** exact pitch, warble depth and centring, echo length and decay, bounded 100%
  feedback and spiral, kill, latch, all 24 waveform × LFO combinations. Example WAVs are
  written alongside.
- **Panel test:** builds the complete browser simulator and drives the real panel code, from
  boot through PLAY, keys, knobs, latch, spiral and kill. It also checks the muted engine
  stays silent.

**Status:** all of the above passes on this Mac. The firmware has **not yet been compiled with
the PI32 toolchain or run on an FM1.**
