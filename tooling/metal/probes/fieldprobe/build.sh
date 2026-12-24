#!/usr/bin/env bash
set -euo pipefail
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
OUT="${1:-$SCRIPT_DIR/fieldprobe}"
xcrun --sdk macosx clang++ -target arm64-apple-macos14.0 -O2 -std=c++17 \
  -fobjc-arc -Wall -Wextra -Werror \
  -I "$SCRIPT_DIR/../../../../package/PianoA830/adreno830" \
  "$SCRIPT_DIR/fieldprobe.mm" -o "$OUT" \
  -framework Foundation -framework Metal -framework QuartzCore \
  -framework CoreGraphics -framework CoreText -framework ImageIO \
  -framework UniformTypeIdentifiers -framework IOSurface -framework IOKit
codesign --force --sign - --timestamp=none "$OUT"
echo "Built $OUT ($(lipo -archs "$OUT"))"
