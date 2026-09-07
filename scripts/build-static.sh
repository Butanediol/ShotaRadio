#!/usr/bin/env bash
set -euo pipefail

root=$(cd "$(dirname "$0")/.." && pwd)
work="$root/build-static"
prefix="$work/prefix"
ffmpeg_version=7.1.4
fftw_version=3.3.11
mkdir -p "$work/downloads" "$work/src" "$prefix"

case "$(uname -s)" in
    Darwin)
        export MACOSX_DEPLOYMENT_TARGET=${MACOSX_DEPLOYMENT_TARGET:-13.0}
        jobs=${JOBS:-$(sysctl -n hw.ncpu)}
        ;;
    Linux)
        jobs=${JOBS:-$(getconf _NPROCESSORS_ONLN)}
        ;;
    *) echo 'Only macOS and Linux are supported.' >&2; exit 1 ;;
esac

for tool in cmake make cc pkg-config curl tar; do
    command -v "$tool" >/dev/null || { echo "Missing build tool: $tool" >&2; exit 1; }
done

download() {
    local url=$1 checksum=$2 archive="$work/downloads/${1##*/}" actual
    if [[ ! -f "$archive" ]]; then
        curl --fail --location --retry 3 "$url" -o "$archive.part"
        mv "$archive.part" "$archive"
    fi
    if command -v sha256sum >/dev/null; then
        actual=$(sha256sum "$archive")
    else
        actual=$(shasum -a 256 "$archive")
    fi
    [[ ${actual%% *} == "$checksum" ]] || { echo "Checksum mismatch: $archive" >&2; exit 1; }
}

download "https://ffmpeg.org/releases/ffmpeg-$ffmpeg_version.tar.xz" \
    71f4aac3573ed9060489cb62526a6c7dda815ae10993789611acd7be9fa9fbf4
download "https://fftw.org/fftw-$fftw_version.tar.gz" \
    5630c24cdeb33b131612f7eb4b1a9934234754f9f388ff8617458d0be6f239a1

# Only this prefix may supply dependencies; avoid picking up Homebrew/system FFmpeg.
export PKG_CONFIG_PATH=
export PKG_CONFIG_LIBDIR="$prefix/lib/pkgconfig"
tar -xf "$work/downloads/fftw-$fftw_version.tar.gz" -C "$work/src"
tar -xf "$work/downloads/ffmpeg-$ffmpeg_version.tar.xz" -C "$work/src"

(
    cd "$work/src/fftw-$fftw_version"
    ./configure --prefix="$prefix" --libdir="$prefix/lib" \
        --enable-static --disable-shared --disable-fortran --with-pic
    make -j "$jobs"
    make install
)
(
    cd "$work/src/ffmpeg-$ffmpeg_version"
    ./configure --prefix="$prefix" --libdir="$prefix/lib" \
        --enable-static --disable-shared --enable-pic \
        --disable-autodetect --disable-programs --disable-doc --disable-debug \
        --disable-network --disable-everything \
        --enable-avcodec --enable-avformat --enable-avutil \
        --enable-swresample --enable-swscale \
        --enable-protocol=file --enable-muxer=nut \
        --enable-demuxer=aac,ac3,aiff,ape,asf,flac,mov,mp3,ogg,wav,wv \
        --enable-parser=aac,ac3,flac,mpegaudio,opus,vorbis \
        --enable-decoder=aac,aac_fixed,ac3,alac,ape,flac,mp3,mp3float,opus,vorbis,wavpack,wmav1,wmav2,wmapro,wmalossless \
        '--enable-decoder=pcm_*'
    make -j "$jobs"
    make install
)

cmake -S "$root" -B "$work/app" \
    -DCMAKE_BUILD_TYPE=Release \
    -DSHOTARADIO_STATIC_DEPS=ON \
    -DSHOTARADIO_BUILD_SHARED=OFF \
    -DSHOTARADIO_BUILD_EXAMPLES=OFF \
    -DSHOTARADIO_BUILD_CLI=ON
cmake --build "$work/app" --parallel "$jobs"
bash "$root/scripts/verify-static.sh" "$work/app/shotaradio-cli"
