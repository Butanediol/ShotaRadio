# CLAUDE.md

This file provides guidance to Claude Code (claude.ai/code) when working with code in this repository.

## Project Overview

ShotaRadio is a C library that generates video streams from audio files with real-time visualizations (spectrum analyzer, cover art, track metadata). It outputs raw YUV420p video + PCM audio in a NUT container to stdout, designed to be piped to FFmpeg, OBS, or streaming platforms.

## Build System

This project uses CMake with the following commands:

```bash
# Initial build
cmake -B build
cmake --build build

# Rebuild after changes
cmake --build build

# Clean build
rm -rf build && cmake -B build && cmake --build build

# Install
sudo cmake --install build
```

Build options (set with `-D` flag during cmake configuration):
- `SHOTARADIO_BUILD_CLI=ON` - Build command-line tool (default: ON)
- `SHOTARADIO_BUILD_EXAMPLES=ON` - Build examples (default: ON)
- `SHOTARADIO_BUILD_TESTS=OFF` - Build tests (default: OFF)
- `SHOTARADIO_SHARED=ON` - Build shared library (default: ON)
- `SHOTARADIO_STATIC=ON` - Build static library (default: ON)

## Running the Application

```bash
# Run CLI tool with font and music directory
./build/shotaradio-cli -f /path/to/font.ttf /path/to/music | \
  ffmpeg -f nut -i - -c:v libx264 -c:a aac output.mp4

# Run simple example
./build/simple_stream /path/to/font.ttf /path/to/music | \
  ffmpeg -f nut -i - -c:v libx264 -c:a aac output.mp4

# Preview with mpv
./build/shotaradio-cli -f font.ttf ./music | mpv -

# Stream to YouTube
./build/shotaradio-cli -f font.ttf -s -l ./music | \
  ffmpeg -f nut -i - -c:v libx264 -preset fast -c:a aac \
  -f flv rtmp://a.rtmp.youtube.com/live2/YOUR_KEY
```

## Architecture

### Modular Design

The library is split into distinct modules, each with its own header and implementation:

1. **sr_playlist** (`src/sr_playlist.[ch]`)
   - Manages playlist of audio file paths
   - Handles shuffle/repeat modes
   - Maintains play order array

2. **sr_audio** (`src/sr_audio.[ch]`)
   - Audio decoding via FFmpeg (libavformat, libavcodec)
   - Resampling to target sample rate/channels (libswresample)
   - Metadata extraction (title, artist, album, embedded cover art)
   - Maintains internal sample buffer for smooth reading

3. **sr_fft** (`src/sr_fft.[ch]`)
   - Spectrum analysis using FFTW3
   - Converts audio samples to frequency domain
   - Maps FFT bins to configurable number of bars (logarithmic frequency scale)
   - Temporal smoothing for visual stability

4. **sr_render** (`src/sr_render.[ch]`)
   - Frame rendering in RGBA, then converted to YUV420p
   - Uses stb libraries (stb_image, stb_image_resize2, stb_truetype) for image/font handling
   - Renders cover art, title/artist text, and spectrum bars
   - Pre-renders static elements (text bitmaps) when track changes for performance

5. **sr_muxer** (`src/sr_muxer.[ch]`)
   - Muxes raw video (`yuv420p`, `nv12`, `rgba`, or `yuv444p`) and audio (PCM float) into NUT container
   - Uses zero-copy fast path for `rgba` output and libswscale for YUV outputs
   - Writes directly to file descriptor (stdout by default)
   - Uses FFmpeg libavformat for container muxing
   - Manages PTS (presentation timestamps) for A/V sync

6. **sr_utils** (`src/sr_utils.[ch]`)
   - Common utilities (logging, error handling, string operations)
   - Thread-local error storage

7. **shotaradio** (`src/shotaradio.c`)
   - Main integration layer that ties all modules together
   - Implements the public API defined in `include/shotaradio/shotaradio.h`
   - Main run loop: decode audio → analyze spectrum → render frame → mux output

### Data Flow

```
Audio Files → Playlist → Audio Decoder → [samples] → Spectrum Analyzer
                                                           ↓
                                                      [bar heights]
                                                           ↓
                                    Renderer ← Track Info (metadata + cover)
                                       ↓
                                  [RGBA frame]
                                       ↓
                                  [YUV420p]
                                       ↓
                                     Muxer ← [audio samples]
                                       ↓
                                  [NUT stream to stdout]
```

### Frame Timing

The main loop in `sr_radio_run()` operates at video frame rate:
- Calculates `samples_per_frame = sample_rate / fps`
- Each iteration: reads exactly one frame's worth of audio samples
- Analyzes spectrum from those samples
- Renders one video frame
- Writes synchronized audio and video to muxer

### Dependencies

External libraries (must be installed):
- **FFmpeg libraries**: libavcodec, libavformat, libavutil, libswresample, libswscale
- **FFTW3**: Fast Fourier Transform library
- **pthreads**: Thread support (for libavformat internal threading)
- **libm**: Math library

Bundled libraries (in `deps/`):
- **stb_image.h**: Image loading (for cover art)
- **stb_image_resize2.h**: Image resizing
- **stb_truetype.h**: TrueType font rendering

## Public API

The public API is in `include/shotaradio/shotaradio.h`. Key points:

- All public functions are prefixed with `sr_` or `SR_`
- Opaque handle pattern: `SRRadio*` pointer, internal structure hidden
- Configuration via `SRConfig` struct
- Error handling via return codes (`SRError` enum) and `sr_get_last_error()`
- Callbacks for track changes and errors

Internal module headers (`src/sr_*.h`) are private and not installed.

## Common Development Patterns

### Error Handling

- Public API functions return `SRError` codes or negative values on failure
- Use `sr_set_error()` or `sr_set_error_code()` to set thread-local error message
- Errors are propagated up the call stack
- Cleanup on error: each module's `_create()` function handles partial cleanup via `_destroy()`

### Memory Management

- All create/destroy functions are symmetric
- Destroy functions are NULL-safe
- Internal allocations use `malloc/calloc/free`
- FFmpeg resources use `av_*` allocation functions
- Cover art data is owned by the audio decoder; renderer only borrows the pointer

### Threading

- The library is not thread-safe for concurrent access to the same `SRRadio` instance
- `sr_radio_stop()` and `sr_radio_next_track()` use `volatile sig_atomic_t` for signal-safe stop/skip
- Can be called from signal handlers

## File Organization

```
include/shotaradio/    - Public API header
src/                   - Implementation files
  shotaradio.c         - Main integration, public API implementation
  sr_*.c/h             - Internal modules
deps/                  - Third-party header-only libraries (stb)
cmake/                 - CMake configuration files
tools/                 - CLI tool
examples/              - Example programs
```

## Output Format

The library outputs NUT container format because:
- Supports raw/uncompressed codecs efficiently
- Low overhead for piping
- Well-supported by FFmpeg
- Can handle variable frame sizes

Format details:
- Video: Raw video frames (`yuv420p` default, configurable via `--pix-fmt` / `SRConfig.pixel_format`: `yuv420p`, `nv12`, `rgba`, `yuv444p`)
- Audio: PCM float interleaved (`pcm_f32le`)
- Container: NUT
- Written to stdout (or custom fd) via FFmpeg's custom I/O callbacks
