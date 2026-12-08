#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-only WITH GPL-3.0-linking-exception
# Host checks for the normalbyproxy synth (macOS/Linux, any C11 clang or gcc).
#   tests/run_host_tests.sh [output-dir]
# 1. DSP, effects and sequencer test; example WAVs in the output directory.
# 2. Accuracy against the ORIGINAL app: if Node and the normalbyproxy repo are
#    present (NBP_REPO, default ../../normalbyproxy), renders the app's own
#    sh101.worklet.ts and compares the firmware voice to it.
# 3. Panel integration: links the complete simulator and drives the real
#    screen.c; writes a PNG of every page.
set -eu
root=$(cd "$(dirname "$0")/.." && pwd)
out=${1:-"$root/build/host-test"}
mkdir -p "$out"
cc=${CC:-cc}
warn="-std=c11 -Wall -Wextra -Werror -Wno-unused-function -Wno-array-parameter -fwrapv -fno-fast-math -ffp-contract=off"
inc="-I$root/web/engine -I$root/web/synth -I$root/third_party/synth -I$root/sdk/include -I$root/app/synth -I$root/app"

echo "== DSP / effects / sequencer"
$cc $warn -O2 -DFM1_HOST_TEST $inc "$root/app/sh101.c" "$root/tests/sh101_host_test.c" -lm -o "$out/sh101_host_test"
"$out/sh101_host_test" "$out"

echo "== Preset loudness (regenerate: sh101_loudness --write app/sh101_factory_volume.inc)"
$cc $warn -O2 -DFM1_HOST_TEST $inc "$root/app/sh101.c" "$root/tests/sh101_loudness.c" -lm -o "$out/sh101_loudness"
"$out/sh101_loudness" > "$out/loudness.txt" || { cat "$out/loudness.txt"; exit 1; }
tail -1 "$out/loudness.txt"

echo "== Accuracy against the original normalbyproxy synth"
nbp=${NBP_REPO:-"$root/../../normalbyproxy"}
if command -v node >/dev/null 2>&1 && [ -f "$nbp/src/audio/synth/sh101.worklet.ts" ]; then
    node --no-warnings "$root/tools/ref_render.mjs" "$nbp" "$out/reference"
    $cc $warn -O2 -DFM1_HOST_TEST $inc "$root/app/sh101.c" "$root/tests/sh101_ref_test.c" -lm -o "$out/sh101_ref_test"
    "$out/sh101_ref_test" "$out/reference" "$out/reference"
else
    echo "skipped: needs node and the normalbyproxy repo at $nbp (set NBP_REPO)"
fi

echo "== Panel integration (complete simulator)"
undefined=""
case "$(uname)" in Darwin) undefined="-Wl,-U,_groove_midi_panel_reset -Wl,-U,_groove_midi_panel_track_reset";; esac
$cc $warn -O1 -DFM1_HOST_TEST -DFM1_OPEN_WEB $inc \
    "$root"/app/*.c "$root"/web/engine/*.c "$root"/web/synth/*.c "$root"/third_party/synth/*.c \
    "$root/tests/sh101_panel_test.c" $undefined -lm -o "$out/sh101_panel_test"
"$out/sh101_panel_test" "$out"
