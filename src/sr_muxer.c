/**
 * @file sr_muxer.c
 * @brief NUT container muxing implementation
 */

#include "sr_muxer.h"
#include "sr_utils.h"

#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* Custom I/O callbacks for writing to file descriptor */
static int write_packet(void *opaque, const uint8_t *buf, int buf_size) {
    int fd = *(int *)opaque;
    ssize_t written = write(fd, buf, buf_size);
    return (int)written;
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
    muxer->audio_sample_rate = audio_sample_rate;
    muxer->audio_channels = audio_channels;
    muxer->output_fd = output_fd;
    muxer->realtime = realtime;

    /* Allocate custom I/O buffer */
    size_t io_buffer_size = 32768;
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

    /* Create video stream (raw YUV420p) */
    muxer->video_stream = avformat_new_stream(muxer->fmt_ctx, NULL);
    if (!muxer->video_stream) {
        sr_muxer_destroy(muxer);
        sr_set_error("Failed to create video stream");
        return NULL;
    }

    muxer->video_stream->codecpar->codec_type = AVMEDIA_TYPE_VIDEO;
    muxer->video_stream->codecpar->codec_id = AV_CODEC_ID_RAWVIDEO;
    muxer->video_stream->codecpar->format = AV_PIX_FMT_YUV420P;
    muxer->video_stream->codecpar->width = video_width;
    muxer->video_stream->codecpar->height = video_height;
    muxer->video_stream->codecpar->codec_tag = MKTAG('I','4','2','0');  /* YUV420P codec tag */
    muxer->video_stream->time_base = (AVRational){1, video_fps};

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
    av_channel_layout_default(&muxer->audio_stream->codecpar->ch_layout, audio_channels);
    muxer->audio_stream->time_base = (AVRational){1, audio_sample_rate};

    /* Allocate video frame */
    muxer->video_frame = av_frame_alloc();
    if (!muxer->video_frame) {
        sr_muxer_destroy(muxer);
        sr_set_error("Failed to allocate video frame");
        return NULL;
    }

    muxer->video_frame->format = AV_PIX_FMT_YUV420P;
    muxer->video_frame->width = video_width;
    muxer->video_frame->height = video_height;

    /* Manually allocate frame buffers without padding to avoid size mismatch */
    int y_size = video_width * video_height;
    int uv_size = (video_width / 2) * (video_height / 2);

    muxer->video_frame->data[0] = av_malloc(y_size);
    muxer->video_frame->data[1] = av_malloc(uv_size);
    muxer->video_frame->data[2] = av_malloc(uv_size);

    if (!muxer->video_frame->data[0] || !muxer->video_frame->data[1] || !muxer->video_frame->data[2]) {
        sr_muxer_destroy(muxer);
        sr_set_error("Failed to allocate video frame buffer");
        return NULL;
    }

    /* Set linesize without padding */
    muxer->video_frame->linesize[0] = video_width;
    muxer->video_frame->linesize[1] = video_width / 2;
    muxer->video_frame->linesize[2] = video_width / 2;
    muxer->video_frame->buf[0] = NULL;  /* Mark as externally managed */

    /* Allocate audio frame */
    muxer->audio_frame = av_frame_alloc();
    if (!muxer->audio_frame) {
        sr_muxer_destroy(muxer);
        sr_set_error("Failed to allocate audio frame");
        return NULL;
    }

    muxer->audio_frame->format = AV_SAMPLE_FMT_FLT;
    muxer->audio_frame->sample_rate = audio_sample_rate;
    av_channel_layout_default(&muxer->audio_frame->ch_layout, audio_channels);
    /* Frame size will be set per write */

    /* Allocate packet */
    muxer->packet = av_packet_alloc();
    if (!muxer->packet) {
        sr_muxer_destroy(muxer);
        sr_set_error("Failed to allocate packet");
        return NULL;
    }

    /* Audio frame size (samples per frame for one video frame) */
    muxer->audio_frame_size = audio_sample_rate / video_fps;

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

    /* Free manually allocated video frame buffers */
    if (muxer->video_frame) {
        if (muxer->video_frame->data[0]) av_free(muxer->video_frame->data[0]);
        if (muxer->video_frame->data[1]) av_free(muxer->video_frame->data[1]);
        if (muxer->video_frame->data[2]) av_free(muxer->video_frame->data[2]);
    }

    av_frame_free(&muxer->video_frame);
    av_frame_free(&muxer->audio_frame);
    av_packet_free(&muxer->packet);

    free(muxer);
}

SRError sr_muxer_write_video(SRMuxer *muxer,
                             const uint8_t *y, const uint8_t *u, const uint8_t *v,
                             int stride_y, int stride_uv) {
    if (!muxer || !y || !u || !v) {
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

    /* Copy YUV data to frame */
    for (int row = 0; row < muxer->video_height; row++) {
        memcpy(muxer->video_frame->data[0] + row * muxer->video_frame->linesize[0],
               y + row * stride_y,
               muxer->video_width);
    }

    for (int row = 0; row < muxer->video_height / 2; row++) {
        memcpy(muxer->video_frame->data[1] + row * muxer->video_frame->linesize[1],
               u + row * stride_uv,
               muxer->video_width / 2);
        memcpy(muxer->video_frame->data[2] + row * muxer->video_frame->linesize[2],
               v + row * stride_uv,
               muxer->video_width / 2);
    }

    muxer->video_frame->pts = muxer->video_pts++;

    /* Create packet from frame data */
    av_packet_unref(muxer->packet);

    /* For raw video, pack the frame data into a packet (no padding) */
    int y_size = muxer->video_width * muxer->video_height;
    int uv_size = (muxer->video_width / 2) * (muxer->video_height / 2);
    int total_size = y_size + 2 * uv_size;

    int ret = av_new_packet(muxer->packet, total_size);
    if (ret < 0) {
        return sr_set_error_code(SR_ERROR_ENCODE_FAILED, "Failed to allocate video packet");
    }

    /* Copy frame data to packet (planar YUV420p, no padding) */
    uint8_t *dst = muxer->packet->data;

    /* Copy Y plane */
    for (int row = 0; row < muxer->video_height; row++) {
        memcpy(dst, muxer->video_frame->data[0] + row * muxer->video_frame->linesize[0],
               muxer->video_width);
        dst += muxer->video_width;
    }

    /* Copy U plane */
    for (int row = 0; row < muxer->video_height / 2; row++) {
        memcpy(dst, muxer->video_frame->data[1] + row * muxer->video_frame->linesize[1],
               muxer->video_width / 2);
        dst += muxer->video_width / 2;
    }

    /* Copy V plane */
    for (int row = 0; row < muxer->video_height / 2; row++) {
        memcpy(dst, muxer->video_frame->data[2] + row * muxer->video_frame->linesize[2],
               muxer->video_width / 2);
        dst += muxer->video_width / 2;
    }

    muxer->packet->stream_index = muxer->video_stream->index;
    muxer->packet->pts = muxer->video_frame->pts;
    muxer->packet->dts = muxer->video_frame->pts;
    muxer->packet->duration = 1;

    /* Rescale timestamps from {1, fps} to the stream's actual time_base */
    AVRational fps_timebase = {1, muxer->video_fps};
    av_packet_rescale_ts(muxer->packet, fps_timebase, muxer->video_stream->time_base);

    /* Use interleaved writes for realtime (A/V sync), non-interleaved for max speed */
    if (muxer->realtime) {
        ret = av_interleaved_write_frame(muxer->fmt_ctx, muxer->packet);
    } else {
        ret = av_write_frame(muxer->fmt_ctx, muxer->packet);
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

    /* Set up audio frame */
    /* Free previous buffer if any */
    av_frame_unref(muxer->audio_frame);

    /* Reconfigure frame (unref clears these) */
    muxer->audio_frame->nb_samples = num_frames;
    muxer->audio_frame->format = AV_SAMPLE_FMT_FLT;
    muxer->audio_frame->sample_rate = muxer->audio_sample_rate;

    /* Uninit channel layout before copying to prevent memory leak */
    av_channel_layout_uninit(&muxer->audio_frame->ch_layout);
    av_channel_layout_copy(&muxer->audio_frame->ch_layout, &muxer->audio_stream->codecpar->ch_layout);

    int ret = av_frame_get_buffer(muxer->audio_frame, 0);
    if (ret < 0) {
        return sr_set_error_code(SR_ERROR_OUT_OF_MEMORY, "Failed to allocate audio buffer");
    }

    /* Copy interleaved samples to frame */
    memcpy(muxer->audio_frame->data[0], samples,
           num_frames * muxer->audio_channels * sizeof(float));

    muxer->audio_frame->pts = muxer->audio_pts;
    muxer->audio_pts += num_frames;

    /* Create packet */
    av_packet_unref(muxer->packet);

    int data_size = num_frames * muxer->audio_channels * sizeof(float);

    ret = av_new_packet(muxer->packet, data_size);
    if (ret < 0) {
        return sr_set_error_code(SR_ERROR_ENCODE_FAILED, "Failed to allocate audio packet");
    }

    memcpy(muxer->packet->data, samples, data_size);

    muxer->packet->stream_index = muxer->audio_stream->index;
    muxer->packet->pts = muxer->audio_frame->pts;
    muxer->packet->dts = muxer->audio_frame->pts;
    muxer->packet->duration = num_frames;

    /* Use interleaved writes for realtime (A/V sync), non-interleaved for max speed */
    if (muxer->realtime) {
        ret = av_interleaved_write_frame(muxer->fmt_ctx, muxer->packet);
    } else {
        ret = av_write_frame(muxer->fmt_ctx, muxer->packet);
    }
    if (ret < 0) {
        char errbuf[AV_ERROR_MAX_STRING_SIZE];
        av_strerror(ret, errbuf, sizeof(errbuf));
        return sr_set_error_code(SR_ERROR_IO, "Failed to write audio frame: %s", errbuf);
    }

    return SR_OK;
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
