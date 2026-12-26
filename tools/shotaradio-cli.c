/**
 * @file shotaradio-cli.c
 * @brief Command-line interface for ShotaRadio
 *
 * Usage:
 *   shotaradio-cli [options] <music-dir>
 *
 * Options:
 *   -w, --width <n>       Video width (default: 1920)
 *   -h, --height <n>      Video height (default: 1080)
 *   -r, --fps <n>         Frames per second (default: 30)
 *   -p, --pix-fmt <fmt>   Output video pixel format: yuv420p, nv12, rgba, yuv444p (default: yuv420p)
 *   -f, --font <path>     Optional TTF/TTC/OTF font file (default: system font)
 *       --fallback-font <path>  Optional fallback font for missing glyphs (default: system fallback)
 *   -s, --shuffle         Enable shuffle mode
 *   -l, --loop            Enable repeat/loop mode
 *   -b, --bars <n>        Number of spectrum bars (default: 64)
 *       --spectrum-mode <mode>  Spectrum mapping model: psychoacoustic (default), simple
 *   -v, --verbose         Enable verbose logging
 *       --no-dynamic-colors  Disable dynamic color extraction from cover art
 *       --no-lyrics       Disable LRCLIB/sidecar lyrics fetching and display
 *       --no-realtime     Disable frame pacing (max speed for file output)
 *       --version         Print version and exit
 *       --help            Print this help and exit
 *
 * Output is raw video (default YUV420p) + PCM audio in NUT container to stdout.
 * Pipe to ffmpeg for encoding:
 *
 *   shotaradio-cli ./music | ffmpeg -f nut -i - -c:v libx264 -c:a aac out.mp4
 */

#include <shotaradio/shotaradio.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <getopt.h>
#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#include <windows.h>
#define isatty _isatty
#ifndef STDOUT_FILENO
#define STDOUT_FILENO _fileno(stdout)
#endif
#else
#include <unistd.h>
#endif
#include <libavutil/log.h>

/* Global radio instance for signal handler */
static SRRadio *g_radio = NULL;

static void signal_handler(int sig) {
    (void)sig;
    if (g_radio) {
        sr_radio_stop(g_radio);
    }
}

static void print_usage(const char *progname) {
    fprintf(stderr,
        "Usage: %s [options] <music-dir>\n"
        "\n"
        "Generate video stream from audio files with visualizations.\n"
        "Output: NUT container (raw video + PCM float) to stdout.\n"
        "\n"
        "Options:\n"
        "  -w, --width <n>       Video width (default: 1920)\n"
        "  -h, --height <n>      Video height (default: 1080)\n"
        "  -r, --fps <n>         Frames per second (default: 30)\n"
        "  -p, --pix-fmt <fmt>   Output video pixel format (default: yuv420p)\n"
        "                        Supported: yuv420p, nv12, rgba, yuv444p\n"
        "  -f, --font <path>     Optional TTF/TTC/OTF font file (default: system font)\n"
        "      --fallback-font <path>  Optional fallback font for missing glyphs\n"
        "                        (default: automatic system fallback)\n"
        "  -s, --shuffle         Enable shuffle mode\n"
        "  -l, --loop            Enable repeat/loop mode\n"
        "  -b, --bars <n>        Number of spectrum bars (default: 64)\n"
        "      --spectrum-mode <mode>  Spectrum mapping model: psychoacoustic (default), simple\n"
        "      --help            Print this help and exit\n"
        "  -v, --verbose         Enable verbose logging\n"
        "      --no-dynamic-colors  Disable dynamic color extraction from cover art\n"
        "      --no-lyrics       Disable lyrics fetching and display\n"
        "      --no-realtime     Disable frame pacing (max speed for file output)\n"
        "      --version         Print version and exit\n"
        "\n"
        "Fonts:\n"
        "  Without -f/--font, a system font is discovered automatically. Missing\n"
        "  glyphs fall back to system fonts (e.g. CJK and emoji) even when -f or\n"
        "  --fallback-font is specified. A failed primary font is fatal. A failed\n"
        "  fallback font only warns.\n"
        "\n"
        "Examples:\n"
        "  # Generate video file using automatic system font discovery\n"
        "  %s ./music | \\\n"
        "    ffmpeg -f nut -i - -c:v libx264 -c:a aac output.mp4\n"
        "\n"
        "  # Offload RGBA->YUV420p conversion to FFmpeg\n"
        "  %s --pix-fmt rgba ./music | \\\n"
        "    ffmpeg -f nut -i - -c:v libx264 -pix_fmt yuv420p -c:a aac output.mp4\n"
        "\n"
        "  # Stream to YouTube with a specific font\n"
        "  %s -f font.ttf -s -l ./music | \\\n"
        "    ffmpeg -f nut -i - -c:v libx264 -preset fast -c:a aac \\\n"
        "    -f flv rtmp://a.rtmp.youtube.com/live2/YOUR_KEY\n"
        "\n"
        "  # Preview with mpv\n"
        "  %s ./music | mpv -\n"
        "\n",
        progname, progname, progname, progname, progname
    );
}

static void print_version(void) {
    fprintf(stderr, "shotaradio-cli version %s\n", sr_version());
}

#ifdef _WIN32
static int configure_windows_output(void) {
    SetConsoleOutputCP(CP_UTF8);
    if (_setmode(_fileno(stdout), _O_BINARY) == -1) {
        fprintf(stderr, "Error: Failed to set stdout to binary mode\n");
        return -1;
    }
    return 0;
}
#endif

static void on_track_change(void *user_data, const SRTrackInfo *info) {
    (void)user_data;
    fprintf(stderr, "[shotaradio] Now playing: %s - %s\n", info->artist, info->title);
}

int main(int argc, char *argv[]) {
#ifdef _WIN32
    if (configure_windows_output() != 0) {
        return 1;
    }
#endif

    enum {
        OPT_HELP = 1000,
        OPT_SPECTRUM_MODE,
        OPT_FALLBACK_FONT,
        OPT_NO_LYRICS
    };

    /* Parse options */
    int width = 1920;
    int height = 1080;
    int fps = 30;
    SRPixelFormat pixel_format = SR_PIX_FMT_YUV420P;
    const char *font_path = NULL;
    const char *fallback_font_path = NULL;
    bool shuffle = false;
    bool loop = false;
    int bars = 64;
    SRSpectrumMode spectrum_mode = SR_SPECTRUM_PSYCHOACOUSTIC;
    bool verbose = false;
    bool dynamic_colors = true;  /* Enabled by default */
    bool enable_lyrics = true;   /* Enabled by default */
    bool realtime = true;  /* Enabled by default for streaming */

    static struct option long_options[] = {
        {"width",   required_argument, NULL, 'w'},
        {"height",  required_argument, NULL, 'h'},
        {"fps",     required_argument, NULL, 'r'},
        {"pix-fmt", required_argument, NULL, 'p'},
        {"font",    required_argument, NULL, 'f'},
        {"fallback-font", required_argument, NULL, OPT_FALLBACK_FONT},
        {"shuffle", no_argument,       NULL, 's'},
        {"loop",    no_argument,       NULL, 'l'},
        {"bars",    required_argument, NULL, 'b'},
        {"spectrum-mode", required_argument, NULL, OPT_SPECTRUM_MODE},
        {"verbose", no_argument,       NULL, 'v'},
        {"no-dynamic-colors", no_argument, NULL, 'D'},
        {"no-lyrics", no_argument,     NULL, OPT_NO_LYRICS},
        {"no-realtime", no_argument,   NULL, 'R'},
        {"version", no_argument,       NULL, 'V'},
        {"help",    no_argument,       NULL, OPT_HELP},
        {NULL,      0,                 NULL, 0}
    };

    int opt;
    while ((opt = getopt_long(argc, argv, "w:h:r:p:f:slb:vDR", long_options, NULL)) != -1) {
        switch (opt) {
            case 'w':
                width = atoi(optarg);
                break;
            case 'h':
                height = atoi(optarg);
                break;
            case 'r':
                fps = atoi(optarg);
                break;
            case 'p':
                if (!sr_pixel_format_from_name(optarg, &pixel_format)) {
                    fprintf(stderr, "Error: Unsupported pixel format '%s' (supported: yuv420p, nv12, rgba, yuv444p)\n", optarg);
                    return 1;
                }
                break;
            case 'f':
                font_path = optarg;
                break;
            case OPT_FALLBACK_FONT:
                fallback_font_path = optarg;
                break;
            case 's':
                shuffle = true;
                break;
            case 'l':
                loop = true;
                break;
            case 'b':
                bars = atoi(optarg);
                break;
            case OPT_SPECTRUM_MODE:
                if (!sr_spectrum_mode_from_name(optarg, &spectrum_mode)) {
                    fprintf(stderr, "Error: Unsupported spectrum mode '%s' (supported: psychoacoustic, simple)\n", optarg);
                    return 1;
                }
                break;
            case 'v':
                verbose = true;
                break;
            case 'D':
                dynamic_colors = false;
                break;
            case OPT_NO_LYRICS:
                enable_lyrics = false;
                break;
            case 'R':
                realtime = false;
                break;
            case 'V':
                print_version();
                return 0;
            case OPT_HELP:
                print_usage(argv[0]);
                return 0;
            case '?':
            default:
                print_usage(argv[0]);
                return 1;
        }
    }

    /* Check for music directory argument */
    if (optind >= argc) {
        fprintf(stderr, "Error: Music directory required\n\n");
        print_usage(argv[0]);
        return 1;
    }
    const char *music_dir = argv[optind];

    /* Validate dimensions */
    if (width <= 0 || height <= 0 || width % 2 != 0 || height % 2 != 0) {
        fprintf(stderr, "Error: Invalid video dimensions (must be positive even numbers)\n");
        return 1;
    }

    if (fps <= 0 || fps > 120) {
        fprintf(stderr, "Error: Invalid FPS (must be 1-120)\n");
        return 1;
    }

    /* Check if stdout is a terminal */
    if (isatty(STDOUT_FILENO)) {
        fprintf(stderr, "Error: Output is a terminal. Pipe to ffmpeg or redirect to a file.\n");
        fprintf(stderr, "Example: %s ./music | ffmpeg -f nut -i - output.mp4\n", argv[0]);
        return 1;
    }

    /* Create config */
    av_log_set_level(verbose ? AV_LOG_WARNING : AV_LOG_ERROR);

    SRConfig config = sr_config_default();
    config.video_width = width;
    config.video_height = height;
    config.video_fps = fps;
    config.pixel_format = pixel_format;
    config.font_path = font_path;
    config.fallback_font_path = fallback_font_path;
    config.spectrum_bars = bars;
    config.spectrum_mode = spectrum_mode;
    config.layout = sr_layout_default(width, height);
    config.enable_dynamic_colors = dynamic_colors;
    config.enable_lyrics = enable_lyrics;
    config.realtime = realtime;

    if (verbose) {
        fprintf(stderr, "[shotaradio] Primary font: %s\n",
                font_path ? font_path : "(system default)");
        if (fallback_font_path) {
            fprintf(stderr, "[shotaradio] Fallback font: %s\n", fallback_font_path);
        }
    }

    /* Create radio */
    SRRadio *radio = sr_radio_create(&config);
    if (!radio) {
        fprintf(stderr, "Error: Failed to create radio: %s\n", sr_get_last_error());
        return 1;
    }

    /* Set up signal handler */
    g_radio = radio;
    signal(SIGINT, signal_handler);
    signal(SIGTERM, signal_handler);
#ifndef _WIN32
    signal(SIGPIPE, SIG_IGN);  /* Ignore broken pipe */
#endif

    /* Set callbacks */
    sr_radio_on_track_change(radio, on_track_change, NULL);

    /* Add tracks */
    int track_count = sr_radio_add_directory(radio, music_dir, true);
    if (track_count <= 0) {
        fprintf(stderr, "Error: No audio files found in %s\n", music_dir);
        sr_radio_destroy(radio);
        return 1;
    }

    fprintf(stderr, "[shotaradio] Found %d tracks in %s\n", track_count, music_dir);

    /* Set playback options */
    sr_radio_set_shuffle(radio, shuffle);
    sr_radio_set_repeat(radio, loop);

    if (shuffle) {
        fprintf(stderr, "[shotaradio] Shuffle enabled\n");
    }
    if (loop) {
        fprintf(stderr, "[shotaradio] Loop enabled\n");
    }
    if (spectrum_mode != SR_SPECTRUM_PSYCHOACOUSTIC) {
        fprintf(stderr, "[shotaradio] Spectrum mode: %s\n", sr_spectrum_mode_name(spectrum_mode));
    }
    if (!dynamic_colors) {
        fprintf(stderr, "[shotaradio] Dynamic colors disabled\n");
    }
    if (!enable_lyrics) {
        fprintf(stderr, "[shotaradio] Lyrics disabled\n");
    }
    if (!realtime) {
        fprintf(stderr, "[shotaradio] Realtime mode disabled (max speed)\n");
    }

    fprintf(stderr, "[shotaradio] Starting stream (%dx%d @ %d fps, %s)...\n",
            width, height, fps, sr_pixel_format_name(pixel_format));
    fprintf(stderr, "[shotaradio] Press Ctrl+C to stop\n");

    /* Run */
    SRError err = sr_radio_run(radio);
    if (err != SR_OK) {
        fprintf(stderr, "Error: %s\n", sr_get_last_error());
    }

    /* Cleanup */
    sr_radio_destroy(radio);
    g_radio = NULL;

    fprintf(stderr, "[shotaradio] Done\n");

    return (err == SR_OK) ? 0 : 1;
}
