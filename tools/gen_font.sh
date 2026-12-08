#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-only WITH GPL-3.0-linking-exception
# Regenerates app/gs_font.inc from the normalbyproxy app's General Sans fonts (macOS).
#   tools/gen_font.sh [normalbyproxy repo]   (default ../../normalbyproxy)
set -eu
root=$(cd "$(dirname "$0")/.." && pwd)
nbp=${1:-${NBP_REPO:-"$root/../../normalbyproxy"}}
mkdir -p "$root/build/tools"
cc -fobjc-arc -O2 "$root/tools/gen_font.m" -framework Foundation -framework CoreText -framework CoreGraphics -o "$root/build/tools/gen_font"
"$root/build/tools/gen_font" "$nbp/public/fonts" "$root/app/gs_font.inc"
