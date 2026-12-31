#!/usr/bin/env bash
# 由 Resources/AppIcon.svg 生成 Resources/AppIcon.icns。只有改了图标才需要运行；需要 rsvg-convert（brew install librsvg）。
set -euo pipefail
cd "$(dirname "$0")/Resources"
SET="$(mktemp -d)/AppIcon.iconset"
mkdir "$SET"
for size in 16 32 128 256 512; do
    rsvg-convert -w $size -h $size AppIcon.svg -o "$SET/icon_${size}x${size}.png"
    rsvg-convert -w $((size * 2)) -h $((size * 2)) AppIcon.svg -o "$SET/icon_${size}x${size}@2x.png"
done
iconutil -c icns "$SET" -o AppIcon.icns
rm -rf "$(dirname "$SET")"
