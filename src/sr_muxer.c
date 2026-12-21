/**
 * @file sr_muxer.c
 * @brief NUT container muxing implementation
 */

#include "sr_muxer.h"
#include "sr_utils.h"

#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#else
#include <unistd.h>
#endif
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
#ifdef _WIN32
        int written = _write(fd, buf + total, buf_size - total);
#else
        ssize_t written = write(fd, buf + total, buf_size - total);
#endif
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

/* Resolve public SRPixelFormat to FFmpeg pixel format and NUT FourCC tag */
static bool sr_resolve_pixel_format(SRPixelFormat fmt,
                                    enum AVPixelFormat *av_fmt,
                                    uint32_t *codec_tag) {
    switch (fmt) {
        case SR_PIX_FMT_YUV420P:
            *av_fmt = AV_PIX_FMT_YUV420P;
            *codec_tag = MKTAG('I', '4', '2', '0');
            return true;
        case SR_PIX_FMT_NV12:
            *av_fmt = AV_PIX_FMT_NV12;
            *codec_tag = MKTAG('N', 'V', '1', '2');
            return true;
        case SR_PIX_FMT_RGBA:
            *av_fmt = AV_PIX_FMT_RGBA;
            *codec_tag = MKTAG('R', 'G', 'B', 'A');
            return true;
        case SR_PIX_FMT_YUV444P:
            *av_fmt = AV_PIX_FMT_YUV444P;
            *codec_tag = MKTAG('4', '4', '4', 'P');
            return true;
        default:
            return false;
    }
}

/* ===== Public API ===== */

SRMuxer *sr_muxer_create(int video_width, int video_height, int video_fps,
                         SRPixelFormat pixel_format,
                         int audio_sample_rate, int audio_channels,
                         int output_fd, bool realtime) {
    enum AVPixelFormat av_pix_fmt;
    uint32_t codec_tag;
    if (!sr_resolve_pixel_format(pixel_format, &av_pix_fmt, &codec_tag)) {
        sr_set_error("Unsupported output pixel format");
        return NULL;
    }

    SRMuxer *muxer = calloc(1, sizeof(SRMuxer));
    if (!muxer) {
        sr_set_error("Failed to allocate muxer");
        return NULL;
    }

    muxer->video_width = video_width;
    muxer->video_height = video_height;
    muxer->video_fps = video_fps;
    muxer->pixel_format = pixel_format;
    muxer->av_pix_fmt = av_pix_fmt;

    if (av_pix_fmt != AV_PIX_FMT_RGBA) {
        muxer->sws_ctx = sws_getContext(
            video_width, video_height, AV_PIX_FMT_RGBA,
            video_width, video_height, av_pix_fmt,
            SWS_AREA | SWS_ACCURATE_RND, NULL, NULL, NULL
        );
        if (!muxer->sws_ctx) {
            sr_set_error("Failed to create RGBA pixel format converter");
            sr_muxer_destroy(muxer);
            return NULL;
        }
    }

    muxer->video_frame_size = av_image_get_buffer_size(
        av_pix_fmt, video_width, video_height, 1
    );
    if (muxer->video_frame_size <= 0) {
        sr_set_error("Failed to compute video frame size");
        sr_muxer_destroy(muxer);
        return NULL;
    }
    muxer->audio_sample_rate = audio_sample_rate;
    muxer->audio_channels = audio_channels;
    muxer->output_fd = output_fd;
    muxer->realtime = realtime;

#ifdef _WIN32
    if (_setmode(output_fd, _O_BINARY) == -1) {
        sr_set_error("Failed to set output descriptor to binary mode");
        sr_muxer_destroy(muxer);
        return NULL;
    }
#endif

    /* Allocate custom I/O buffer (larger for non-realtime throughput) */
    size_t io_buffer_size = realtime ? 32768 : (1024 * 1024);
    uint8_t *io_buffer = av_malloc(io_buffer_size);
    if (!io_buffer) {
        sr_set_error("Failed to allocate I/O buffer");
        sr_muxer_destroy(muxer);
        return NULL;
    }

    /* Store fd for callback */
    int *fd_ptr = malloc(sizeof(int));
    if (!fd_ptr) {
        av_free(io_buffer);
        sr_muxer_destroy(muxer);
        sr_set_error("Failed to allocate fd pointer");
        return NULL;
    }
    *fd_ptr = output_fd;

    /* Create custom AVIOContext for writing to fd */
#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wincompatible-function-pointer-types"
#endif
    AVIOContext *avio_ctx = avio_alloc_context(
        io_buffer, io_buffer_size,
        1,  /* write flag */
        fd_ptr,
        NULL,  /* read_packet */
        write_packet,
        NULL   /* seek */
    );
#if defined(__clang__)
#pragma clang diagnostic pop
#endif
    if (!avio_ctx) {
        av_free(io_buffer);
        free(fd_ptr);
        sr_muxer_destroy(muxer);
        sr_set_error("Failed to create AVIO context");
        return NULL;
    }

    /* Allocate output format context for NUT */
    int ret = avformat_alloc_output_context2(&muxer->fmt_ctx, NULL, "nut", NULL);
    if (ret < 0 || !muxer->fmt_ctx) {
        avio_context_free(&avio_ctx);
        free(fd_ptr);
        sr_muxer_destroy(muxer);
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

    /* Create video stream */
    muxer->video_stream = avformat_new_stream(muxer->fmt_ctx, NULL);
    if (!muxer->video_stream) {
        sr_muxer_destroy(muxer);
        sr_set_error("Failed to create video stream");
        return NULL;
    }

    muxer->video_stream->codecpar->codec_type = AVMEDIA_TYPE_VIDEO;
    muxer->video_stream->codecpar->codec_id = AV_CODEC_ID_RAWVIDEO;
    muxer->video_stream->codecpar->format = av_pix_fmt;
    muxer->video_stream->codecpar->width = video_width;
    muxer->video_stream->codecpar->height = video_height;
    muxer->video_stream->codecpar->codec_tag = codec_tag;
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

    SR_LOG_DEBUG("Created muxer: %dx%d@%dfps (%s), %dHz %dch audio",
                 video_width, video_height, video_fps,
                 sr_pixel_format_name(pixel_format),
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

    sws_freeContext(muxer->sws_ctx);

    av_packet_free(&muxer->packet);

    free(muxer);
}

SRError sr_muxer_write_video(SRMuxer *muxer,
                             const uint8_t *rgba_data,
                             int stride) {
    if (!muxer || !rgba_data) {
        return sr_set_error_code(SR_ERROR_INVALID_ARGUMENT, "Invalid muxer or data");
    }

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
    AVPacket direct_packet = {0};
    AVPacket *out_packet = muxer->packet;

    if (muxer->av_pix_fmt == AV_PIX_FMT_RGBA) {
        int expected_stride = muxer->video_width * 4;
        if (stride == expected_stride) {
            /* Zero-copy fast path: write directly from renderer RGBA buffer */
            direct_packet.data = (uint8_t *)rgba_data;
            direct_packet.size = muxer->video_frame_size;
            out_packet = &direct_packet;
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
                av_packet_unref(muxer->packet);
                return sr_set_error_code(SR_ERROR_ENCODE_FAILED, "Failed to pack video frame");
            }
        }
    } else {
        av_packet_unref(muxer->packet);
        ret = av_new_packet(muxer->packet, muxer->video_frame_size);
        if (ret < 0) {
            return sr_set_error_code(SR_ERROR_ENCODE_FAILED, "Failed to allocate video packet");
        }

        uint8_t *dst_data[4];
        int dst_linesize[4];
        ret = av_image_fill_arrays(dst_data, dst_linesize, muxer->packet->data,
                                   muxer->av_pix_fmt, muxer->video_width,
                                   muxer->video_height, 1);
        if (ret < 0) {
            av_packet_unref(muxer->packet);
            return sr_set_error_code(SR_ERROR_ENCODE_FAILED, "Failed to prepare video frame");
        }

        const uint8_t *src_data[4] = {rgba_data, NULL, NULL, NULL};
        const int src_linesize[4] = {stride, 0, 0, 0};
        sws_scale(muxer->sws_ctx, src_data, src_linesize, 0, muxer->video_height,
                  dst_data, dst_linesize);
    }

    out_packet->stream_index = muxer->video_stream->index;
    out_packet->pts = muxer->video_pts++;
    out_packet->dts = out_packet->pts;
    out_packet->duration = 1;

    AVRational fps_timebase = {1, muxer->video_fps};
    av_packet_rescale_ts(out_packet, fps_timebase, muxer->video_stream->time_base);

    ret = av_write_frame(muxer->fmt_ctx, out_packet);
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

    ret = av_write_frame(muxer->fmt_ctx, out_packet);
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
