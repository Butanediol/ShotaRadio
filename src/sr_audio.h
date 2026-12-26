/**
 * @file sr_audio.h
 * @brief Audio decoding and metadata extraction
 */

#ifndef SR_AUDIO_H
#define SR_AUDIO_H

#include <shotaradio/shotaradio.h>
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libswresample/swresample.h>

/* ===== Audio Decoder ===== */

typedef struct SRAudioDecoder {
    /* FFmpeg contexts */
    AVFormatContext *fmt_ctx;
    AVCodecContext *codec_ctx;
    SwrContext *swr_ctx;
    int stream_index;

    /* Decoded audio buffer (float, interleaved stereo) */
    float *sample_buffer;
    int sample_buffer_capacity;  /* Max samples that can fit */
    int sample_buffer_size;      /* Current number of valid samples */
    int sample_buffer_pos;       /* Read position in buffer */

    /* Output format */
    int out_sample_rate;
    int out_channels;

    /* Track metadata */
    SRTrackInfo track_info;
    char *embedded_lyrics;       /* Optional embedded lyrics tag (LYRICS / USLT) */

    /* Decoding state */
    AVFrame *frame;
    AVPacket *packet;
    bool eof;

    /* Position tracking */
    int64_t total_samples_consumed;  /* Total samples read since file open */
} SRAudioDecoder;

/**
 * Create a new audio decoder.
 *
 * @param out_sample_rate Target sample rate (e.g., 48000)
 * @param out_channels Target channel count (e.g., 2)
 * @return New decoder, or NULL on error
 */
SRAudioDecoder *sr_audio_decoder_create(int out_sample_rate, int out_channels);

/**
 * Destroy an audio decoder.
 *
 * @param decoder Decoder to destroy (safe to pass NULL)
 */
void sr_audio_decoder_destroy(SRAudioDecoder *decoder);

/**
 * Open an audio file for decoding.
 *
 * @param decoder Decoder instance
 * @param filepath Path to audio file
 * @return SR_OK on success, error code on failure
 */
SRError sr_audio_decoder_open(SRAudioDecoder *decoder, const char *filepath);

/**
 * Close the current file.
 *
 * @param decoder Decoder instance
 */
void sr_audio_decoder_close(SRAudioDecoder *decoder);

/**
 * Get samples from the decoder.
 * Returns interleaved float samples (L R L R...).
 *
 * @param decoder Decoder instance
 * @param out_samples Output buffer for samples
 * @param num_frames Number of frames (sample pairs for stereo) to read
 * @return Number of frames actually read, 0 on EOF, negative on error
 */
int sr_audio_decoder_read(SRAudioDecoder *decoder, float *out_samples, int num_frames);

/**
 * Check if the decoder has reached end of file.
 *
 * @param decoder Decoder instance
 * @return true if EOF
 */
bool sr_audio_decoder_eof(SRAudioDecoder *decoder);

/**
 * Get track info for the currently open file.
 *
 * @param decoder Decoder instance
 * @return Pointer to track info (valid until file is closed)
 */
const SRTrackInfo *sr_audio_decoder_get_track_info(SRAudioDecoder *decoder);

/**
 * Get current position in the track.
 *
 * @param decoder Decoder instance
 * @return Position in milliseconds
 */
int64_t sr_audio_decoder_get_position(SRAudioDecoder *decoder);

/**
 * Get current position in the track with sub-millisecond precision.
 *
 * @param decoder Decoder instance
 * @return Position in seconds, or negative on error
 */
double sr_audio_decoder_get_position_sec(SRAudioDecoder *decoder);

/**
 * Get embedded lyrics text from the currently open file's metadata tags, if any.
 *
 * @param decoder Decoder instance
 * @return Pointer to UTF-8 lyrics string (valid until file is closed), or NULL
 */
const char *sr_audio_decoder_get_embedded_lyrics(const SRAudioDecoder *decoder);

#endif /* SR_AUDIO_H */
