#!/usr/bin/env bash
set -euo pipefail
root=$(cd "$(dirname "$0")/.." && pwd)
label=${1:?Usage: package-release.sh platform-architecture}
[[ "$label" =~ ^(macos|linux)-(x86_64|arm64)$ ]] || exit 1
name="shotaradio-$label"
stage="$root/build-static/package/$name"
mkdir -p "$stage/licenses" "$root/dist"
cp "$root/build-static/app/shotaradio-cli" "$stage/"
cp "$root/README.md" "$root/LICENSE" "$stage/"
cp "$root/build-static/src/ffmpeg-7.1.4/COPYING.LGPLv2.1" "$stage/licenses/FFmpeg.txt"
cp "$root/build-static/src/fftw-3.3.11/COPYING" "$stage/licenses/FFTW.txt"
tar -czf "$root/dist/$name.tar.gz" -C "$root/build-static/package" "$name"

# Ship corresponding sources alongside the binaries, including dependency tarballs.
if [[ ${INCLUDE_SOURCES:-0} == 1 ]]; then
    source_stage="$root/build-static/package/shotaradio-sources"
    mkdir -p "$source_stage/dependencies"
    cp "$root/build-static/downloads/ffmpeg-7.1.4.tar.xz" \
        "$root/build-static/downloads/fftw-3.3.11.tar.gz" "$source_stage/dependencies/"
    tar -czf "$source_stage/shotaradio.tar.gz" -C "$root" \
        CMakeLists.txt README.md LICENSE .gitignore .github scripts src include deps tools examples
    tar -czf "$root/dist/shotaradio-sources.tar.gz" -C "$root/build-static/package" shotaradio-sources
fi
