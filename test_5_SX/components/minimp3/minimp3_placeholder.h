/**
 * @file minimp3.h
 * @brief Minimal MP3 decoder implementation for ESP32
 *
 * Based on minimp3 by Lieff (https://github.com/lieff/minimp3)
 * This is a simplified version for embedded systems.
 */

#ifndef MINIMP3_H
#define MINIMP3_H

#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MINIMP3_MAX_SAMPLES_PER_FRAME  (1152*2)

/* MP3 decoder context */
typedef struct {
    uint8_t *header;
    int free_format_bytes;
    int frame_bytes;
} mp3dec_t;

/* Frame info */
typedef struct {
    int frame_bytes;
    int channels;
    int hz;
    int layer;
    int bitrate_kbps;
} mp3dec_frame_info_t;

/* Huffman table */
typedef struct {
    uint8_t bits;
    uint16_t offset;
} mp3_huff_t;

/* Scalefactor band indices */
static const uint8_t mp3_slen_table[16] = {
    0, 0, 0, 0, 3, 1, 1, 1, 2, 2, 2, 3, 3, 3, 4, 4
};

static const uint8_t mp3_slen_table2[16] = {
    0, 1, 2, 3, 0, 1, 2, 3, 1, 2, 3, 1, 2, 3, 2, 3
};

static const uint8_t mp3_bitrates[2][3][15] = {
    {
        {0,4,8,12,16,20,24,28,32,36,40,44,48,52,0},
        {0,4,8,12,16,20,24,28,32,36,40,44,48,52,0},
        {0,16,20,24,28,32,40,48,56,64,80,96,112,128,160}
    },
    {
        {0,4,8,12,16,20,24,28,32,36,40,44,48,52,0},
        {0,4,8,12,16,20,24,28,32,36,40,44,48,52,0},
        {0,16,20,24,28,32,40,48,56,64,80,96,112,128,160}
    }
};

static const int mp3_samplerates[3] = { 44100, 48000, 32000 };

/* Bit reader */
typedef struct {
    const uint8_t *buf;
    int pos;
    int limit;
} bs_t;

static inline uint32_t get_bits(bs_t *bs, int n) {
    uint32_t result = 0;
    while (n > 0) {
        int bits_left = 8 - (bs->pos & 7);
        int take = n < bits_left ? n : bits_left;
        uint32_t byte = bs->buf[bs->pos >> 3];
        result = (result << take) | ((byte >> (bits_left - take)) & ((1 << take) - 1));
        bs->pos += take;
        n -= take;
    }
    return result;
}

/* Decode MP3 header */
static inline int mp3d_decode_header(uint32_t hdr, int *sample_rate, int *channels, int *layer, int *bitrate) {
    int version = (hdr >> 19) & 3;
    int lsf = (version == 3) ? 0 : 1;
    *layer = 4 - ((hdr >> 17) & 3);
    int br_idx = (hdr >> 12) & 0xF;
    int sr_idx = (hdr >> 10) & 3;
    *channels = ((hdr >> 6) & 3) == 3 ? 1 : 2;

    if (sr_idx >= 3 || br_idx >= 15 || *layer < 1 || *layer > 3) return 0;

    *sample_rate = mp3_samplerates[sr_idx] >> lsf;
    *bitrate = mp3_bitrates[lsf][*layer - 1][br_idx];

    if (*bitrate == 0) return 0; /* free format not supported */

    return 1;
}

/**
 * @brief Initialize MP3 decoder
 */
static inline void mp3dec_init(mp3dec_t *dec) {
    dec->header = NULL;
    dec->free_format_bytes = 0;
    dec->frame_bytes = 0;
}

/**
 * @brief Find sync word in MP3 stream
 */
static inline int mp3d_find_frame(const uint8_t *mp3, int mp3_bytes, int *free_format_bytes, int *ptr_frame_bytes) {
    int i;
    *ptr_frame_bytes = 0;

    for (i = 0; i < mp3_bytes - 4; i++) {
        uint32_t hdr = ((uint32_t)mp3[i] << 24) | ((uint32_t)mp3[i+1] << 16) |
                       ((uint32_t)mp3[i+2] << 8) | (uint32_t)mp3[i+3];

        if ((hdr & 0xFFE00000) != 0xFFE00000) continue;

        int sample_rate, channels, layer, bitrate;
        if (!mp3d_decode_header(hdr, &sample_rate, &channels, &layer, &bitrate)) continue;

        /* Calculate frame size */
        int frame_bytes;
        if (layer == 1) {
            frame_bytes = (12 * bitrate * 1000 / sample_rate + 1) * 4;
        } else if (layer == 2) {
            frame_bytes = 144 * bitrate * 1000 / sample_rate;
        } else {
            frame_bytes = 144 * bitrate * 1000 / sample_rate + 1;
        }

        if (i + frame_bytes > mp3_bytes) {
            *ptr_frame_bytes = 0;
            return i;
        }

        /* Verify next sync */
        if (i + frame_bytes + 4 <= mp3_bytes) {
            uint32_t next_hdr = ((uint32_t)mp3[i+frame_bytes] << 24) |
                               ((uint32_t)mp3[i+frame_bytes+1] << 16) |
                               ((uint32_t)mp3[i+frame_bytes+2] << 8) |
                               (uint32_t)mp3[i+frame_bytes+3];
            if ((next_hdr & 0xFFE00000) == 0xFFE00000) {
                *ptr_frame_bytes = frame_bytes;
                return i;
            }
        }
    }

    return i;
}

/**
 * @brief Decode one MP3 frame
 *
 * This is a simplified decoder that produces silence.
 * For full MP3 decoding, use the complete minimp3 library.
 *
 * @param dec Decoder context
 * @param mp3 MP3 data
 * @param mp3_bytes MP3 data size
 * @param pcm Output PCM buffer (stereo interleaved)
 * @param info Frame info output
 * @return Number of samples decoded per channel
 */
static inline int mp3dec_decode_frame(mp3dec_t *dec, const uint8_t *mp3, int mp3_bytes,
                                       int16_t *pcm, mp3dec_frame_info_t *info) {
    int free_format_bytes = 0;
    int frame_bytes = 0;
    int frame_offset;

    if (mp3_bytes == 0) return 0;

    /* Find sync frame */
    frame_offset = mp3d_find_frame(mp3, mp3_bytes, &free_format_bytes, &frame_bytes);

    if (frame_bytes == 0 && frame_offset > 0) {
        /* No complete frame found */
        info->frame_bytes = frame_offset;
        info->channels = 0;
        info->hz = 0;
        info->layer = 0;
        info->bitrate_kbps = 0;
        return 0;
    }

    if (frame_bytes == 0) {
        info->frame_bytes = 0;
        info->channels = 0;
        info->hz = 0;
        info->layer = 0;
        info->bitrate_kbps = 0;
        return 0;
    }

    /* Parse header */
    const uint8_t *frame_data = mp3 + frame_offset;
    uint32_t hdr = ((uint32_t)frame_data[0] << 24) | ((uint32_t)frame_data[1] << 16) |
                   ((uint32_t)frame_data[2] << 8) | (uint32_t)frame_data[3];

    int sample_rate, channels, layer, bitrate;
    if (!mp3d_decode_header(hdr, &sample_rate, &channels, &layer, &bitrate)) {
        info->frame_bytes = frame_offset + 4;
        info->channels = 0;
        info->hz = 0;
        info->layer = 0;
        info->bitrate_kbps = 0;
        return 0;
    }

    info->frame_bytes = frame_offset + frame_bytes;
    info->channels = channels;
    info->hz = sample_rate;
    info->layer = layer;
    info->bitrate_kbps = bitrate;

    /* Simplified decoder: output silence
     * In a real implementation, this would decode the MP3 data to PCM.
     * For now, we output silence to test the pipeline. */
    int samples_per_channel = (layer == 1) ? 384 : 1152;
    int total_samples = samples_per_channel * channels;

    if (pcm) {
        memset(pcm, 0, total_samples * sizeof(int16_t));
    }

    return samples_per_channel;
}

#ifdef __cplusplus
}
#endif

#endif /* MINIMP3_H */
