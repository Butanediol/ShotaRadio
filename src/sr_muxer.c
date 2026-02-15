/**
 * @file sr_muxer.c
 * @brief NUT container muxing implementation
 */

#include "sr_muxer.h"
#include "sr_utils.h"

#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>

#include <libavutil/error.h>
#include <libavutil/imgutils.h>
#include <libavutil/pixfmt.h>
#include <libavutil/samplefmt.h>
#include <libavutil/channel_layout.h>

/* Custom I/O callbacks for writing to file descriptor */
static int write_packet(void *opaque, const uint8_t *buf, int buf_size) {
    int fd = *(int *)opaque;
    int total = 0;

    while (total < buf_size) {
        ssize_t written = write(fd, buf + total, buf_size - total);
        if (written < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                return AVERROR(EAGAIN);
            }
            return AVERROR(errno);
        }
        if (written == 0) {
            return AVERROR_EOF;
        }
        total += (int)written;
    }

    return total;
}

/* ===== Public API ===== */

SRMuxer *sr_muxer_create(int video_width, int video_height, int video_fps,
                         int audio_sample_rate, int audio_channels,
                         int output_fd, bool realtime) {
    SRMuxer *muxer = calloc(1, sizeof(SRMuxer));
    if (!muxer) {
        sr_set_error("Failed to allocate muxer");
        return NULL;
    }

    muxer->video_width = video_width;
    muxer->video_height = video_height;
    muxer->video_fps = video_fps;
    muxer->video_frame_size = av_image_get_buffer_size(
        AV_PIX_FMT_RGBA, video_width, video_height, 1
    );
    if (muxer->video_frame_size <= 0) {
        sr_set_error("Failed to compute video frame size");
        free(muxer);
        return NULL;
    }
    muxer->audio_sample_rate = audio_sample_rate;
    muxer->audio_channels = audio_channels;
    muxer->output_fd = output_fd;
    muxer->realtime = realtime;

    /* Allocate custom I/O buffer (larger for non-realtime throughput) */
    size_t io_buffer_size = realtime ? 32768 : (1024 * 1024);
    uint8_t *io_buffer = av_malloc(io_buffer_size);
    if (!io_buffer) {
        sr_set_error("Failed to allocate I/O buffer");
        free(muxer);
        return NULL;
    }

    /* Store fd for callback */
    int *fd_ptr = malloc(sizeof(int));
    if (!fd_ptr) {
        av_free(io_buffer);
        free(muxer);
        sr_set_error("Failed to allocate fd pointer");
        return NULL;
    }
    *fd_ptr = output_fd;

    /* Create custom AVIOContext for writing to fd */
    AVIOContext *avio_ctx = avio_alloc_context(
        io_buffer, io_buffer_size,
        1,  /* write flag */
        fd_ptr,
        NULL,  /* read_packet */
        write_packet,
        NULL   /* seek */
    );
    if (!avio_ctx) {
        av_free(io_buffer);
        free(fd_ptr);
        free(muxer);
        sr_set_error("Failed to create AVIO context");
        return NULL;
    }

    /* Allocate output format context for NUT */
    int ret = avformat_alloc_output_context2(&muxer->fmt_ctx, NULL, "nut", NULL);
    if (ret < 0 || !muxer->fmt_ctx) {
        avio_context_free(&avio_ctx);
        free(fd_ptr);
        free(muxer);
        sr_set_error("Failed to create NUT output context");
        return NULL;
    }

    muxer->fmt_ctx->pb = avio_ctx;
    muxer->fmt_ctx->flags |= AVFMT_FLAG_CUSTOM_IO;
    if (realtime) {
        muxer->fmt_ctx->flags |= AVFMT_FLAG_FLUSH_PACKETS;
    }
    muxer->fmt_ctx->pb->seekable = 0;
    muxer->fmt_ctx->max_interleave_delta = 0;

    /* Create video stream (raw RGBA) */
    muxer->video_stream = avformat_new_stream(muxer->fmt_ctx, NULL);
    if (!muxer->video_stream) {
        sr_muxer_destroy(muxer);
        sr_set_error("Failed to create video stream");
        return NULL;
    }

    muxer->video_stream->codecpar->codec_type = AVMEDIA_TYPE_VIDEO;
    muxer->video_stream->codecpar->codec_id = AV_CODEC_ID_RAWVIDEO;
    muxer->video_stream->codecpar->format = AV_PIX_FMT_RGBA;
    muxer->video_stream->codecpar->width = video_width;
    muxer->video_stream->codecpar->height = video_height;
    muxer->video_stream->codecpar->codec_tag = MKTAG('R','G','B','A');  /* Explicit RGBA tag */
    muxer->video_stream->time_base = (AVRational){1, video_fps};
    muxer->video_stream->avg_frame_rate = (AVRational){video_fps, 1};
    muxer->video_stream->r_frame_rate = (AVRational){video_fps, 1};

    /* Create audio stream (PCM float) */
    muxer->audio_stream = avformat_new_stream(muxer->fmt_ctx, NULL);
    if (!muxer->audio_stream) {
        sr_muxer_destroy(muxer);
        sr_set_error("Failed to create audio stream");
        return NULL;
    }

    muxer->audio_stream->codecpar->codec_type = AVMEDIA_TYPE_AUDIO;
    muxer->audio_stream->codecpar->codec_id = AV_CODEC_ID_PCM_F32LE;
    muxer->audio_stream->codecpar->format = AV_SAMPLE_FMT_FLT;
    muxer->audio_stream->codecpar->sample_rate = audio_sample_rate;
    muxer->audio_stream->codecpar->bits_per_coded_sample = 32;
    muxer->audio_stream->codecpar->block_align = audio_channels * (int)sizeof(float);
    av_channel_layout_default(&muxer->audio_stream->codecpar->ch_layout, audio_channels);
#if FF_API_OLD_CHANNEL_LAYOUT
    muxer->audio_stream->codecpar->channel_layout = av_get_default_channel_layout(audio_channels);
#endif
    muxer->audio_stream->time_base = (AVRational){1, audio_sample_rate};

    /* Allocate packet */
    muxer->packet = av_packet_alloc();
    if (!muxer->packet) {
        sr_muxer_destroy(muxer);
        sr_set_error("Failed to allocate packet");
        return NULL;
    }

    SR_LOG_DEBUG("Created muxer: %dx%d@%dfps, %dHz %dch audio",
                 video_width, video_height, video_fps,
                 audio_sample_rate, audio_channels);

    return muxer;
}

void sr_muxer_destroy(SRMuxer *muxer) {
    if (!muxer) return;

    if (muxer->fmt_ctx) {
        /* Trailer is now written in sr_muxer_flush(), not here */
        /* This prevents double-free issues when the pipe is broken */

        if (muxer->fmt_ctx->pb) {
            /* Flush any remaining buffered data */
            avio_flush(muxer->fmt_ctx->pb);

            /* Free the fd pointer we allocated */
            if (muxer->fmt_ctx->pb->opaque) {
                free(muxer->fmt_ctx->pb->opaque);
            }
            /* Note: avio_context_free also frees the buffer */
            avio_context_free(&muxer->fmt_ctx->pb);
        }

        avformat_free_context(muxer->fmt_ctx);
    }

    av_packet_free(&muxer->packet);

    free(muxer);
}

SRError sr_muxer_write_video(SRMuxer *muxer,
                             const uint8_t *rgba_data,
                             int stride) {
    if (!muxer || !rgba_data) {
        return sr_set_error_code(SR_ERROR_INVALID_ARGUMENT, "Invalid muxer or data");
    }

    /* Write header if not yet done */
    if (!muxer->header_written) {
        int ret = avformat_write_header(muxer->fmt_ctx, NULL);
        if (ret < 0) {
            char errbuf[AV_ERROR_MAX_STRING_SIZE];
            av_strerror(ret, errbuf, sizeof(errbuf));
            return sr_set_error_code(SR_ERROR_MUXER_INIT, "Failed to write header: %s", errbuf);
        }
        muxer->header_written = true;
    }

    int ret;
    int expected_stride = muxer->video_width * 4;

    /* Fast path for max-speed mode: write directly from renderer frame buffer */
    if (!muxer->realtime && stride == expected_stride) {
        AVPacket packet = {0};
        packet.data = (uint8_t *)rgba_data;
        packet.size = muxer->video_frame_size;
        packet.stream_index = muxer->video_stream->index;
        packet.pts = muxer->video_pts++;
        packet.dts = packet.pts;
        packet.duration = 1;

        AVRational fps_timebase = {1, muxer->video_fps};
        av_packet_rescale_ts(&packet, fps_timebase, muxer->video_stream->time_base);

        ret = av_write_frame(muxer->fmt_ctx, &packet);
    } else {
        av_packet_unref(muxer->packet);

        ret = av_new_packet(muxer->packet, muxer->video_frame_size);
        if (ret < 0) {
            return sr_set_error_code(SR_ERROR_ENCODE_FAILED, "Failed to allocate video packet");
        }

        const uint8_t *src_data[4] = {rgba_data, NULL, NULL, NULL};
        const int src_linesize[4] = {stride, 0, 0, 0};
        ret = av_image_copy_to_buffer(muxer->packet->data, muxer->video_frame_size,
                                      src_data, src_linesize,
                                      AV_PIX_FMT_RGBA,
                                      muxer->video_width, muxer->video_height, 1);
        if (ret < 0) {
            return sr_set_error_code(SR_ERROR_ENCODE_FAILED, "Failed to pack video frame");
        }

        muxer->packet->stream_index = muxer->video_stream->index;
        muxer->packet->pts = muxer->video_pts++;
        muxer->packet->dts = muxer->packet->pts;
        muxer->packet->duration = 1;

        AVRational fps_timebase = {1, muxer->video_fps};
        av_packet_rescale_ts(muxer->packet, fps_timebase, muxer->video_stream->time_base);

        if (muxer->realtime) {
            ret = av_interleaved_write_frame(muxer->fmt_ctx, muxer->packet);
        } else {
            ret = av_write_frame(muxer->fmt_ctx, muxer->packet);
        }
    }
    if (ret < 0) {
        char errbuf[AV_ERROR_MAX_STRING_SIZE];
        av_strerror(ret, errbuf, sizeof(errbuf));
        return sr_set_error_code(SR_ERROR_IO, "Failed to write video frame: %s", errbuf);
    }

    return SR_OK;
}

SRError sr_muxer_write_audio(SRMuxer *muxer, const float *samples, int num_frames) {
    if (!muxer || !samples || num_frames <= 0) {
        return sr_set_error_code(SR_ERROR_INVALID_ARGUMENT, "Invalid muxer or data");
    }

    /* Write header if not yet done */
    if (!muxer->header_written) {
        int ret = avformat_write_header(muxer->fmt_ctx, NULL);
        if (ret < 0) {
            return sr_set_error_code(SR_ERROR_MUXER_INIT, "Failed to write header");
        }
        muxer->header_written = true;
    }

    int data_size = av_samples_get_buffer_size(NULL, muxer->audio_channels,
                                               num_frames, AV_SAMPLE_FMT_FLT, 1);
    if (data_size < 0) {
        return sr_set_error_code(SR_ERROR_ENCODE_FAILED, "Failed to compute audio buffer size");
    }

    int ret;
    AVPacket packet = {0};
    AVPacket *out_packet = &packet;

    if (muxer->realtime) {
        av_packet_unref(muxer->packet);

        ret = av_new_packet(muxer->packet, data_size);
        if (ret < 0) {
            return sr_set_error_code(SR_ERROR_ENCODE_FAILED, "Failed to allocate audio packet");
        }

        memcpy(muxer->packet->data, samples, data_size);
        out_packet = muxer->packet;
    } else {
        packet.data = (uint8_t *)samples;
        packet.size = data_size;
    }

    out_packet->stream_index = muxer->audio_stream->index;
    out_packet->pts = muxer->audio_pts;
    out_packet->dts = muxer->audio_pts;
    out_packet->duration = num_frames;
    muxer->audio_pts += num_frames;

    /* Rescale timestamps from {1, sample_rate} to the stream's actual time_base */
    AVRational sample_timebase = {1, muxer->audio_sample_rate};
    av_packet_rescale_ts(out_packet, sample_timebase, muxer->audio_stream->time_base);

    /* Use interleaved writes for realtime (A/V sync), non-interleaved for max speed */
    if (muxer->realtime) {
        ret = av_interleaved_write_frame(muxer->fmt_ctx, out_packet);
    } else {
        ret = av_write_frame(muxer->fmt_ctx, out_packet);
    }
    if (ret < 0) {
        char errbuf[AV_ERROR_MAX_STRING_SIZE];
        av_strerror(ret, errbuf, sizeof(errbuf));
        return sr_set_error_code(SR_ERROR_IO, "Failed to write audio frame: %s", errbuf);
    }

    return SR_OK;
}

void sr_muxer_skip_video(SRMuxer *muxer, int frames) {
    if (!muxer || frames <= 0) return;
    muxer->video_pts += frames;
}

SRError sr_muxer_flush(SRMuxer *muxer) {
    if (!muxer) {
        return sr_set_error_code(SR_ERROR_INVALID_ARGUMENT, "Invalid muxer");
    }

    if (!muxer->header_written) {
        return SR_OK;  /* Nothing to flush */
    }

    /* Flush the interleaved write buffer */
    int ret = av_interleaved_write_frame(muxer->fmt_ctx, NULL);
    if (ret < 0) {
        SR_LOG_WARN("Failed to flush muxer");
    }

    /* Write trailer here to ensure it's only written once */
    ret = av_write_trailer(muxer->fmt_ctx);
    if (ret < 0) {
        /* Ignore errors - pipe may be broken if FFmpeg exited */
        SR_LOG_DEBUG("Failed to write trailer (pipe may be broken)");
    }

    /* Mark header as not written to prevent double trailer write */
    muxer->header_written = false;

    return SR_OK;
}
