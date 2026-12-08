#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-only WITH GPL-3.0-linking-exception
# Builds the macOS FM1 simulator: build/sim/FM1 Synth.app (Apple clang only).
#   sim/build.sh && open "build/sim/FM1 Synth.app"
set -eu
root=$(cd "$(dirname "$0")/.." && pwd)
out="$root/build/sim"
app="$out/FM1 Synth.app"
mkdir -p "$app/Contents/MacOS"
inc="-I$root/web/engine -I$root/web/synth -I$root/third_party/synth -I$root/sdk/include -I$root/app/synth -I$root/app"
flags="-std=c11 -O2 -fwrapv -fno-fast-math -ffp-contract=off -DFM1_HOST_TEST -DFM1_OPEN_WEB -Wno-unused-function"
objs=""
mkdir -p "$out/obj"
for src in "$root"/app/*.c "$root"/web/engine/*.c "$root"/web/synth/*.c "$root"/third_party/synth/*.c; do
    obj="$out/obj/$(basename "$(dirname "$src")")_$(basename "$src" .c).o"
    cc $flags $inc -c "$src" -o "$obj"
    objs="$objs $obj"
done
cc -fobjc-arc -O2 -Wall -Wextra -Wno-unused-parameter -c "$root/sim/fm1sim.m" -o "$out/obj/fm1sim.o"
cc $objs "$out/obj/fm1sim.o" -framework Cocoa -framework AudioToolbox -framework CoreAudio -framework CoreMIDI \
   -Wl,-U,_groove_midi_panel_reset -Wl,-U,_groove_midi_panel_track_reset -lm -o "$app/Contents/MacOS/fm1sim"
cat > "$app/Contents/Info.plist" <<PLIST
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0"><dict>
<key>CFBundleName</key><string>FM1 Synth</string>
<key>CFBundleIdentifier</key><string>local.normalbyproxy.fm1sim</string>
<key>CFBundleExecutable</key><string>fm1sim</string>
<key>CFBundlePackageType</key><string>APPL</string>
<key>NSHighResolutionCapable</key><true/>
</dict></plist>
PLIST
echo "built: $app"
