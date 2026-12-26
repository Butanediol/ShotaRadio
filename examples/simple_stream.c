/**
 * @file simple_stream.c
 * @brief Simple example of using the ShotaRadio library
 */

#include <shotaradio/shotaradio.h>
#include <stdio.h>
#include <signal.h>

static SRRadio *g_radio = NULL;

static void signal_handler(int sig) {
    (void)sig;
    if (g_radio) {
        sr_radio_stop(g_radio);
    }
}

static void on_track_change(void *user_data, const SRTrackInfo *info) {
    (void)user_data;
    fprintf(stderr, "Now playing: %s - %s\n", info->artist, info->title);
}

int main(int argc, char *argv[]) {
    if (argc < 2 || argc > 3) {
        fprintf(stderr, "Usage: %s [font.ttf] <music-dir>\n", argv[0]);
        fprintf(stderr, "If font.ttf is omitted, a system font is discovered automatically.\n");
        fprintf(stderr, "Output: NUT stream to stdout\n");
        fprintf(stderr, "\nExamples:\n");
        fprintf(stderr, "  %s ./music | \\\n", argv[0]);
        fprintf(stderr, "    ffmpeg -f nut -i - -c:v libx264 -c:a aac output.mp4\n");
        fprintf(stderr, "  %s /path/to/font.ttf ./music | \\\n", argv[0]);
        fprintf(stderr, "    ffmpeg -f nut -i - -c:v libx264 -c:a aac output.mp4\n");
        return 1;
    }

    const char *font_path = NULL;
    const char *music_dir = NULL;
    if (argc == 3) {
        font_path = argv[1];
        music_dir = argv[2];
    } else {
        music_dir = argv[1];
    }

    /* Create configuration */
    SRConfig config = sr_config_default();
    config.video_width = 1280;
    config.video_height = 720;
    config.video_fps = 30;
    config.font_path = font_path;  /* NULL uses automatic system font discovery */

    /* Adjust layout for 720p */
    config.layout = sr_layout_default(1280, 720);

    /* Create radio */
    SRRadio *radio = sr_radio_create(&config);
    if (!radio) {
        fprintf(stderr, "Failed to create radio: %s\n", sr_get_last_error());
        return 1;
    }

    /* Set up signal handler */
    g_radio = radio;
    signal(SIGINT, signal_handler);
    signal(SIGTERM, signal_handler);

    /* Set callback */
    sr_radio_on_track_change(radio, on_track_change, NULL);

    /* Add music */
    int count = sr_radio_add_directory(radio, music_dir, true);
    if (count <= 0) {
        fprintf(stderr, "No tracks found in %s\n", music_dir);
        sr_radio_destroy(radio);
        return 1;
    }

    fprintf(stderr, "Found %d tracks\n", count);

    /* Enable shuffle and repeat */
    sr_radio_set_shuffle(radio, true);
    sr_radio_set_repeat(radio, true);

    /* Run (outputs to stdout) */
    fprintf(stderr, "Starting stream... (Ctrl+C to stop)\n");
    SRError err = sr_radio_run(radio);

    if (err != SR_OK) {
        fprintf(stderr, "Error: %s\n", sr_get_last_error());
    }

    /* Cleanup */
    sr_radio_destroy(radio);
    fprintf(stderr, "Done\n");

    return (err == SR_OK) ? 0 : 1;
}
