/**
 * @file sr_muxer.h
 * @brief NUT container muxing to stdout/fd
 */

#ifndef SR_MUXER_H
#define SR_MUXER_H

#include <shotaradio/shotaradio.h>
#include <libavformat/avformat.h>
#include <libavcodec/avcodec.h>
#include <libswscale/swscale.h>
#include <stdbool.h>
#include <stdint.h>

/* ===== Muxer ===== */

typedef struct SRMuxer {
    AVFormatContext *fmt_ctx;
    AVStream *video_stream;
    AVStream *audio_stream;

    /* Video (RGBA input, configurable output pixel format) */
    int video_width;
    int video_height;
    int video_fps;
    SRPixelFormat pixel_format;
    enum AVPixelFormat av_pix_fmt;
    int video_frame_size;
    struct SwsContext *sws_ctx;
    struct SwsContext *sws_threaded_ctx;
    AVFrame *sws_src;
    AVFrame *sws_dst;
    AVPacket *video_packet;
    bool cached_video;
    uint64_t cached_base_generation;
    int64_t video_pts;

    /* Audio (float interleaved) */
    int audio_sample_rate;
    int audio_channels;
    int64_t audio_pts;

    /* Packet for writing */
    AVPacket *packet;

    /* Output file descriptor */
    int output_fd;

    /* State */
    bool header_written;
    bool realtime;  /* Use interleaved writes for A/V sync */
} SRMuxer;

/**
 * Create a new muxer.
 *
 * @param video_width Video frame width
 * @param video_height Video frame height
 * @param video_fps Video frames per second
 * @param pixel_format Output video pixel format
 * @param audio_sample_rate Audio sample rate
 * @param audio_channels Audio channel count
 * @param output_fd Output file descriptor (e.g., 1 for stdout)
 * @param realtime Use interleaved writes for A/V sync (true for streaming, false for max speed)
 * @return New muxer, or NULL on error
 */
SRMuxer *sr_muxer_create(int video_width, int video_height, int video_fps,
                         SRPixelFormat pixel_format,
                         int audio_sample_rate, int audio_channels,
                         int output_fd, bool realtime);

/**
 * Destroy a muxer.
 *
 * @param muxer Muxer to destroy (safe to pass NULL)
 */
void sr_muxer_destroy(SRMuxer *muxer);

/**
 * Write a video frame.
 *
 * @param muxer Muxer instance
 * @param rgba_data RGBA frame data (interleaved, 4 bytes per pixel)
 * @param stride Row stride in bytes (typically width * 4)
 * @param band_flags Renderer bands changed since the previous video write (optional)
 * @param base_generation Renderer cache generation, advanced on each rebuild
 * @return SR_OK on success, error code on failure
 */
SRError sr_muxer_write_video(SRMuxer *muxer, const uint8_t *rgba_data,
                             int stride, const uint8_t *band_flags,
                             uint64_t base_generation);

/**
 * Write audio samples.
 *
 * @param muxer Muxer instance
 * @param samples Interleaved float samples
 * @param num_frames Number of frames (sample count / channels)
 * @return SR_OK on success, error code on failure
 */
SRError sr_muxer_write_audio(SRMuxer *muxer, const float *samples, int num_frames);

/**
 * Advance video PTS without writing a frame (drop).
 *
 * @param muxer Muxer instance
 * @param frames Number of frames to skip
 */
void sr_muxer_skip_video(SRMuxer *muxer, int frames);

/**
 * Flush any remaining data and write trailer.
 *
 * @param muxer Muxer instance
 * @return SR_OK on success, error code on failure
 */
SRError sr_muxer_flush(SRMuxer *muxer);

#endif /* SR_MUXER_H */
