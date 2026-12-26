/**
 * @file sr_audio.c
 * @brief Audio decoding and metadata extraction implementation
 */

#include "sr_audio.h"
#include "sr_utils.h"

#include <stdlib.h>
#include <string.h>
#include <ctype.h>

/* For cover art decoding */
#define STB_IMAGE_IMPLEMENTATION
#include "stb_image.h"

/* Initial sample buffer size (in frames) */
#define INITIAL_BUFFER_FRAMES 8192

/* ===== Helper Functions ===== */

static void extract_metadata(SRAudioDecoder *decoder) {
    AVDictionary *metadata = decoder->fmt_ctx->metadata;
    AVDictionaryEntry *entry;

    /* Title */
    entry = av_dict_get(metadata, "title", NULL, 0);
    if (entry) {
        sr_strlcpy(decoder->track_info.title, entry->value, sizeof(decoder->track_info.title));
    } else {
        /* Use filename as fallback */
        const char *filename = strrchr(decoder->fmt_ctx->url, '/');
        filename = filename ? filename + 1 : decoder->fmt_ctx->url;
        sr_strlcpy(decoder->track_info.title, filename, sizeof(decoder->track_info.title));
        /* Remove extension */
        char *dot = strrchr(decoder->track_info.title, '.');
        if (dot) *dot = '\0';
    }

    /* Artist */
    entry = av_dict_get(metadata, "artist", NULL, 0);
    if (!entry) entry = av_dict_get(metadata, "album_artist", NULL, 0);
    if (entry) {
        sr_strlcpy(decoder->track_info.artist, entry->value, sizeof(decoder->track_info.artist));
    } else {
        sr_strlcpy(decoder->track_info.artist, "Unknown Artist", sizeof(decoder->track_info.artist));
    }

    /* Album */
    entry = av_dict_get(metadata, "album", NULL, 0);
    if (entry) {
        sr_strlcpy(decoder->track_info.album, entry->value, sizeof(decoder->track_info.album));
    } else {
        decoder->track_info.album[0] = '\0';
    }

    /* Duration */
    if (decoder->fmt_ctx->duration != AV_NOPTS_VALUE) {
        decoder->track_info.duration_ms = decoder->fmt_ctx->duration / (AV_TIME_BASE / 1000);
    } else {
        decoder->track_info.duration_ms = 0;
    }

    /* Embedded lyrics (check container and audio stream metadata tags) */
    free(decoder->embedded_lyrics);
    decoder->embedded_lyrics = NULL;
    AVDictionary *dicts[2] = {
        metadata,
        (decoder->stream_index >= 0 && decoder->stream_index < (int)decoder->fmt_ctx->nb_streams)
            ? decoder->fmt_ctx->streams[decoder->stream_index]->metadata
            : NULL
    };
    for (int d = 0; d < 2 && !decoder->embedded_lyrics; d++) {
        if (!dicts[d]) continue;
        AVDictionaryEntry *tag = NULL;
        while ((tag = av_dict_get(dicts[d], "", tag, AV_DICT_IGNORE_SUFFIX)) != NULL) {
            if (!tag->key || !tag->value || !*tag->value) continue;
            bool is_lyrics_tag = false;
            if (tolower((unsigned char)tag->key[0]) == 'l' &&
                tolower((unsigned char)tag->key[1]) == 'y' &&
                tolower((unsigned char)tag->key[2]) == 'r' &&
                tolower((unsigned char)tag->key[3]) == 'i' &&
                tolower((unsigned char)tag->key[4]) == 'c' &&
                tolower((unsigned char)tag->key[5]) == 's') {
                is_lyrics_tag = true;
            } else if (tolower((unsigned char)tag->key[0]) == 'u' &&
                       tolower((unsigned char)tag->key[1]) == 's' &&
                       tolower((unsigned char)tag->key[2]) == 'l' &&
                       tolower((unsigned char)tag->key[3]) == 't') {
                is_lyrics_tag = true;
            }
            if (is_lyrics_tag) {
                size_t len = strlen(tag->value);
                decoder->embedded_lyrics = malloc(len + 1);
                if (decoder->embedded_lyrics) {
                    memcpy(decoder->embedded_lyrics, tag->value, len + 1);
                }
                break;
            }
        }
    }
}

static void extract_cover_art(SRAudioDecoder *decoder) {
    /* Look for attached picture stream */
    for (unsigned int i = 0; i < decoder->fmt_ctx->nb_streams; i++) {
        AVStream *stream = decoder->fmt_ctx->streams[i];
        if (stream->disposition & AV_DISPOSITION_ATTACHED_PIC) {
            AVPacket *pkt = &stream->attached_pic;
            if (pkt->data && pkt->size > 0) {
                /* Decode image using stb_image */
                int width, height, channels;
                uint8_t *data = stbi_load_from_memory(
                    pkt->data, pkt->size,
                    &width, &height, &channels, 4  /* Force RGBA */
                );
                if (data) {
                    decoder->track_info.cover_data = data;
                    decoder->track_info.cover_width = width;
                    decoder->track_info.cover_height = height;
                    SR_LOG_DEBUG("Extracted cover art: %dx%d", width, height);
                    return;
                }
            }
        }
    }

    /* No cover art found */
    decoder->track_info.cover_data = NULL;
    decoder->track_info.cover_width = 0;
    decoder->track_info.cover_height = 0;
}

static void clear_track_info(SRTrackInfo *info) {
    if (info->cover_data) {
        stbi_image_free(info->cover_data);
    }
    memset(info, 0, sizeof(*info));
}

/* ===== Public API ===== */

SRAudioDecoder *sr_audio_decoder_create(int out_sample_rate, int out_channels) {
    SRAudioDecoder *decoder = calloc(1, sizeof(SRAudioDecoder));
    if (!decoder) {
        sr_set_error("Failed to allocate audio decoder");
        return NULL;
    }

    decoder->out_sample_rate = out_sample_rate;
    decoder->out_channels = out_channels;
    decoder->stream_index = -1;

    /* Allocate sample buffer */
    decoder->sample_buffer_capacity = INITIAL_BUFFER_FRAMES * out_channels;
    decoder->sample_buffer = malloc(decoder->sample_buffer_capacity * sizeof(float));
    if (!decoder->sample_buffer) {
        sr_set_error("Failed to allocate sample buffer");
        free(decoder);
        return NULL;
    }

    /* Allocate AVFrame and AVPacket */
    decoder->frame = av_frame_alloc();
    decoder->packet = av_packet_alloc();
    if (!decoder->frame || !decoder->packet) {
        sr_set_error("Failed to allocate FFmpeg frame/packet");
        sr_audio_decoder_destroy(decoder);
        return NULL;
    }

    return decoder;
}

void sr_audio_decoder_destroy(SRAudioDecoder *decoder) {
    if (!decoder) return;

    sr_audio_decoder_close(decoder);

    free(decoder->sample_buffer);
    av_frame_free(&decoder->frame);
    av_packet_free(&decoder->packet);
    free(decoder);
}

SRError sr_audio_decoder_open(SRAudioDecoder *decoder, const char *filepath) {
    if (!decoder || !filepath) {
        return sr_set_error_code(SR_ERROR_INVALID_ARGUMENT, "Invalid decoder or filepath");
    }

    /* Close any previously open file */
    sr_audio_decoder_close(decoder);

    /* Open input file */
    int ret = avformat_open_input(&decoder->fmt_ctx, filepath, NULL, NULL);
    if (ret < 0) {
        char errbuf[AV_ERROR_MAX_STRING_SIZE];
        av_strerror(ret, errbuf, sizeof(errbuf));
        return sr_set_error_code(SR_ERROR_FILE_NOT_FOUND, "Cannot open '%s': %s", filepath, errbuf);
    }

    /* Find stream info */
    ret = avformat_find_stream_info(decoder->fmt_ctx, NULL);
    if (ret < 0) {
        avformat_close_input(&decoder->fmt_ctx);
        return sr_set_error_code(SR_ERROR_DECODE_FAILED, "Cannot find stream info");
    }

    /* Find best audio stream */
    decoder->stream_index = av_find_best_stream(
        decoder->fmt_ctx, AVMEDIA_TYPE_AUDIO, -1, -1, NULL, 0
    );
    if (decoder->stream_index < 0) {
        avformat_close_input(&decoder->fmt_ctx);
        return sr_set_error_code(SR_ERROR_UNSUPPORTED_FORMAT, "No audio stream found");
    }

    AVStream *stream = decoder->fmt_ctx->streams[decoder->stream_index];
    AVCodecParameters *codecpar = stream->codecpar;

    /* Find decoder */
    const AVCodec *codec = avcodec_find_decoder(codecpar->codec_id);
    if (!codec) {
        avformat_close_input(&decoder->fmt_ctx);
        return sr_set_error_code(SR_ERROR_UNSUPPORTED_FORMAT, "Unsupported audio codec");
    }

    /* Create codec context */
    decoder->codec_ctx = avcodec_alloc_context3(codec);
    if (!decoder->codec_ctx) {
        avformat_close_input(&decoder->fmt_ctx);
        return sr_set_error_code(SR_ERROR_OUT_OF_MEMORY, "Cannot allocate codec context");
    }

    ret = avcodec_parameters_to_context(decoder->codec_ctx, codecpar);
    if (ret < 0) {
        avcodec_free_context(&decoder->codec_ctx);
        avformat_close_input(&decoder->fmt_ctx);
        return sr_set_error_code(SR_ERROR_DECODE_FAILED, "Cannot copy codec params");
    }

    /* Open codec */
    ret = avcodec_open2(decoder->codec_ctx, codec, NULL);
    if (ret < 0) {
        avcodec_free_context(&decoder->codec_ctx);
        avformat_close_input(&decoder->fmt_ctx);
        return sr_set_error_code(SR_ERROR_DECODE_FAILED, "Cannot open codec");
    }

    /* Create resampler */
    AVChannelLayout out_ch_layout;
    av_channel_layout_default(&out_ch_layout, decoder->out_channels);

    ret = swr_alloc_set_opts2(
        &decoder->swr_ctx,
        &out_ch_layout,
        AV_SAMPLE_FMT_FLT,
        decoder->out_sample_rate,
        &decoder->codec_ctx->ch_layout,
        decoder->codec_ctx->sample_fmt,
        decoder->codec_ctx->sample_rate,
        0, NULL
    );
    if (ret < 0 || !decoder->swr_ctx) {
        avcodec_free_context(&decoder->codec_ctx);
        avformat_close_input(&decoder->fmt_ctx);
        return sr_set_error_code(SR_ERROR_DECODE_FAILED, "Cannot create resampler");
    }

    ret = swr_init(decoder->swr_ctx);
    if (ret < 0) {
        swr_free(&decoder->swr_ctx);
        avcodec_free_context(&decoder->codec_ctx);
        avformat_close_input(&decoder->fmt_ctx);
        return sr_set_error_code(SR_ERROR_DECODE_FAILED, "Cannot initialize resampler");
    }

    /* Extract metadata and cover art */
    extract_metadata(decoder);
    extract_cover_art(decoder);

    /* Reset state */
    decoder->sample_buffer_size = 0;
    decoder->sample_buffer_pos = 0;
    decoder->eof = false;
    decoder->total_samples_consumed = 0;

    SR_LOG_INFO("Opened: %s - %s", decoder->track_info.artist, decoder->track_info.title);

    return SR_OK;
}

void sr_audio_decoder_close(SRAudioDecoder *decoder) {
    if (!decoder) return;

    if (decoder->swr_ctx) {
        swr_free(&decoder->swr_ctx);
    }
    if (decoder->codec_ctx) {
        avcodec_free_context(&decoder->codec_ctx);
    }
    if (decoder->fmt_ctx) {
        avformat_close_input(&decoder->fmt_ctx);
    }

    clear_track_info(&decoder->track_info);
    free(decoder->embedded_lyrics);
    decoder->embedded_lyrics = NULL;

    decoder->stream_index = -1;
    decoder->sample_buffer_size = 0;
    decoder->sample_buffer_pos = 0;
    decoder->eof = false;
}

static int decode_frames(SRAudioDecoder *decoder) {
    /* Decode packets until we have enough samples or EOF */
    while (decoder->sample_buffer_size < decoder->sample_buffer_capacity / 2) {
        int ret = av_read_frame(decoder->fmt_ctx, decoder->packet);
        if (ret < 0) {
            if (ret == AVERROR_EOF) {
                /* Flush decoder */
                avcodec_send_packet(decoder->codec_ctx, NULL);
            } else {
                decoder->eof = true;
                return 0;
            }
        } else if (decoder->packet->stream_index != decoder->stream_index) {
            av_packet_unref(decoder->packet);
            continue;
        } else {
            ret = avcodec_send_packet(decoder->codec_ctx, decoder->packet);
            av_packet_unref(decoder->packet);
            if (ret < 0) {
                continue;  /* Skip bad packets */
            }
        }

        /* Receive decoded frames */
        while (1) {
            ret = avcodec_receive_frame(decoder->codec_ctx, decoder->frame);
            if (ret == AVERROR(EAGAIN)) {
                break;
            } else if (ret == AVERROR_EOF) {
                decoder->eof = true;
                return decoder->sample_buffer_size;
            } else if (ret < 0) {
                SR_LOG_ERROR("Decode error: %d", ret);
                decoder->eof = true;
                return -1;
            }

            /* Resample */
            int out_samples = swr_get_out_samples(decoder->swr_ctx, decoder->frame->nb_samples);

            /* Ensure buffer has space */
            int required_size = decoder->sample_buffer_size + out_samples * decoder->out_channels;
            if (required_size > decoder->sample_buffer_capacity) {
                int new_capacity = decoder->sample_buffer_capacity * 2;
                while (new_capacity < required_size) {
                    new_capacity *= 2;
                }
                float *new_buffer = realloc(decoder->sample_buffer, new_capacity * sizeof(float));
                if (!new_buffer) {
                    SR_LOG_ERROR("Cannot expand sample buffer");
                    av_frame_unref(decoder->frame);
                    return -1;
                }
                decoder->sample_buffer = new_buffer;
                decoder->sample_buffer_capacity = new_capacity;
            }

            /* Convert samples */
            uint8_t *out_ptr = (uint8_t *)(decoder->sample_buffer + decoder->sample_buffer_size);
            int converted = swr_convert(
                decoder->swr_ctx,
                &out_ptr, out_samples,
                (const uint8_t **)decoder->frame->extended_data, decoder->frame->nb_samples
            );
            if (converted > 0) {
                decoder->sample_buffer_size += converted * decoder->out_channels;
            }

            av_frame_unref(decoder->frame);
        }

        if (decoder->eof) break;
    }

    return decoder->sample_buffer_size;
}

int sr_audio_decoder_read(SRAudioDecoder *decoder, float *out_samples, int num_frames) {
    if (!decoder || !out_samples || num_frames <= 0) {
        return 0;
    }

    if (!decoder->fmt_ctx) {
        return 0;  /* No file open */
    }

    int samples_needed = num_frames * decoder->out_channels;
    int samples_available = decoder->sample_buffer_size - decoder->sample_buffer_pos;

    /* Decode more if needed */
    if (samples_available < samples_needed && !decoder->eof) {
        /* Shift remaining samples to beginning */
        if (decoder->sample_buffer_pos > 0 && samples_available > 0) {
            memmove(decoder->sample_buffer,
                    decoder->sample_buffer + decoder->sample_buffer_pos,
                    samples_available * sizeof(float));
        }
        decoder->sample_buffer_size = samples_available;
        decoder->sample_buffer_pos = 0;

        /* Decode more frames */
        decode_frames(decoder);
        samples_available = decoder->sample_buffer_size;
    }

    /* Copy samples to output */
    int samples_to_copy = samples_needed;
    if (samples_to_copy > samples_available) {
        samples_to_copy = samples_available;
    }

    if (samples_to_copy > 0) {
        memcpy(out_samples,
               decoder->sample_buffer + decoder->sample_buffer_pos,
               samples_to_copy * sizeof(float));
        decoder->sample_buffer_pos += samples_to_copy;

        /* Track consumed samples for position tracking */
        int frames_consumed = samples_to_copy / decoder->out_channels;
        decoder->total_samples_consumed += frames_consumed;
    }

    return samples_to_copy / decoder->out_channels;
}

bool sr_audio_decoder_eof(SRAudioDecoder *decoder) {
    if (!decoder) return true;
    return decoder->eof && (decoder->sample_buffer_pos >= decoder->sample_buffer_size);
}

const SRTrackInfo *sr_audio_decoder_get_track_info(SRAudioDecoder *decoder) {
    if (!decoder) return NULL;
    return &decoder->track_info;
}

const char *sr_audio_decoder_get_embedded_lyrics(const SRAudioDecoder *decoder) {
    if (!decoder) return NULL;
    return decoder->embedded_lyrics;
}

int64_t sr_audio_decoder_get_position(SRAudioDecoder *decoder) {
    if (!decoder || !decoder->fmt_ctx) return -1;

    /* Calculate position from samples consumed */
    int64_t position_ms = (decoder->total_samples_consumed * 1000LL) / decoder->out_sample_rate;

    return position_ms;
}

double sr_audio_decoder_get_position_sec(SRAudioDecoder *decoder) {
    if (!decoder || !decoder->fmt_ctx || decoder->out_sample_rate <= 0) return -1.0;

    return (double)decoder->total_samples_consumed / (double)decoder->out_sample_rate;
}
