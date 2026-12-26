/* SPDX-License-Identifier: MIT */
#ifndef VITAAUDIO_TYPES_H
#define VITAAUDIO_TYPES_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define VAUD_DEFAULT_SAMPLE_RATE  48000u
#define VAUD_DEFAULT_GRAIN        256u  /* 256 samples @ 48 kHz = 5.33 ms latency */
#define VAUD_MAX_VOICES           64u
#define VAUD_MAX_STREAMS          8u

typedef struct VaudClip   VaudClip;
typedef struct VaudStream VaudStream;
typedef uint32_t          VaudVoice;

#define VAUD_INVALID_VOICE 0u

typedef enum {
    VAUD_OK               =  0,
    VAUD_ERR_INVALID_ARG  = -1,
    VAUD_ERR_ALREADY_INIT = -2,
    VAUD_ERR_NOT_INIT     = -3,
    VAUD_ERR_OOM          = -4,
    VAUD_ERR_FORMAT       = -5,
    VAUD_ERR_NO_VOICE     = -6,
    VAUD_ERR_SYS          = -7
} VaudResult;

typedef enum {
    VAUD_PORT_MAIN = 0, /* SCE_AUDIO_OUT_PORT_TYPE_MAIN (low-latency SFX/game audio) */
    VAUD_PORT_BGM  = 1  /* SCE_AUDIO_OUT_PORT_TYPE_BGM  (background music port) */
} VaudPortType;

typedef enum {
    VAUD_FMT_S16_MONO   = 0,
    VAUD_FMT_S16_STEREO = 1
} VaudSampleFormat;

typedef struct {
    int16_t coef[16]; /* 8 pairs of GameCube/Wii DSP-ADPCM filter coefficients */
    int16_t yn1;      /* History sample t-1 */
    int16_t yn2;      /* History sample t-2 */
} VaudGcAdpcmState;

typedef struct {
    int32_t s1;       /* History sample t-1 */
    int32_t s2;       /* History sample t-2 */
} VaudPs2VagState;

typedef struct {
    uint32_t     sample_rate;       /* Default: 48000 (Vita native) */
    uint32_t     grain_samples;     /* 64..4096, multiple of 64 (default: 256 -> 5.3ms) */
    uint32_t     max_voices;        /* 1..64 (default: 32) */
    VaudPortType port_type;         /* Default: VAUD_PORT_MAIN */
    int32_t      thread_priority;   /* Vita thread priority (default: 0x40 = high) */
    uint32_t     thread_cpu_mask;   /* Default: 0x40000 (ARM Core 2, off Core 0 game thread) */
    bool         soft_limiter;      /* Gentle tanh-like limiting above +/-0.95 (default: true) */
} VaudDesc;

typedef struct {
    float volume;     /* 0.0..2.0 (default: 1.0) */
    float pan;        /* -1.0 (left) .. 0.0 (center) .. +1.0 (right) */
    float pitch;      /* Playback speed ratio (default: 1.0) */
    bool  loop;       /* Loop clip seamlessly */
    uint32_t loop_start_frame;
    uint32_t loop_end_frame; /* 0 = end of clip */
} VaudPlayDesc;

typedef struct {
    uint32_t active_voices;
    uint32_t active_streams;
    uint32_t underruns;
    uint32_t clipped_samples;
    float    mix_cpu_ms;
    uint64_t frames_mixed;
} VaudStats;

#ifdef __cplusplus
}
#endif

#endif /* VITAAUDIO_TYPES_H */
