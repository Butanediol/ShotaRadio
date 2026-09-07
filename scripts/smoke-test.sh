#!/usr/bin/env bash
set -euo pipefail
binary=${1:?Usage: smoke-test.sh binary font.ttf}
font=${2:?Pass a TTF font path}
root=$(cd "$(dirname "$0")/.." && pwd)
work=$(mktemp -d "$root/build-static/smoke.XXXXXX")
ffmpeg -v error -f lavfi -i 'sine=frequency=440:duration=0.2' "$work/tone.wav"
for extension in wav flac mp3 opus m4a; do
    mkdir -p "$work/$extension"
    ffmpeg -v error -i "$work/tone.wav" "$work/$extension/tone.$extension"
    output="$work/$extension.nut"
    "$binary" --no-realtime -w 320 -h 240 --fps 10 -f "$font" "$work/$extension" > "$output"
    ffprobe -v error -show_entries stream=codec_name -of csv=p=0 "$output" > "$work/codecs.txt"
    grep -qx rawvideo "$work/codecs.txt"
    grep -qx pcm_f32le "$work/codecs.txt"
    ffmpeg -v error -i "$output" -f null -
    echo "Audio-to-NUT smoke test passed: $output"
done
