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
