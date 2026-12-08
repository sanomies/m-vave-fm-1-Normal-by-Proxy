#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-only WITH GPL-3.0-linking-exception
# Regenerates app/splash.inc from assets/splash/ (macOS).
#   tools/gen_splash.sh [normalbyproxy repo, for General Sans]   (default ../../normalbyproxy)
set -eu
root=$(cd "$(dirname "$0")/.." && pwd)
nbp=${1:-${NBP_REPO:-"$root/../../normalbyproxy"}}
mkdir -p "$root/build/tools"
cc -fobjc-arc -O2 "$root/tools/gen_splash.m" -framework AppKit -framework CoreText -o "$root/build/tools/gen_splash"
"$root/build/tools/gen_splash" "$root/assets/splash" "$nbp/public/fonts" "$root/app/splash.inc"
