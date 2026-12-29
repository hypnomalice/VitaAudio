/* SPDX-License-Identifier: MIT */
#include <vitaaudio/vitaaudio.h>
#include <math.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#ifdef __ARM_NEON
#include <arm_neon.h>
#endif

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

struct VaudClip {
    int16_t *samples;
    uint32_t frame_count;
    uint32_t sample_rate;
    uint32_t channels; /* 1 or 2 */
};

#define VAUD_CMD_RING_CAP  256u
#define VAUD_CMD_RING_MASK (VAUD_CMD_RING_CAP - 1u)

typedef enum {
    VAUD_CMD_SET_VOLUME = 1u,
    VAUD_CMD_SET_PAN    = 2u,
    VAUD_CMD_SET_PITCH  = 3u
} VaudCmdKind;

typedef struct {
    VaudVoice handle;
    uint32_t  kind;
    float     v0;
    float     v1;
    float     v2;
} VaudVoiceCmd;

struct VaudStream {
    int16_t        *ring;
    uint32_t        mask;          /* ring_frames - 1 */
    uint32_t        capacity;      /* power-of-two frames */
    uint32_t        channels;      /* 1 or 2 */
    uint32_t        source_rate;
    _Atomic uint32_t write_pos;
    _Atomic uint32_t read_pos;
    uint64_t        frac_phase_q32; /* Q32.32 fractional frame offset in [0, 2^32) */
    float           volume;
    bool            paused;
    _Atomic bool    in_use;
};

typedef struct {
    const VaudClip *clip;
    uint32_t        handle;
    bool            active;
    bool            paused;
    bool            loop;
    uint32_t        loop_start;
    uint32_t        loop_end;
    uint64_t        cursor_q32; /* Q32.32 fixed-point playback cursor */
    float           pitch;
    float           vol_target;
    float           vol_cur;
    float           pan;
    float           pan_l;
    float           pan_r;
} VaudVoiceSlot;

typedef struct {
    bool             initialized;
    VaudDesc         desc;
    _Atomic uint32_t master_vol_bits;
    _Atomic uint32_t mix_cpu_ms_bits;
    uint32_t         next_gen;
    VaudVoiceSlot    voices[VAUD_MAX_VOICES];
    VaudStream       streams[VAUD_MAX_STREAMS];
    /* Lock-free SPSC control ring for Core 0 -> Core 2 real-time voice updates */
    VaudVoiceCmd     cmd_ring[VAUD_CMD_RING_CAP];
    _Atomic uint32_t cmd_write;
    _Atomic uint32_t cmd_read;
    float           *mix_buf;
    uint32_t         mix_cap_frames;
    VaudStats        stats;
} VaudEngine;

static VaudEngine g_vaud;

static inline uint32_t vaud_f32_to_u32(float f) {
    uint32_t u;
    memcpy(&u, &f, sizeof(u));
    return u;
}

static inline float vaud_u32_to_f32(uint32_t u) {
    float f;
    memcpy(&f, &u, sizeof(f));
    return f;
}

/* Forward hooks implemented in vaud_vita.c */
VaudResult vaud_hw_start(const VaudDesc *desc);
void       vaud_hw_stop(void);
void       vaud_lock(void);
void       vaud_unlock(void);
void       vaud_report_mix_cpu_ms(float ms);

void vaud_report_mix_cpu_ms(float ms) {
    /* Lock-free atomic EMA update: zero second mutex acquire per grain */
    float prev = vaud_u32_to_f32(atomic_load_explicit(&g_vaud.mix_cpu_ms_bits, memory_order_relaxed));
    float next = (prev <= 0.0f) ? ms : (prev * 0.85f + ms * 0.15f);
    atomic_store_explicit(&g_vaud.mix_cpu_ms_bits, vaud_f32_to_u32(next), memory_order_relaxed);
}

static inline bool vaud_mul_overflow(size_t a, size_t b, size_t *out) {
    if (b != 0u && a > SIZE_MAX / b) return true;
    *out = a * b;
    return false;
}

static float clampf(float v, float lo, float hi) {
    if (!(v >= lo)) return lo;
    if (v > hi) return hi;
    return v;
}

static void compute_pan_gains(float pan, float *out_l, float *out_r) {
    float angle = (pan + 1.0f) * (float)(M_PI * 0.25);
    *out_l = cosf(angle);
    *out_r = sinf(angle);
}

void vaud_desc_defaults(VaudDesc *desc) {
    if (!desc) return;
    memset(desc, 0, sizeof(*desc));
    desc->sample_rate     = VAUD_DEFAULT_SAMPLE_RATE;
    desc->grain_samples   = VAUD_DEFAULT_GRAIN;
    desc->max_voices      = 32u;
    desc->port_type       = VAUD_PORT_MAIN;
    desc->thread_priority = 0x40;
    desc->thread_cpu_mask = 0x40000u; /* ARM Core 2 */
    desc->soft_limiter    = true;
}

void vaud_play_desc_defaults(VaudPlayDesc *desc) {
    if (!desc) return;
    memset(desc, 0, sizeof(*desc));
    desc->volume = 1.0f;
    desc->pan    = 0.0f;
    desc->pitch  = 1.0f;
    desc->loop   = false;
}

VaudResult vaud_init(const VaudDesc *desc) {
    if (g_vaud.initialized) return VAUD_ERR_ALREADY_INIT;
    memset(&g_vaud, 0, sizeof(g_vaud));
    if (desc) g_vaud.desc = *desc;
    else      vaud_desc_defaults(&g_vaud.desc);

    if (g_vaud.desc.sample_rate == 0u) g_vaud.desc.sample_rate = VAUD_DEFAULT_SAMPLE_RATE;
    if (g_vaud.desc.grain_samples < 64u) g_vaud.desc.grain_samples = 64u;
    if (g_vaud.desc.grain_samples > 4096u) g_vaud.desc.grain_samples = 4096u;
    g_vaud.desc.grain_samples = (g_vaud.desc.grain_samples + 63u) & ~63u;
    if (g_vaud.desc.grain_samples > 4096u) g_vaud.desc.grain_samples = 4096u;
    if (g_vaud.desc.max_voices == 0u || g_vaud.desc.max_voices > VAUD_MAX_VOICES) {
        g_vaud.desc.max_voices = VAUD_MAX_VOICES;
    }

    atomic_store_explicit(&g_vaud.master_vol_bits, vaud_f32_to_u32(1.0f), memory_order_relaxed);
    atomic_store_explicit(&g_vaud.mix_cpu_ms_bits, vaud_f32_to_u32(0.0f), memory_order_relaxed);
    atomic_store_explicit(&g_vaud.cmd_write, 0u, memory_order_relaxed);
    atomic_store_explicit(&g_vaud.cmd_read,  0u, memory_order_relaxed);
    g_vaud.next_gen       = 1u;
    g_vaud.mix_cap_frames = g_vaud.desc.grain_samples;
    g_vaud.mix_buf        = (float *)calloc((size_t)g_vaud.mix_cap_frames * 2u, sizeof(float));
    if (!g_vaud.mix_buf) return VAUD_ERR_OOM;

    g_vaud.initialized = true;
    VaudResult hr = vaud_hw_start(&g_vaud.desc);
    if (hr != VAUD_OK) {
        free(g_vaud.mix_buf);
        memset(&g_vaud, 0, sizeof(g_vaud));
        return hr;
    }
    return VAUD_OK;
}

void vaud_shutdown(void) {
    if (!g_vaud.initialized) return;
    vaud_hw_stop();
    for (uint32_t i = 0; i < VAUD_MAX_STREAMS; ++i) {
        if (atomic_load_explicit(&g_vaud.streams[i].in_use, memory_order_relaxed)) {
            free(g_vaud.streams[i].ring);
            g_vaud.streams[i].ring = NULL;
            atomic_store_explicit(&g_vaud.streams[i].in_use, false, memory_order_relaxed);
        }
    }
    free(g_vaud.mix_buf);
    memset(&g_vaud, 0, sizeof(g_vaud));
}

void vaud_set_master_volume(float volume) {
    float v = clampf(volume, 0.0f, 2.0f);
    atomic_store_explicit(&g_vaud.master_vol_bits, vaud_f32_to_u32(v), memory_order_relaxed);
}

float vaud_get_master_volume(void) {
    return vaud_u32_to_f32(atomic_load_explicit(&g_vaud.master_vol_bits, memory_order_relaxed));
}

void vaud_get_stats(VaudStats *out_stats) {
    if (!out_stats) return;
    vaud_lock();
    *out_stats = g_vaud.stats;
    vaud_unlock();
    out_stats->mix_cpu_ms = vaud_u32_to_f32(
        atomic_load_explicit(&g_vaud.mix_cpu_ms_bits, memory_order_relaxed));
}

/* =========================================================================
 * Clips
 * ========================================================================= */

VaudClip *vaud_clip_create_pcm(const int16_t *samples, uint32_t frame_count,
                               uint32_t sample_rate, VaudSampleFormat fmt) {
    if (!samples || frame_count == 0u || sample_rate == 0u) return NULL;
    uint32_t ch = (fmt == VAUD_FMT_S16_STEREO) ? 2u : 1u;
    size_t bytes = 0u;
    if (vaud_mul_overflow((size_t)frame_count, (size_t)ch * sizeof(int16_t), &bytes)) return NULL;
    VaudClip *c = (VaudClip *)calloc(1, sizeof(VaudClip));
    if (!c) return NULL;
    c->samples = (int16_t *)malloc(bytes);
    if (!c->samples) { free(c); return NULL; }
    memcpy(c->samples, samples, bytes);
    c->frame_count = frame_count;
    c->sample_rate = sample_rate;
    c->channels    = ch;
    return c;
}

VaudClip *vaud_clip_create_wav_mem(const void *wav_data, size_t wav_bytes) {
    int16_t *pcm = NULL;
    uint32_t frames = 0u, rate = 0u, ch = 0u;
    if (vaud_parse_wav_s16(wav_data, wav_bytes, &pcm, &frames, &rate, &ch) != VAUD_OK) return NULL;
    VaudClip *c = (VaudClip *)calloc(1, sizeof(VaudClip));
    if (!c) { free(pcm); return NULL; }
    c->samples     = pcm;
    c->frame_count = frames;
    c->sample_rate = rate;
    c->channels    = ch;
    return c;
}

VaudClip *vaud_clip_create_gc_adpcm(const uint8_t *adpcm_data, size_t adpcm_bytes,
                                    uint32_t num_samples, uint32_t sample_rate,
                                    const int16_t coef[16]) {
    if (!adpcm_data || adpcm_bytes < 8u || num_samples == 0u || sample_rate == 0u || !coef) return NULL;
    size_t max_frames_sz = adpcm_bytes / 8u;
    if (max_frames_sz > (size_t)(UINT32_MAX / 14u)) max_frames_sz = (size_t)(UINT32_MAX / 14u);
    uint32_t max_frames  = (uint32_t)max_frames_sz;
    uint32_t max_samples = max_frames * 14u;
    uint32_t out_n = (num_samples < max_samples) ? num_samples : max_samples;
    size_t pcm_bytes = 0u;
    if (out_n == 0u || vaud_mul_overflow((size_t)out_n, sizeof(int16_t), &pcm_bytes)) return NULL;

    int16_t *pcm = (int16_t *)malloc(pcm_bytes);
    if (!pcm) return NULL;

    VaudGcAdpcmState st;
    memset(&st, 0, sizeof(st));
    memcpy(st.coef, coef, sizeof(st.coef));

    uint32_t written = 0u;
    for (uint32_t f = 0; f < max_frames && written < out_n; ++f) {
        int16_t tmp[14];
        vaud_decode_gc_adpcm_frame(adpcm_data + (size_t)f * 8u, &st, tmp);
        uint32_t copy = out_n - written;
        if (copy > 14u) copy = 14u;
        memcpy(pcm + written, tmp, (size_t)copy * sizeof(int16_t));
        written += copy;
    }

    VaudClip *c = (VaudClip *)calloc(1, sizeof(VaudClip));
    if (!c) { free(pcm); return NULL; }
    c->samples     = pcm;
    c->frame_count = written;
    c->sample_rate = sample_rate;
    c->channels    = 1u;
    return c;
}

VaudClip *vaud_clip_create_ps2_vag(const uint8_t *vag_data, size_t vag_bytes, uint32_t sample_rate) {
    if (!vag_data || vag_bytes < 16u || sample_rate == 0u) return NULL;
    size_t blocks_sz = vag_bytes / 16u;
    if (blocks_sz > (size_t)(UINT32_MAX / 28u) ||
        blocks_sz > SIZE_MAX / (28u * sizeof(int16_t))) {
        return NULL;
    }
    uint32_t blocks = (uint32_t)blocks_sz;
    int16_t *pcm = (int16_t *)malloc((size_t)blocks * 28u * sizeof(int16_t));
    if (!pcm) return NULL;

    VaudPs2VagState st = { 0, 0 };
    uint32_t written = 0u;
    for (uint32_t b = 0; b < blocks; ++b) {
        const uint8_t *blk = vag_data + (size_t)b * 16u;
        if (blk[1] == 0x07u) break; /* End-of-stream silent terminator: do not append */
        uint8_t flags = vaud_decode_ps2_vag_block(blk, &st, pcm + written);
        written += 28u;
        if (flags == 0x01u) break; /* One-shot final block */
    }
    if (written == 0u) {
        free(pcm);
        return NULL;
    }

    VaudClip *c = (VaudClip *)calloc(1, sizeof(VaudClip));
    if (!c) { free(pcm); return NULL; }
    c->samples     = pcm;
    c->frame_count = written;
    c->sample_rate = sample_rate;
    c->channels    = 1u;
    return c;
}

void vaud_clip_destroy(VaudClip *clip) {
    if (!clip) return;
    if (g_vaud.initialized) {
        vaud_lock();
        for (uint32_t i = 0; i < g_vaud.desc.max_voices; ++i) {
            if (g_vaud.voices[i].active && g_vaud.voices[i].clip == clip) {
                g_vaud.voices[i].active = false;
                g_vaud.voices[i].clip   = NULL;
            }
        }
        vaud_unlock();
    }
    free(clip->samples);
    free(clip);
}

uint32_t vaud_clip_frame_count(const VaudClip *clip) { return clip ? clip->frame_count : 0u; }
uint32_t vaud_clip_sample_rate(const VaudClip *clip) { return clip ? clip->sample_rate : 0u; }

/* =========================================================================
 * Voices
 * ========================================================================= */

static VaudVoiceSlot *find_voice(VaudVoice handle) {
    if (handle == VAUD_INVALID_VOICE) return NULL;
    uint32_t idx = (handle & 0xFFu) - 1u;
    if (idx >= g_vaud.desc.max_voices) return NULL;
    VaudVoiceSlot *v = &g_vaud.voices[idx];
    return (v->active && v->handle == handle) ? v : NULL;
}

VaudVoice vaud_play(const VaudClip *clip, const VaudPlayDesc *desc) {
    if (!g_vaud.initialized || !clip || clip->frame_count == 0u) return VAUD_INVALID_VOICE;
    VaudPlayDesc d;
    if (desc) d = *desc;
    else      vaud_play_desc_defaults(&d);

    vaud_lock();
    int32_t slot = -1;
    for (uint32_t i = 0; i < g_vaud.desc.max_voices; ++i) {
        if (!g_vaud.voices[i].active) { slot = (int32_t)i; break; }
    }
    if (slot < 0) {
        vaud_unlock();
        return VAUD_INVALID_VOICE;
    }

    uint32_t gen = g_vaud.next_gen++;
    if (gen == 0u) gen = g_vaud.next_gen++;
    VaudVoice handle = (gen << 8) | ((uint32_t)slot + 1u);

    VaudVoiceSlot *v = &g_vaud.voices[slot];
    memset(v, 0, sizeof(*v));
    v->clip       = clip;
    v->handle     = handle;
    v->active     = true;
    v->paused     = false;
    v->loop       = d.loop;
    v->loop_start = (d.loop_start_frame < clip->frame_count) ? d.loop_start_frame : 0u;
    v->loop_end   = (d.loop_end_frame > v->loop_start && d.loop_end_frame <= clip->frame_count)
                  ? d.loop_end_frame : clip->frame_count;
    v->cursor_q32 = 0ull;
    v->pitch      = (d.pitch > 0.01f) ? clampf(d.pitch, 0.01f, 16.0f) : 1.0f;
    v->vol_target = clampf(d.volume, 0.0f, 2.0f);
    v->vol_cur    = v->vol_target;
    v->pan        = clampf(d.pan, -1.0f, 1.0f);
    compute_pan_gains(v->pan, &v->pan_l, &v->pan_r);
    vaud_unlock();
    return handle;
}

static void vaud_apply_cmd_locked(const VaudVoiceCmd *cmd) {
    VaudVoiceSlot *v = find_voice(cmd->handle);
    if (!v) return;
    if (cmd->kind == VAUD_CMD_SET_VOLUME) {
        v->vol_target = cmd->v0;
    } else if (cmd->kind == VAUD_CMD_SET_PAN) {
        v->pan   = cmd->v0;
        v->pan_l = cmd->v1;
        v->pan_r = cmd->v2;
    } else if (cmd->kind == VAUD_CMD_SET_PITCH) {
        v->pitch = cmd->v0;
    }
}

static void vaud_drain_cmds_locked(void) {
    uint32_t r = atomic_load_explicit(&g_vaud.cmd_read,  memory_order_relaxed);
    uint32_t w = atomic_load_explicit(&g_vaud.cmd_write, memory_order_acquire);
    while (r != w) {
        vaud_apply_cmd_locked(&g_vaud.cmd_ring[r & VAUD_CMD_RING_MASK]);
        r++;
    }
    atomic_store_explicit(&g_vaud.cmd_read, r, memory_order_release);
}

static void vaud_push_voice_cmd(const VaudVoiceCmd *cmd) {
    uint32_t w = atomic_load_explicit(&g_vaud.cmd_write, memory_order_relaxed);
    uint32_t r = atomic_load_explicit(&g_vaud.cmd_read,  memory_order_acquire);
    if ((w - r) < VAUD_CMD_RING_CAP) {
        g_vaud.cmd_ring[w & VAUD_CMD_RING_MASK] = *cmd;
        atomic_store_explicit(&g_vaud.cmd_write, w + 1u, memory_order_release);
        return;
    }
    /* Rare ring-full fallback: drain and apply synchronously */
    vaud_lock();
    vaud_drain_cmds_locked();
    vaud_apply_cmd_locked(cmd);
    vaud_unlock();
}

void vaud_voice_stop(VaudVoice voice) {
    if (!g_vaud.initialized) return;
    vaud_lock();
    VaudVoiceSlot *v = find_voice(voice);
    if (v) { v->active = false; v->clip = NULL; }
    vaud_unlock();
}

void vaud_voice_stop_all(void) {
    if (!g_vaud.initialized) return;
    vaud_lock();
    for (uint32_t i = 0; i < g_vaud.desc.max_voices; ++i) {
        g_vaud.voices[i].active = false;
        g_vaud.voices[i].clip   = NULL;
    }
    vaud_unlock();
}

void vaud_voice_pause(VaudVoice voice, bool paused) {
    if (!g_vaud.initialized) return;
    vaud_lock();
    VaudVoiceSlot *v = find_voice(voice);
    if (v) v->paused = paused;
    vaud_unlock();
}

void vaud_voice_set_volume(VaudVoice voice, float volume) {
    if (!g_vaud.initialized || voice == VAUD_INVALID_VOICE) return;
    VaudVoiceCmd cmd = { voice, VAUD_CMD_SET_VOLUME, clampf(volume, 0.0f, 2.0f), 0.0f, 0.0f };
    vaud_push_voice_cmd(&cmd);
}

void vaud_voice_set_pan(VaudVoice voice, float pan) {
    if (!g_vaud.initialized || voice == VAUD_INVALID_VOICE) return;
    float p = clampf(pan, -1.0f, 1.0f);
    float pl = 0.0f, pr = 0.0f;
    compute_pan_gains(p, &pl, &pr);
    VaudVoiceCmd cmd = { voice, VAUD_CMD_SET_PAN, p, pl, pr };
    vaud_push_voice_cmd(&cmd);
}

void vaud_voice_set_pitch(VaudVoice voice, float pitch) {
    if (!g_vaud.initialized || voice == VAUD_INVALID_VOICE || !(pitch > 0.01f)) return;
    VaudVoiceCmd cmd = { voice, VAUD_CMD_SET_PITCH, clampf(pitch, 0.01f, 16.0f), 0.0f, 0.0f };
    vaud_push_voice_cmd(&cmd);
}

bool vaud_voice_is_playing(VaudVoice voice) {
    if (!g_vaud.initialized) return false;
    vaud_lock();
    VaudVoiceSlot *v = find_voice(voice);
    bool playing = (v && v->active && !v->paused);
    vaud_unlock();
    return playing;
}

/* =========================================================================
 * Lock-Free SPSC Audio Streams
 * ========================================================================= */

static uint32_t next_pow2(uint32_t v) {
    if (v < 256u) return 256u;
    if (v > 0x80000000u) return 0u;
    v--;
    v |= v >> 1; v |= v >> 2; v |= v >> 4; v |= v >> 8; v |= v >> 16;
    return v + 1u;
}

VaudStream *vaud_stream_create(uint32_t source_rate, uint32_t channels, uint32_t ring_frames) {
    if (!g_vaud.initialized || source_rate == 0u || (channels != 1u && channels != 2u)) return NULL;
    uint32_t cap = next_pow2(ring_frames);
    size_t ring_bytes = 0u;
    if (cap == 0u || vaud_mul_overflow((size_t)cap, (size_t)channels * sizeof(int16_t), &ring_bytes)) return NULL;

    vaud_lock();
    VaudStream *s = NULL;
    for (uint32_t i = 0; i < VAUD_MAX_STREAMS; ++i) {
        if (!atomic_load_explicit(&g_vaud.streams[i].in_use, memory_order_relaxed)) {
            s = &g_vaud.streams[i];
            break;
        }
    }
    if (!s) { vaud_unlock(); return NULL; }

    int16_t *buf = (int16_t *)calloc((size_t)cap * channels, sizeof(int16_t));
    if (!buf) { vaud_unlock(); return NULL; }

    memset(s, 0, sizeof(*s));
    s->ring        = buf;
    s->capacity    = cap;
    s->mask        = cap - 1u;
    s->channels    = channels;
    s->source_rate = source_rate;
    s->volume      = 1.0f;
    atomic_store_explicit(&s->write_pos, 0u, memory_order_relaxed);
    atomic_store_explicit(&s->read_pos,  0u, memory_order_relaxed);
    atomic_store_explicit(&s->in_use,    true, memory_order_release);
    vaud_unlock();
    return s;
}

void vaud_stream_destroy(VaudStream *stream) {
    if (!stream || !g_vaud.initialized) return;
    vaud_lock();
    if (atomic_load_explicit(&stream->in_use, memory_order_relaxed)) {
        atomic_store_explicit(&stream->in_use, false, memory_order_release);
        free(stream->ring);
        stream->ring = NULL;
    }
    vaud_unlock();
}

uint32_t vaud_stream_queued_frames(const VaudStream *stream) {
    if (!stream || !atomic_load_explicit(&stream->in_use, memory_order_acquire)) return 0u;
    uint32_t w = atomic_load_explicit(&stream->write_pos, memory_order_acquire);
    uint32_t r = atomic_load_explicit(&stream->read_pos,  memory_order_acquire);
    return w - r;
}

uint32_t vaud_stream_free_frames(const VaudStream *stream) {
    if (!stream || !atomic_load_explicit(&stream->in_use, memory_order_acquire)) return 0u;
    uint32_t q = vaud_stream_queued_frames(stream);
    return (q < stream->capacity) ? (stream->capacity - q) : 0u;
}

uint32_t vaud_stream_push_s16(VaudStream *stream, const int16_t *samples, uint32_t frame_count) {
    if (!stream || !atomic_load_explicit(&stream->in_use, memory_order_acquire) ||
        !samples || frame_count == 0u) return 0u;
    uint32_t w = atomic_load_explicit(&stream->write_pos, memory_order_relaxed);
    uint32_t r = atomic_load_explicit(&stream->read_pos,  memory_order_acquire);
    uint32_t avail = stream->capacity - (w - r);
    uint32_t n = (frame_count < avail) ? frame_count : avail;
    if (n == 0u) return 0u;

    uint32_t idx = w & stream->mask;
    uint32_t first = stream->capacity - idx;
    if (first > n) first = n;
    uint32_t ch = stream->channels;

    memcpy(stream->ring + (size_t)idx * ch, samples, (size_t)first * ch * sizeof(int16_t));
    if (n > first) {
        memcpy(stream->ring, samples + (size_t)first * ch, (size_t)(n - first) * ch * sizeof(int16_t));
    }
    atomic_store_explicit(&stream->write_pos, w + n, memory_order_release);
    return n;
}

void vaud_stream_clear(VaudStream *stream) {
    if (!stream || !g_vaud.initialized) return;
    vaud_lock();
    if (atomic_load_explicit(&stream->in_use, memory_order_relaxed)) {
        uint32_t w = atomic_load_explicit(&stream->write_pos, memory_order_acquire);
        atomic_store_explicit(&stream->read_pos, w, memory_order_release);
        stream->frac_phase_q32 = 0ull;
    }
    vaud_unlock();
}

void vaud_stream_set_volume(VaudStream *stream, float volume) {
    if (!stream || !g_vaud.initialized) return;
    float v = clampf(volume, 0.0f, 2.0f);
    vaud_lock();
    if (atomic_load_explicit(&stream->in_use, memory_order_relaxed)) stream->volume = v;
    vaud_unlock();
}

void vaud_stream_set_paused(VaudStream *stream, bool paused) {
    if (!stream || !g_vaud.initialized) return;
    vaud_lock();
    if (atomic_load_explicit(&stream->in_use, memory_order_relaxed)) stream->paused = paused;
    vaud_unlock();
}

/* =========================================================================
 * ARM NEON / Scalar Stereo Mixer
 * ========================================================================= */

static void mix_add_s16_1to1(float *mix_dst, const int16_t *src, uint32_t nframes,
                             uint32_t channels, float gl, float gr) {
    uint32_t i = 0u;
    if (channels == 2u) {
#ifdef __ARM_NEON
        const float g_pair[4] = { gl, gr, gl, gr };
        float32x4_t vgain = vld1q_f32(g_pair);
        for (; i + 4u <= nframes; i += 4u) {
            int16x8_t   s16 = vld1q_s16(src + (size_t)i * 2u);
            float32x4_t f0  = vcvtq_f32_s32(vmovl_s16(vget_low_s16(s16)));
            float32x4_t f1  = vcvtq_f32_s32(vmovl_s16(vget_high_s16(s16)));
            float32x4_t m0  = vld1q_f32(mix_dst + (size_t)i * 2u);
            float32x4_t m1  = vld1q_f32(mix_dst + (size_t)i * 2u + 4u);
            vst1q_f32(mix_dst + (size_t)i * 2u,      vmlaq_f32(m0, f0, vgain));
            vst1q_f32(mix_dst + (size_t)i * 2u + 4u, vmlaq_f32(m1, f1, vgain));
        }
#endif
        for (; i < nframes; ++i) {
            mix_dst[(size_t)i * 2u + 0u] += (float)src[(size_t)i * 2u + 0u] * gl;
            mix_dst[(size_t)i * 2u + 1u] += (float)src[(size_t)i * 2u + 1u] * gr;
        }
    } else {
#ifdef __ARM_NEON
        float32x4_t vgl = vdupq_n_f32(gl);
        float32x4_t vgr = vdupq_n_f32(gr);
        for (; i + 4u <= nframes; i += 4u) {
            int16x4_t     s16 = vld1_s16(src + i);
            float32x4_t   sf  = vcvtq_f32_s32(vmovl_s16(s16));
            float32x4x2_t m   = vld2q_f32(mix_dst + (size_t)i * 2u);
            m.val[0] = vmlaq_f32(m.val[0], sf, vgl);
            m.val[1] = vmlaq_f32(m.val[1], sf, vgr);
            vst2q_f32(mix_dst + (size_t)i * 2u, m);
        }
#endif
        for (; i < nframes; ++i) {
            float s = (float)src[i];
            mix_dst[(size_t)i * 2u + 0u] += s * gl;
            mix_dst[(size_t)i * 2u + 1u] += s * gr;
        }
    }
}

static void mix_add_s16_1to1_ramp(float *mix_dst, const int16_t *src, uint32_t nframes,
                                  uint32_t channels, float gl, float gr, float dgl, float dgr) {
    if (dgl == 0.0f && dgr == 0.0f) {
        mix_add_s16_1to1(mix_dst, src, nframes, channels, gl, gr);
        return;
    }
    uint32_t i = 0u;
    if (channels == 2u) {
#ifdef __ARM_NEON
        const float g0_arr[4]  = { gl, gr, gl + dgl, gr + dgr };
        const float dg2_arr[4] = { dgl * 2.0f, dgr * 2.0f, dgl * 2.0f, dgr * 2.0f };
        float32x4_t vg0  = vld1q_f32(g0_arr);
        float32x4_t vdg2 = vld1q_f32(dg2_arr);
        for (; i + 4u <= nframes; i += 4u) {
            int16x8_t   s16 = vld1q_s16(src + (size_t)i * 2u);
            float32x4_t f0  = vcvtq_f32_s32(vmovl_s16(vget_low_s16(s16)));
            float32x4_t f1  = vcvtq_f32_s32(vmovl_s16(vget_high_s16(s16)));
            float32x4_t vg1 = vaddq_f32(vg0, vdg2);
            float32x4_t m0  = vld1q_f32(mix_dst + (size_t)i * 2u);
            float32x4_t m1  = vld1q_f32(mix_dst + (size_t)i * 2u + 4u);
            vst1q_f32(mix_dst + (size_t)i * 2u,      vmlaq_f32(m0, f0, vg0));
            vst1q_f32(mix_dst + (size_t)i * 2u + 4u, vmlaq_f32(m1, f1, vg1));
            vg0 = vaddq_f32(vg1, vdg2);
        }
        gl += dgl * (float)i;
        gr += dgr * (float)i;
#endif
        for (; i < nframes; ++i) {
            mix_dst[(size_t)i * 2u + 0u] += (float)src[(size_t)i * 2u + 0u] * gl;
            mix_dst[(size_t)i * 2u + 1u] += (float)src[(size_t)i * 2u + 1u] * gr;
            gl += dgl;
            gr += dgr;
        }
    } else {
#ifdef __ARM_NEON
        const float ramp0123[4] = { 0.0f, 1.0f, 2.0f, 3.0f };
        float32x4_t vramp = vld1q_f32(ramp0123);
        float32x4_t vgl   = vmlaq_f32(vdupq_n_f32(gl), vdupq_n_f32(dgl), vramp);
        float32x4_t vgr   = vmlaq_f32(vdupq_n_f32(gr), vdupq_n_f32(dgr), vramp);
        float32x4_t vdgl4 = vdupq_n_f32(dgl * 4.0f);
        float32x4_t vdgr4 = vdupq_n_f32(dgr * 4.0f);
        for (; i + 4u <= nframes; i += 4u) {
            int16x4_t     s16 = vld1_s16(src + i);
            float32x4_t   sf  = vcvtq_f32_s32(vmovl_s16(s16));
            float32x4x2_t m   = vld2q_f32(mix_dst + (size_t)i * 2u);
            m.val[0] = vmlaq_f32(m.val[0], sf, vgl);
            m.val[1] = vmlaq_f32(m.val[1], sf, vgr);
            vst2q_f32(mix_dst + (size_t)i * 2u, m);
            vgl = vaddq_f32(vgl, vdgl4);
            vgr = vaddq_f32(vgr, vdgr4);
        }
        gl += dgl * (float)i;
        gr += dgr * (float)i;
#endif
        for (; i < nframes; ++i) {
            float s = (float)src[i];
            mix_dst[(size_t)i * 2u + 0u] += s * gl;
            mix_dst[(size_t)i * 2u + 1u] += s * gr;
            gl += dgl;
            gr += dgr;
        }
    }
}

/* Q32.32 fixed-point linear resampler for safe in-bounds spans (idx0 + 1 < limit):
 * zero FP64, hoisted channel count, 4 frames/iter NEON. */
static uint64_t mix_resample_mono_q32_safe(float *mix_dst, const int16_t *samples,
                                           uint32_t nframes, uint64_t cur_q32, uint64_t step_q32,
                                           float gl, float gr, float dgl, float dgr) {
    const float inv65536 = 1.0f / 65536.0f;
    uint32_t k = 0u;
#ifdef __ARM_NEON
    const float ramp0123[4] = { 0.0f, 1.0f, 2.0f, 3.0f };
    float32x4_t vramp     = vld1q_f32(ramp0123);
    float32x4_t vinv65536 = vdupq_n_f32(inv65536);
    float32x4_t vgl       = vmlaq_f32(vdupq_n_f32(gl), vdupq_n_f32(dgl), vramp);
    float32x4_t vgr       = vmlaq_f32(vdupq_n_f32(gr), vdupq_n_f32(dgr), vramp);
    float32x4_t vdgl4     = vdupq_n_f32(dgl * 4.0f);
    float32x4_t vdgr4     = vdupq_n_f32(dgr * 4.0f);
    for (; k + 4u <= nframes; k += 4u) {
        uint32_t i0 = (uint32_t)(cur_q32 >> 32); uint32_t f0 = (uint32_t)((cur_q32 >> 16) & 0xFFFFu); cur_q32 += step_q32;
        uint32_t i1 = (uint32_t)(cur_q32 >> 32); uint32_t f1 = (uint32_t)((cur_q32 >> 16) & 0xFFFFu); cur_q32 += step_q32;
        uint32_t i2 = (uint32_t)(cur_q32 >> 32); uint32_t f2 = (uint32_t)((cur_q32 >> 16) & 0xFFFFu); cur_q32 += step_q32;
        uint32_t i3 = (uint32_t)(cur_q32 >> 32); uint32_t f3 = (uint32_t)((cur_q32 >> 16) & 0xFFFFu); cur_q32 += step_q32;

        const int16_t  s0a[4] = { samples[i0], samples[i1], samples[i2], samples[i3] };
        const int16_t  s1a[4] = { samples[i0 + 1u], samples[i1 + 1u], samples[i2 + 1u], samples[i3 + 1u] };
        const uint32_t fa[4]  = { f0, f1, f2, f3 };

        float32x4_t vs0 = vcvtq_f32_s32(vmovl_s16(vld1_s16(s0a)));
        float32x4_t vs1 = vcvtq_f32_s32(vmovl_s16(vld1_s16(s1a)));
        float32x4_t vfr = vmulq_f32(vcvtq_f32_u32(vld1q_u32(fa)), vinv65536);
        float32x4_t vsm = vmlaq_f32(vs0, vsubq_f32(vs1, vs0), vfr);

        float32x4x2_t m = vld2q_f32(mix_dst + (size_t)k * 2u);
        m.val[0] = vmlaq_f32(m.val[0], vsm, vgl);
        m.val[1] = vmlaq_f32(m.val[1], vsm, vgr);
        vst2q_f32(mix_dst + (size_t)k * 2u, m);
        vgl = vaddq_f32(vgl, vdgl4);
        vgr = vaddq_f32(vgr, vdgr4);
    }
    gl += dgl * (float)k;
    gr += dgr * (float)k;
#endif
    for (; k < nframes; ++k) {
        uint32_t idx  = (uint32_t)(cur_q32 >> 32);
        float    frac = (float)((uint32_t)((cur_q32 >> 16) & 0xFFFFu)) * inv65536;
        float    s0   = (float)samples[idx];
        float    s1   = (float)samples[idx + 1u];
        float    sm   = s0 + (s1 - s0) * frac;
        mix_dst[(size_t)k * 2u + 0u] += sm * gl;
        mix_dst[(size_t)k * 2u + 1u] += sm * gr;
        gl += dgl;
        gr += dgr;
        cur_q32 += step_q32;
    }
    return cur_q32;
}

static uint64_t mix_resample_stereo_q32_safe(float *mix_dst, const int16_t *samples,
                                             uint32_t nframes, uint64_t cur_q32, uint64_t step_q32,
                                             float gl, float gr, float dgl, float dgr) {
    const float inv65536 = 1.0f / 65536.0f;
    uint32_t k = 0u;
#ifdef __ARM_NEON
    const float ramp0123[4] = { 0.0f, 1.0f, 2.0f, 3.0f };
    float32x4_t vramp     = vld1q_f32(ramp0123);
    float32x4_t vinv65536 = vdupq_n_f32(inv65536);
    float32x4_t vgl       = vmlaq_f32(vdupq_n_f32(gl), vdupq_n_f32(dgl), vramp);
    float32x4_t vgr       = vmlaq_f32(vdupq_n_f32(gr), vdupq_n_f32(dgr), vramp);
    float32x4_t vdgl4     = vdupq_n_f32(dgl * 4.0f);
    float32x4_t vdgr4     = vdupq_n_f32(dgr * 4.0f);
    for (; k + 4u <= nframes; k += 4u) {
        uint32_t i0 = (uint32_t)(cur_q32 >> 32); uint32_t f0 = (uint32_t)((cur_q32 >> 16) & 0xFFFFu); cur_q32 += step_q32;
        uint32_t i1 = (uint32_t)(cur_q32 >> 32); uint32_t f1 = (uint32_t)((cur_q32 >> 16) & 0xFFFFu); cur_q32 += step_q32;
        uint32_t i2 = (uint32_t)(cur_q32 >> 32); uint32_t f2 = (uint32_t)((cur_q32 >> 16) & 0xFFFFu); cur_q32 += step_q32;
        uint32_t i3 = (uint32_t)(cur_q32 >> 32); uint32_t f3 = (uint32_t)((cur_q32 >> 16) & 0xFFFFu); cur_q32 += step_q32;

        const int16_t l0a[4] = { samples[(size_t)i0 * 2u],      samples[(size_t)i1 * 2u],      samples[(size_t)i2 * 2u],      samples[(size_t)i3 * 2u] };
        const int16_t r0a[4] = { samples[(size_t)i0 * 2u + 1u], samples[(size_t)i1 * 2u + 1u], samples[(size_t)i2 * 2u + 1u], samples[(size_t)i3 * 2u + 1u] };
        const int16_t l1a[4] = { samples[(size_t)i0 * 2u + 2u], samples[(size_t)i1 * 2u + 2u], samples[(size_t)i2 * 2u + 2u], samples[(size_t)i3 * 2u + 2u] };
        const int16_t r1a[4] = { samples[(size_t)i0 * 2u + 3u], samples[(size_t)i1 * 2u + 3u], samples[(size_t)i2 * 2u + 3u], samples[(size_t)i3 * 2u + 3u] };
        const uint32_t fa[4] = { f0, f1, f2, f3 };

        float32x4_t vl0 = vcvtq_f32_s32(vmovl_s16(vld1_s16(l0a)));
        float32x4_t vr0 = vcvtq_f32_s32(vmovl_s16(vld1_s16(r0a)));
        float32x4_t vl1 = vcvtq_f32_s32(vmovl_s16(vld1_s16(l1a)));
        float32x4_t vr1 = vcvtq_f32_s32(vmovl_s16(vld1_s16(r1a)));
        float32x4_t vfr = vmulq_f32(vcvtq_f32_u32(vld1q_u32(fa)), vinv65536);

        float32x4_t vsl = vmlaq_f32(vl0, vsubq_f32(vl1, vl0), vfr);
        float32x4_t vsr = vmlaq_f32(vr0, vsubq_f32(vr1, vr0), vfr);

        float32x4x2_t m = vld2q_f32(mix_dst + (size_t)k * 2u);
        m.val[0] = vmlaq_f32(m.val[0], vsl, vgl);
        m.val[1] = vmlaq_f32(m.val[1], vsr, vgr);
        vst2q_f32(mix_dst + (size_t)k * 2u, m);
        vgl = vaddq_f32(vgl, vdgl4);
        vgr = vaddq_f32(vgr, vdgr4);
    }
    gl += dgl * (float)k;
    gr += dgr * (float)k;
#endif
    for (; k < nframes; ++k) {
        uint32_t idx  = (uint32_t)(cur_q32 >> 32);
        float    frac = (float)((uint32_t)((cur_q32 >> 16) & 0xFFFFu)) * inv65536;
        float    l0   = (float)samples[(size_t)idx * 2u + 0u];
        float    r0   = (float)samples[(size_t)idx * 2u + 1u];
        float    l1   = (float)samples[(size_t)idx * 2u + 2u];
        float    r1   = (float)samples[(size_t)idx * 2u + 3u];
        mix_dst[(size_t)k * 2u + 0u] += (l0 + (l1 - l0) * frac) * gl;
        mix_dst[(size_t)k * 2u + 1u] += (r0 + (r1 - r0) * frac) * gr;
        gl += dgl;
        gr += dgr;
        cur_q32 += step_q32;
    }
    return cur_q32;
}

static void convert_mix_to_s16(const float *mix, int16_t *out, uint32_t samples_total,
                               float master_vol, bool soft_limit, uint32_t *out_clipped) {
    uint32_t clipped = 0u;
    uint32_t i = 0u;

#ifdef __ARM_NEON
    if (!soft_limit) {
        float32x4_t vvol   = vdupq_n_f32(master_vol);
        float32x4_t vone   = vdupq_n_f32(1.0f);
        float32x4_t vneg1  = vdupq_n_f32(-1.0f);
        float32x4_t v32767 = vdupq_n_f32(32767.0f);
        uint32x4_t  vclip  = vdupq_n_u32(0u);
        for (; i + 4u <= samples_total; i += 4u) {
            float32x4_t v    = vmulq_f32(vld1q_f32(mix + i), vvol);
            uint32x4_t  over = vcgtq_f32(vabsq_f32(v), vone);
            vclip            = vsubq_u32(vclip, over);
            v                = vmaxq_f32(vminq_f32(v, vone), vneg1);
            int32x4_t   vi   = vcvtq_s32_f32(vmulq_f32(v, v32767));
            vst1_s16(out + i, vqmovn_s32(vi));
        }
        uint32x2_t c2 = vadd_u32(vget_low_u32(vclip), vget_high_u32(vclip));
        clipped += vget_lane_u32(c2, 0) + vget_lane_u32(c2, 1);
    } else {
        /* Branchless NEON smooth rational soft-limiter: 0.95 + 0.05 * ex / (0.05 + ex) */
        float32x4_t vvol   = vdupq_n_f32(master_vol);
        float32x4_t v095   = vdupq_n_f32(0.95f);
        float32x4_t v005   = vdupq_n_f32(0.05f);
        float32x4_t vzero  = vdupq_n_f32(0.0f);
        float32x4_t v32767 = vdupq_n_f32(32767.0f);
        float32x4_t vmax   = vdupq_n_f32( 32767.0f);
        float32x4_t vmin   = vdupq_n_f32(-32768.0f);
        uint32x4_t  vsign  = vdupq_n_u32(0x80000000u);
        uint32x4_t  vclip  = vdupq_n_u32(0u);
        for (; i + 4u <= samples_total; i += 4u) {
            float32x4_t v     = vmulq_f32(vld1q_f32(mix + i), vvol);
            float32x4_t ax    = vabsq_f32(v);
            uint32x4_t  over  = vcgtq_f32(ax, v095);
            float32x4_t ex    = vmaxq_f32(vsubq_f32(ax, v095), vzero);
            float32x4_t denom = vaddq_f32(v005, ex);
            float32x4_t inv   = vrecpeq_f32(denom);
            inv               = vmulq_f32(vrecpsq_f32(denom, inv), inv);
            float32x4_t sh    = vmlaq_f32(v095, v005, vmulq_f32(ex, inv));
            float32x4_t mag   = vbslq_f32(over, sh, ax);
            v                 = vreinterpretq_f32_u32(vbslq_u32(vsign, vreinterpretq_u32_f32(v),
                                                                vreinterpretq_u32_f32(mag)));
            vclip             = vsubq_u32(vclip, over);
            float32x4_t s     = vmaxq_f32(vminq_f32(vmulq_f32(v, v32767), vmax), vmin);
            vst1_s16(out + i, vqmovn_s32(vcvtq_s32_f32(s)));
        }
        uint32x2_t c2 = vadd_u32(vget_low_u32(vclip), vget_high_u32(vclip));
        clipped += vget_lane_u32(c2, 0) + vget_lane_u32(c2, 1);
    }
#endif

    for (; i < samples_total; ++i) {
        float x = mix[i] * master_vol;
        if (soft_limit) {
            if (x > 0.95f || x < -0.95f) {
                /* Smooth rational soft-clipper: avoids harsh digital crackling */
                float ax = fabsf(x);
                float excess = ax - 0.95f;
                float shaped = 0.95f + 0.05f * (excess / (0.05f + excess));
                x = (x < 0.0f) ? -shaped : shaped;
                clipped++;
            }
        } else if (x > 1.0f || x < -1.0f) {
            x = clampf(x, -1.0f, 1.0f);
            clipped++;
        }
        int32_t s = (int32_t)(x * 32767.0f);
        if (s >  32767) s =  32767;
        if (s < -32768) s = -32768;
        out[i] = (int16_t)s;
    }
    if (out_clipped) *out_clipped += clipped;
}

void vaud_mix_render_s16(int16_t *out_stereo_s16, uint32_t frame_count) {
    if (!out_stereo_s16 || frame_count == 0u) return;
    size_t mix_bytes = 0u;
    if (!g_vaud.initialized || vaud_mul_overflow((size_t)frame_count, 2u * sizeof(float), &mix_bytes)) {
        memset(out_stereo_s16, 0, (size_t)frame_count * 2u * sizeof(int16_t));
        return;
    }

    vaud_lock();
    if (!g_vaud.initialized) {
        vaud_unlock();
        memset(out_stereo_s16, 0, (size_t)frame_count * 2u * sizeof(int16_t));
        return;
    }

    /* Drain lock-free SPSC voice parameter updates from Core 0 */
    vaud_drain_cmds_locked();

    if (frame_count > g_vaud.mix_cap_frames) {
        float *nb = (float *)realloc(g_vaud.mix_buf, (size_t)frame_count * 2u * sizeof(float));
        if (!nb) {
            vaud_unlock();
            memset(out_stereo_s16, 0, (size_t)frame_count * 2u * sizeof(int16_t));
            return;
        }
        g_vaud.mix_buf        = nb;
        g_vaud.mix_cap_frames = frame_count;
    }

    float *mix = g_vaud.mix_buf;
    memset(mix, 0, (size_t)frame_count * 2u * sizeof(float));

    const double inv_out_rate = 1.0 / (double)g_vaud.desc.sample_rate;
    const float  inv_s16      = 1.0f / 32768.0f;
    const float  inv_65536    = 1.0f / 65536.0f;

    uint32_t active_v = 0u;
    uint32_t active_s = 0u;

    /* 1. Mix active voices */
    for (uint32_t vi = 0; vi < g_vaud.desc.max_voices; ++vi) {
        VaudVoiceSlot *v = &g_vaud.voices[vi];
        if (!v->active || v->paused || !v->clip) continue;
        active_v++;

        const VaudClip *c = v->clip;
        const uint32_t ch = c->channels;
        float pan_l = v->pan_l;
        float pan_r = v->pan_r;
        float vol   = v->vol_cur;
        float dv    = (v->vol_target - vol) / (float)frame_count;

        /* 1:1 rate NEON/scalar fast path when integer-aligned (supports linear volume ramping!) */
        if (c->sample_rate == g_vaud.desc.sample_rate &&
            v->pitch == 1.0f &&
            (v->cursor_q32 & 0xFFFFFFFFull) == 0ull) {
            uint32_t idx   = (uint32_t)(v->cursor_q32 >> 32);
            float    dgl   = dv * pan_l * inv_s16;
            float    dgr   = dv * pan_r * inv_s16;
            uint32_t rem   = frame_count;
            uint32_t dst_f = 0u;
            while (rem > 0u) {
                if (idx >= v->loop_end) {
                    if (v->loop && v->loop_end > v->loop_start) {
                        uint32_t span = v->loop_end - v->loop_start;
                        idx = v->loop_start + ((idx - v->loop_start) % span);
                    } else {
                        v->active = false;
                        break;
                    }
                }
                uint32_t chunk = v->loop_end - idx;
                if (chunk > rem) chunk = rem;
                float gl = vol * pan_l * inv_s16;
                float gr = vol * pan_r * inv_s16;
                mix_add_s16_1to1_ramp(mix + (size_t)dst_f * 2u,
                                      c->samples + (size_t)idx * ch,
                                      chunk, ch, gl, gr, dgl, dgr);
                vol   += dv * (float)chunk;
                idx   += chunk;
                dst_f += chunk;
                rem   -= chunk;
            }
            v->cursor_q32 = (uint64_t)idx << 32;
            v->vol_cur    = v->vol_target;
            continue;
        }

        /* Q32.32 fixed-point resampler with hoisted channel + safe loop-boundary span */
        uint64_t step_q32 = (uint64_t)(((double)c->sample_rate * (double)v->pitch) * inv_out_rate * 4294967296.0 + 0.5);
        if (step_q32 == 0ull) step_q32 = 1ull;

        uint64_t cur        = v->cursor_q32;
        uint64_t lend_q32   = (uint64_t)v->loop_end << 32;
        uint64_t lspan_q32  = (v->loop_end > v->loop_start) ? ((uint64_t)(v->loop_end - v->loop_start) << 32) : 0ull;
        uint64_t safe_limit = (v->loop_end >= 2u) ? (((uint64_t)(v->loop_end - 1u) << 32) - 1ull) : 0ull;
        float    dgl        = dv * pan_l * inv_s16;
        float    dgr        = dv * pan_r * inv_s16;

        uint32_t f = 0u;
        while (f < frame_count) {
            if (cur >= lend_q32) {
                if (v->loop && lspan_q32 > 0ull) {
                    cur -= lspan_q32 * (((cur - lend_q32) / lspan_q32) + 1ull);
                } else {
                    v->active = false;
                    break;
                }
            }

            /* Fast interior span where idx0 + 1 < loop_end: 0 boundary checks, 4-wide NEON */
            if (v->loop_end >= 2u && cur <= safe_limit) {
                uint64_t max_safe = ((safe_limit - cur) / step_q32) + 1ull;
                uint32_t rem      = frame_count - f;
                uint32_t safe     = (max_safe < (uint64_t)rem) ? (uint32_t)max_safe : rem;
                float gl = vol * pan_l * inv_s16;
                float gr = vol * pan_r * inv_s16;
                if (ch == 1u) {
                    cur = mix_resample_mono_q32_safe(mix + (size_t)f * 2u, c->samples,
                                                     safe, cur, step_q32, gl, gr, dgl, dgr);
                } else {
                    cur = mix_resample_stereo_q32_safe(mix + (size_t)f * 2u, c->samples,
                                                       safe, cur, step_q32, gl, gr, dgl, dgr);
                }
                vol += dv * (float)safe;
                f   += safe;
                continue;
            }

            /* Boundary frame (idx0 == loop_end - 1) */
            uint32_t idx0 = (uint32_t)(cur >> 32);
            uint32_t idx1 = idx0 + 1u;
            if (idx1 >= v->loop_end) {
                idx1 = v->loop ? v->loop_start : (v->loop_end - 1u);
            }
            float frac = (float)((uint32_t)((cur >> 16) & 0xFFFFu)) * inv_65536;
            float gl   = vol * pan_l * inv_s16;
            float gr   = vol * pan_r * inv_s16;
            if (ch == 1u) {
                float s0 = (float)c->samples[idx0];
                float s1 = (float)c->samples[idx1];
                float sm = s0 + (s1 - s0) * frac;
                mix[(size_t)f * 2u + 0u] += sm * gl;
                mix[(size_t)f * 2u + 1u] += sm * gr;
            } else {
                float l0 = (float)c->samples[(size_t)idx0 * 2u + 0u];
                float r0 = (float)c->samples[(size_t)idx0 * 2u + 1u];
                float l1 = (float)c->samples[(size_t)idx1 * 2u + 0u];
                float r1 = (float)c->samples[(size_t)idx1 * 2u + 1u];
                mix[(size_t)f * 2u + 0u] += (l0 + (l1 - l0) * frac) * gl;
                mix[(size_t)f * 2u + 1u] += (r0 + (r1 - r0) * frac) * gr;
            }
            vol += dv;
            cur += step_q32;
            f++;
        }
        v->cursor_q32 = cur;
        v->vol_cur    = v->vol_target;
    }

    /* 2. Mix active lock-free streams */
    for (uint32_t si = 0; si < VAUD_MAX_STREAMS; ++si) {
        VaudStream *s = &g_vaud.streams[si];
        if (!atomic_load_explicit(&s->in_use, memory_order_relaxed) || s->paused) continue;
        active_s++;

        uint32_t w = atomic_load_explicit(&s->write_pos, memory_order_acquire);
        uint32_t r = atomic_load_explicit(&s->read_pos,  memory_order_relaxed);
        const uint32_t ch = s->channels;
        float gain = s->volume * inv_s16;
        bool underrun = false;

        if (s->source_rate == g_vaud.desc.sample_rate && s->frac_phase_q32 == 0ull) {
            /* 1:1 rate NEON/scalar fast path */
            uint32_t avail  = w - r;
            uint32_t to_mix = frame_count;
            if (to_mix > avail) {
                to_mix   = avail;
                underrun = true;
            }
            uint32_t dst_f = 0u;
            while (dst_f < to_mix) {
                uint32_t i0     = r & s->mask;
                uint32_t contig = s->capacity - i0;
                uint32_t chunk  = to_mix - dst_f;
                if (chunk > contig) chunk = contig;
                mix_add_s16_1to1(mix + (size_t)dst_f * 2u,
                                 s->ring + (size_t)i0 * ch,
                                 chunk, ch, gain, gain);
                r     += chunk;
                dst_f += chunk;
            }
        } else {
            uint64_t step_q32 = (uint64_t)(((double)s->source_rate * inv_out_rate) * 4294967296.0 + 0.5);
            if (step_q32 == 0ull) step_q32 = 1ull;
            uint64_t phase = s->frac_phase_q32;
            uint32_t f = 0u;

            while (f < frame_count) {
                uint32_t avail = w - r;
                if (avail == 0u) {
                    underrun = true;
                    break;
                }

                uint32_t i0          = r & s->mask;
                uint32_t contig_ring = s->capacity - i0;
                uint32_t safe_src    = (avail < contig_ring) ? avail : contig_ring;
                /* Safe contiguous non-wrapping span where idx + 1 < safe_src */
                if (safe_src >= 2u) {
                    uint64_t limit_q32 = (((uint64_t)(safe_src - 1u)) << 32) - 1ull;
                    if (phase <= limit_q32) {
                        uint64_t max_safe = ((limit_q32 - phase) / step_q32) + 1ull;
                        uint32_t rem      = frame_count - f;
                        uint32_t safe     = (max_safe < (uint64_t)rem) ? (uint32_t)max_safe : rem;
                        uint64_t end_p;
                        if (ch == 1u) {
                            end_p = mix_resample_mono_q32_safe(mix + (size_t)f * 2u, s->ring + i0,
                                                               safe, phase, step_q32, gain, gain, 0.0f, 0.0f);
                        } else {
                            end_p = mix_resample_stereo_q32_safe(mix + (size_t)f * 2u, s->ring + (size_t)i0 * 2u,
                                                                 safe, phase, step_q32, gain, gain, 0.0f, 0.0f);
                        }
                        if (end_p >= ((uint64_t)avail << 32)) {
                            r += avail;
                            phase = 0ull;
                        } else {
                            r += (uint32_t)(end_p >> 32);
                            phase = end_p & 0xFFFFFFFFull;
                        }
                        f += safe;
                        continue;
                    }
                }

                /* Wrap/boundary frame */
                uint32_t i1   = (avail > 1u) ? ((r + 1u) & s->mask) : i0;
                float    frac = (float)((uint32_t)((phase >> 16) & 0xFFFFu)) * inv_65536;
                if (ch == 1u) {
                    float a  = (float)s->ring[i0];
                    float b  = (float)s->ring[i1];
                    float sm = (a + (b - a) * frac) * gain;
                    mix[(size_t)f * 2u + 0u] += sm;
                    mix[(size_t)f * 2u + 1u] += sm;
                } else {
                    float l0 = (float)s->ring[(size_t)i0 * 2u + 0u];
                    float r0 = (float)s->ring[(size_t)i0 * 2u + 1u];
                    float l1 = (float)s->ring[(size_t)i1 * 2u + 0u];
                    float r1 = (float)s->ring[(size_t)i1 * 2u + 1u];
                    mix[(size_t)f * 2u + 0u] += (l0 + (l1 - l0) * frac) * gain;
                    mix[(size_t)f * 2u + 1u] += (r0 + (r1 - r0) * frac) * gain;
                }

                phase += step_q32;
                if (phase >= ((uint64_t)avail << 32)) {
                    r += avail;
                    phase = 0ull;
                } else {
                    uint32_t adv = (uint32_t)(phase >> 32);
                    if (adv > 0u) {
                        r += adv;
                        phase &= 0xFFFFFFFFull;
                    }
                }
                f++;
            }
            s->frac_phase_q32 = phase;
        }
        atomic_store_explicit(&s->read_pos, r, memory_order_release);
        if (underrun) g_vaud.stats.underruns++;
    }

    float master_vol = vaud_u32_to_f32(
        atomic_load_explicit(&g_vaud.master_vol_bits, memory_order_relaxed));
    convert_mix_to_s16(mix, out_stereo_s16, frame_count * 2u,
                       master_vol, g_vaud.desc.soft_limiter,
                       &g_vaud.stats.clipped_samples);

    g_vaud.stats.active_voices  = active_v;
    g_vaud.stats.active_streams = active_s;
    g_vaud.stats.frames_mixed  += frame_count;
    vaud_unlock();
}
