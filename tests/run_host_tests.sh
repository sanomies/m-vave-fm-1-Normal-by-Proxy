#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-only WITH GPL-3.0-linking-exception
# Host checks for the dub siren (macOS/Linux, any C11 clang or gcc).
#   tests/run_host_tests.sh [output-dir]
# 1. DSP unit test: renders every preset to WAV in the output directory.
# 2. Panel integration: links the complete browser simulator natively and
#    drives the real screen.c through HOME+FX, keys and buttons.
set -eu
root=$(cd "$(dirname "$0")/.." && pwd)
out=${1:-"$root/build/host-test"}
mkdir -p "$out"
cc=${CC:-cc}
warn="-std=c11 -Wall -Wextra -Werror -Wno-unused-function -Wno-array-parameter -fwrapv -fno-fast-math -ffp-contract=off"
inc="-I$root/web/engine -I$root/web/synth -I$root/third_party/synth -I$root/sdk/include -I$root/app/synth -I$root/app"

echo "== DSP unit test"
$cc $warn -O2 -DFM1_HOST_TEST $inc "$root/app/dub_siren.c" "$root/tests/dub_siren_host_test.c" -lm -o "$out/dub_siren_test"
"$out/dub_siren_test" "$out"

echo "== Panel integration test (complete simulator)"
undefined=""
case "$(uname)" in Darwin) undefined="-Wl,-U,_groove_midi_panel_reset -Wl,-U,_groove_midi_panel_track_reset";; esac
$cc $warn -O1 -DFM1_HOST_TEST -DFM1_OPEN_WEB $inc \
    "$root"/app/*.c "$root"/web/engine/*.c "$root"/web/synth/*.c "$root"/third_party/synth/*.c \
    "$root/tests/siren_panel_test.c" $undefined -lm -o "$out/siren_panel_test"
"$out/siren_panel_test" "$out"
