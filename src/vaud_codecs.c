/* SPDX-License-Identifier: MIT */
#include <vitaaudio/vitaaudio.h>
#include <stdlib.h>
#include <string.h>

static inline int16_t clamp_s16_i32(int32_t v) {
#if defined(__ARM_ARCH) && (__ARM_ARCH >= 6) && defined(__GNUC__)
    int32_t out;
    __asm__("ssat %0, #16, %1" : "=r"(out) : "r"(v));
    return (int16_t)out;
#else
    if (v >  32767) return  32767;
    if (v < -32768) return -32768;
    return (int16_t)v;
#endif
}

static inline int16_t clamp_s16(int64_t v) {
    if (v >  32767) return  32767;
    if (v < -32768) return -32768;
    return (int16_t)v;
}

static inline uint16_t read_le16(const uint8_t *p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static inline uint32_t read_le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/* =========================================================================
 * GameCube / Wii DSP-ADPCM Decoder (8 bytes -> 14 S16 samples)
 * ========================================================================= */

void vaud_decode_gc_adpcm_frame(const uint8_t frame[8], VaudGcAdpcmState *state, int16_t out14[14]) {
    if (!frame || !state || !out14) return;
    uint8_t header = frame[0];
    uint32_t pred  = (uint32_t)((header >> 4) & 0x07u);
    int32_t  scale = 1 << (header & 0x0Fu);
    int32_t  c1    = (int32_t)state->coef[pred * 2u + 0u];
    int32_t  c2    = (int32_t)state->coef[pred * 2u + 1u];
    int32_t  yn1   = (int32_t)state->yn1;
    int32_t  yn2   = (int32_t)state->yn2;

    for (uint32_t b = 0; b < 7u; ++b) {
        uint8_t byte = frame[1u + b];
        /* Branchless 4-bit signed nibble decode; 32x32->32/64 MAC (zero __aeabi_lmul!) */
        int32_t hi = ((int32_t)(byte >> 4) ^ 8) - 8;
        int32_t lo = ((int32_t)(byte & 0x0Fu) ^ 8) - 8;

        int64_t acc0 = (int64_t)((hi * scale) * 2048 + 1024) +
                       (int64_t)(c1 * yn1) + (int64_t)(c2 * yn2);
        int16_t s0 = clamp_s16(acc0 >> 11);
        out14[b * 2u + 0u] = s0;
        yn2 = yn1;
        yn1 = (int32_t)s0;

        int64_t acc1 = (int64_t)((lo * scale) * 2048 + 1024) +
                       (int64_t)(c1 * yn1) + (int64_t)(c2 * yn2);
        int16_t s1 = clamp_s16(acc1 >> 11);
        out14[b * 2u + 1u] = s1;
        yn2 = yn1;
        yn1 = (int32_t)s1;
    }

    state->yn1 = (int16_t)yn1;
    state->yn2 = (int16_t)yn2;
}

/* =========================================================================
 * PS1 / PS2 Sony VAG ADPCM Decoder (16 bytes -> 28 S16 samples)
 * ========================================================================= */

uint8_t vaud_decode_ps2_vag_block(const uint8_t block[16], VaudPs2VagState *state, int16_t out28[28]) {
    /* Standard 5 Sony SPU/SPU2 fixed-point filter pairs (scaled by 64) */
    static const int32_t kFilter[5][2] = {
        {   0,   0 },
        {  60,   0 },
        { 115, -52 },
        {  98, -55 },
        { 122, -60 }
    };
    if (!block || !state || !out28) return 0u;

    uint8_t predict = (uint8_t)((block[0] >> 4) & 0x0Fu);
    uint8_t shift   = (uint8_t)(block[0] & 0x0Fu);
    uint8_t flags   = block[1];
    if (predict > 4u) predict = 0u;
    if (shift > 12u)  shift   = 9u;

    int32_t f0 = kFilter[predict][0];
    int32_t f1 = kFilter[predict][1];
    int32_t s1 = state->s1;
    int32_t s2 = state->s2;

    for (uint32_t i = 0; i < 14u; ++i) {
        uint8_t b = block[2u + i];
        int32_t nibs[2];
        nibs[0] = (int32_t)(int16_t)((uint16_t)(b & 0x0Fu) << 12) >> shift;
        nibs[1] = (int32_t)(int16_t)((uint16_t)(b & 0xF0u) <<  8) >> shift;

        for (uint32_t j = 0; j < 2u; ++j) {
            int32_t sample = nibs[j] + ((s1 * f0 + s2 * f1 + 32) >> 6);
            int16_t clamped = clamp_s16_i32(sample);
            out28[i * 2u + j] = clamped;
            s2 = s1;
            s1 = (int32_t)clamped;
        }
    }

    state->s1 = s1;
    state->s2 = s2;
    return flags;
}

/* =========================================================================
 * PCM WAV Parser (8-bit unsigned / 16-bit signed, Mono / Stereo)
 * ========================================================================= */

VaudResult vaud_parse_wav_s16(const void *wav_data, size_t wav_bytes,
                              int16_t **out_pcm, uint32_t *out_frames,
                              uint32_t *out_rate, uint32_t *out_channels) {
    if (!wav_data || wav_bytes < 44u || !out_pcm || !out_frames || !out_rate || !out_channels) {
        return VAUD_ERR_INVALID_ARG;
    }
    const uint8_t *p = (const uint8_t *)wav_data;
    if (memcmp(p, "RIFF", 4) != 0 || memcmp(p + 8, "WAVE", 4) != 0) {
        return VAUD_ERR_FORMAT;
    }

    uint16_t audio_fmt = 0u, channels = 0u, bps = 0u;
    uint32_t sample_rate = 0u;
    const uint8_t *data_ptr = NULL;
    uint32_t data_size = 0u;

    size_t off = 12u;
    while (wav_bytes - off >= 8u) {
        const uint8_t *ch = p + off;
        uint32_t csize = read_le32(ch + 4);
        off += 8u;
        if ((size_t)csize > wav_bytes - off) csize = (uint32_t)(wav_bytes - off);

        if (memcmp(ch, "fmt ", 4) == 0 && csize >= 16u) {
            audio_fmt   = read_le16(p + off + 0);
            channels    = read_le16(p + off + 2);
            sample_rate = read_le32(p + off + 4);
            bps         = read_le16(p + off + 14);
        } else if (memcmp(ch, "data", 4) == 0) {
            data_ptr  = p + off;
            data_size = csize;
        }
        off += (size_t)csize;
        if ((csize & 1u) != 0u) {
            if (wav_bytes - off < 1u) break;
            off += 1u;
        }
    }

    if (audio_fmt != 1u || (channels != 1u && channels != 2u) ||
        (bps != 8u && bps != 16u) || sample_rate == 0u || !data_ptr || data_size == 0u) {
        return VAUD_ERR_FORMAT;
    }

    uint32_t bytes_per_frame = (uint32_t)channels * (uint32_t)(bps / 8u);
    uint32_t frames = data_size / bytes_per_frame;
    if (frames == 0u) return VAUD_ERR_FORMAT;
    if ((size_t)frames > SIZE_MAX / ((size_t)channels * sizeof(int16_t))) return VAUD_ERR_OOM;

    int16_t *pcm = (int16_t *)malloc((size_t)frames * (size_t)channels * sizeof(int16_t));
    if (!pcm) return VAUD_ERR_OOM;

    if (bps == 16u) {
        uint32_t total = frames * channels;
#if (defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__) || defined(__vita__) || defined(_WIN32)
        memcpy(pcm, data_ptr, (size_t)total * sizeof(int16_t));
#else
        for (uint32_t i = 0; i < total; ++i) {
            pcm[i] = (int16_t)read_le16(data_ptr + (size_t)i * 2u);
        }
#endif
    } else {
        uint32_t total = frames * channels;
        for (uint32_t i = 0; i < total; ++i) {
            pcm[i] = (int16_t)(((int32_t)data_ptr[i] - 128) * 256);
        }
    }

    *out_pcm      = pcm;
    *out_frames   = frames;
    *out_rate     = sample_rate;
    *out_channels = channels;
    return VAUD_OK;
}
