# ShotaRadio

A C library + cli that generates video streams from audio files with real-time spectrum visualizations. 
Outputs raw video and audio in a NUT container to stdout, designed to be piped to FFmpeg, OBS, or streaming platforms.

![Preview](resources/preview.png)

## Features

- Real-time spectrum analyzer visualization
- Cover art and metadata from audio files
- Dynamic color
- Shuffle and loop modes
- Configurable video resolution, frame rate
- Custom font support

## Dependencies

### macOS

```bash
brew install ffmpeg fftw
```

### Linux

Download these packages from your distro's package manager.

- FFmpeg libraries: libavcodec, libavformat, libavutil, libswresample, libswscale
- FFTW3
- pthreads

## Building

```bash
cmake -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build
```

### Static release binaries (macOS and Linux)

Download an archive for your OS and CPU from [Releases](https://github.com/Butanediol/ShotaRadio/releases).
Each archive contains `shotaradio-cli`, this README, and license files. Linux binaries
are fully static (musl); macOS binaries statically link FFmpeg and FFTW and depend
only on Apple system libraries. macOS 13 or newer is required. Both x86_64 and ARM64
are built. A font is still required, and encoding/preview commands below still need
an external FFmpeg or mpv installation.

To build natively on macOS:

```bash
brew install cmake pkgconf nasm
bash scripts/build-static.sh
```

To build a portable Linux binary with Docker (also usable from macOS with a local
Linux Docker engine):

```bash
docker run --rm -v "$PWD:/src" -w /src alpine:3.22 sh -ec '
  apk add --no-cache build-base bash cmake pkgconf curl nasm linux-headers binutils xz
  bash scripts/build-static.sh
'
```

The output is `build-static/app/shotaradio-cli`. Use a separate checkout for each
OS/architecture. On a native Linux host, the same script needs a C toolchain,
CMake 3.22+, make, pkg-config, curl, NASM, tar, xz, and binutils. Use musl for
portable releases. Set `JOBS` to limit build parallelism.

The script builds checksum-pinned FFmpeg 7.1.4 and FFTW 3.3.11 sources. FFmpeg is
configured for local audio input (AAC, AC3, AIFF, APE, ASF/WMA, FLAC, M4A/ALAC,
MP3, Ogg/Vorbis/Opus, WAV, and WavPack) and NUT output, without network protocols
or external codec libraries. It verifies linkage and runs the CLI before succeeding.
The normal CMake build above continues to use your system dependencies.

### Publishing releases

Push a version tag, for example `git tag v1.0.1 && git push origin v1.0.1`.
The `Static binaries` GitHub Actions workflow builds and smoke-tests all four
platform/architecture combinations, then publishes a GitHub Release containing
the binary archives, `SHA256SUMS`, and corresponding sources. Pull requests and
manual workflow runs build downloadable artifacts without publishing a release.
The workflow uses the repository's built-in `GITHUB_TOKEN`; no release secret is needed.

The source archive includes the project/build scripts and both upstream dependency
tarballs. To rebuild offline, extract `shotaradio.tar.gz` into a directory, copy the
dependency tarballs into its `build-static/downloads/`, then run the build script
with the build tools installed.

## Usage

### Command Line

```bash
# Encode to MP4
./build/shotaradio-cli -f /path/to/font.ttf /path/to/music | \
  ffmpeg -f nut -i - -c:v libx264 -c:a aac output.mp4

# Preview with mpv
./build/shotaradio-cli -f font.ttf ./music | mpv -

# Stream to YouTube (with realtime mode)
./build/shotaradio-cli -f font.ttf -s -l ./music | \
  ffmpeg -f nut -i - -c:v libx264 -preset fast -c:a aac \
  -f flv rtmp://a.rtmp.youtube.com/live2/YOUR_KEY
```

CLI options:
- `-f, --font <path>` - Path to TTF font file (required)
- `-w, --width <n>` - Video width (default: 1920)
- `-h, --height <n>` - Video height (default: 1080)
- `--help` - Show help
- `--fps <n>` - Frames per second (default: 30)
- `-s, --shuffle` - Enable shuffle mode
- `-l, --loop` - Enable repeat/loop mode
- `-r, --realtime` - Enable realtime frame pacing for live streaming

### Library API

```c
#include <shotaradio/shotaradio.h>

int main(void) {
    SRConfig config = sr_config_default();
    config.font_path = "./font.ttf";

    SRRadio *radio = sr_radio_create(&config);
    sr_radio_add_directory(radio, "./music", true);
    sr_radio_set_shuffle(radio, true);
    sr_radio_run(radio);  // Outputs NUT to stdout
    sr_radio_destroy(radio);

    return 0;
}
```
