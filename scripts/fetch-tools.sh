#!/usr/bin/env bash
# Скачивает FFmpeg, FFprobe и cloudflared в папку bin и сверяет их по SHA-256.
# Версии закреплены здесь: с ними собираются и проверяются релизы.
#   bash scripts/fetch-tools.sh [папка]      по умолчанию — bin в текущем каталоге
# Нужны curl, unzip и sha256sum (есть в Git Bash и MSYS2).
set -euo pipefail

FFMPEG_VERSION="8.1.2"   # сборка gyan.dev «essentials», GPLv3: https://www.gyan.dev/ffmpeg/builds/
FFMPEG_SHA256="db580001caa24ac104c8cb856cd113a87b0a443f7bdf47d8c12b1d740584a2ec"
CLOUDFLARED_VERSION="2026.12.0"   # Apache 2.0: https://github.com/cloudflare/cloudflared
CLOUDFLARED_SHA256="d0e5ea55d46d0d28e5b55029f5a960b08751594634eb75e43652aeeb0082bcba"

target="${1:-bin}"
mkdir -p "$target"
work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT

echo "FFmpeg $FFMPEG_VERSION…"
curl -fL --retry 3 -o "$work/ffmpeg.zip" \
  "https://github.com/GyanD/codexffmpeg/releases/download/$FFMPEG_VERSION/ffmpeg-$FFMPEG_VERSION-essentials_build.zip"
echo "$FFMPEG_SHA256  $work/ffmpeg.zip" | sha256sum -c -
unzip -q -j -o "$work/ffmpeg.zip" "*/bin/ffmpeg.exe" "*/bin/ffprobe.exe" -d "$target"

echo "cloudflared $CLOUDFLARED_VERSION…"
curl -fL --retry 3 -o "$work/cloudflared.exe" \
  "https://github.com/cloudflare/cloudflared/releases/download/$CLOUDFLARED_VERSION/cloudflared-windows-amd64.exe"
echo "$CLOUDFLARED_SHA256  $work/cloudflared.exe" | sha256sum -c -
cp "$work/cloudflared.exe" "$target/cloudflared.exe"

cat > "$target/README.txt" <<NOTE
Программы в этой папке — отдельные проекты со своими лицензиями. VOT запускает их как есть.
The programs in this folder are separate projects under their own licenses. VOT runs them unmodified.

ffmpeg.exe, ffprobe.exe — FFmpeg $FFMPEG_VERSION, сборка gyan.dev «essentials», лицензия GPLv3 (licenses/FFmpeg.txt).
  Сборка / build:      https://www.gyan.dev/ffmpeg/builds/
  Исходники / source:  https://github.com/FFmpeg/FFmpeg/tree/n$FFMPEG_VERSION

cloudflared.exe — cloudflared $CLOUDFLARED_VERSION, лицензия Apache 2.0 (licenses/cloudflared.txt).
  Исходники / source:  https://github.com/cloudflare/cloudflared/tree/$CLOUDFLARED_VERSION
NOTE
echo "Готово: $target"
