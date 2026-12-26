# ShotaRadio

A C library + cli that generates video streams from audio files with real-time spectrum visualizations. 
Outputs raw video and audio in a NUT container to stdout, designed to be piped to FFmpeg, OBS, or streaming platforms.

![Preview](resources/preview.png)

## Features

- Real-time spectrum analyzer visualization
- Cover art and metadata from audio files
- Synchronized lyrics via [LRCLIB](https://lrclib.net) / local sidecar / embedded tags (word-by-word and line-by-line; downloaded lyrics are saved next to each audio file as `<track>.yaml` for offline reuse and manual editing, and local `.yaml` / `.yml` / `.lyricsfile.yaml` / `.lyricsfile.yml` / `.lrc` sidecars take priority)
- Dynamic color
- Shuffle and loop modes
- Configurable video resolution, frame rate
- Automatic system font discovery with optional primary/fallback overrides and system fallback for missing glyphs (CJK and emoji)

## Prebuilt binaries

The `Build static binaries` GitHub Action produces downloadable archives for Linux x86_64, macOS arm64, and Windows x86_64. Run it manually from the Actions tab or push a `v*` tag. The binaries include FFmpeg, FFTW, FreeType, and (on Linux) fontconfig, so users do not need to install those libraries. They still use the operating system's own runtime DLLs or system libraries.

## Dependencies

### macOS

```bash
brew install ffmpeg fftw freetype
```

### Linux

Download these packages from your distro's package manager.

- FFmpeg libraries: libavcodec, libavformat, libavutil, libswresample, libswscale
- FFTW3
- pthreads
- FreeType 2 (built with PNG support) and fontconfig, for example `libfreetype-dev` and `libfontconfig-dev` on Debian/Ubuntu

## Fonts

ShotaRadio discovers a system font automatically: Windows uses the system UI font through DirectWrite, macOS uses CoreText, and Linux uses the Fontconfig sans-serif default. `-f`/`--font` overrides the primary font. `--fallback-font` is tried before automatic system fallback, and system fallback remains active for glyphs missing from both. A primary font load failure is fatal. A fallback font load failure logs a warning and continues.

Rendering coverage depends on installed fonts: at least one usable Latin font, a CJK font for Chinese/Japanese/Korean, and an emoji font for emoji glyphs. Emoji use the text color. Sequences joined by zero-width joiners render as separate glyphs.

Linux runtime packages:

- Debian/Ubuntu: `sudo apt install fontconfig fonts-dejavu-core fonts-noto-cjk fonts-noto-color-emoji`
- Fedora: `sudo dnf install fontconfig dejavu-sans-fonts google-noto-sans-cjk-fonts google-noto-color-emoji-fonts`
- Arch: `sudo pacman -S fontconfig ttf-dejavu noto-fonts-cjk noto-fonts-emoji`
- Alpine: `sudo apk add fontconfig font-dejavu font-noto-cjk font-noto-emoji`

## Building

```bash
cmake -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build
```

## Usage

### Command Line

```bash
# Encode to MP4
./build/shotaradio-cli /path/to/music | \
  ffmpeg -f nut -i - -c:v libx264 -c:a aac output.mp4

# Encode to MP4 with explicit primary and fallback fonts
./build/shotaradio-cli -f /path/to/Latin.ttf --fallback-font /path/to/CJK.ttf /path/to/music | \
  ffmpeg -f nut -i - -c:v libx264 -c:a aac output.mp4

# Offload RGBA->YUV420p conversion to FFmpeg
./build/shotaradio-cli --pix-fmt rgba /path/to/music | \
  ffmpeg -f nut -i - -c:v libx264 -pix_fmt yuv420p -c:a aac output.mp4

# Preview with mpv
./build/shotaradio-cli ./music | mpv -

# Stream to YouTube (with realtime mode)
./build/shotaradio-cli -s -l ./music | \
  ffmpeg -f nut -i - -c:v libx264 -preset fast -c:a aac \
  -f flv rtmp://a.rtmp.youtube.com/live2/YOUR_KEY
```

CLI options:
- `-f, --font <path>` - Optional TTF/TTC/OTF primary font (default: automatic system font)
- `--fallback-font <path>` - Optional font tried before automatic system fallback
- `-w, --width <n>` - Video width (default: 1920)
- `-h, --height <n>` - Video height (default: 1080)
- `--help` - Show help
- `-r, --fps <n>` - Frames per second (default: 30)
- `-p, --pix-fmt <fmt>` - Output video pixel format: `yuv420p` (default), `nv12`, `rgba`, `yuv444p`
- `--spectrum-mode <mode>` - Spectrum bar mapping model: `psychoacoustic` (default), `simple`
- `-s, --shuffle` - Enable shuffle mode
- `-l, --loop` - Enable repeat/loop mode
- `--no-lyrics` - Disable lyrics fetching and display
- `--no-realtime` - Disable realtime frame pacing (max speed for file output)

### Example program

`./build/simple_stream [font.ttf] <music-dir>` (omit the font to use automatic system discovery).

### Library API

```c
#include <shotaradio/shotaradio.h>

int main(void) {
    SRConfig config = sr_config_default();

    SRRadio *radio = sr_radio_create(&config);
    sr_radio_add_directory(radio, "./music", true);
    sr_radio_set_shuffle(radio, true);
    sr_radio_run(radio);  // Outputs NUT to stdout
    sr_radio_destroy(radio);

    return 0;
}
```

`font_path` and `fallback_font_path` are optional and default to `NULL`. Setting them overrides the primary/fallback font while system fallback still covers missing glyphs.
