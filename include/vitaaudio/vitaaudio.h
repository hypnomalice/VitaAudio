/* SPDX-License-Identifier: MIT */
#ifndef VITAAUDIO_H
#define VITAAUDIO_H

#include "vitaaudio_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/* =========================================================================
 * Lifecycle & Master Control
 * ========================================================================= */

void       vaud_desc_defaults(VaudDesc *desc);
void       vaud_play_desc_defaults(VaudPlayDesc *desc);
VaudResult vaud_init(const VaudDesc *desc);
void       vaud_shutdown(void);
void       vaud_set_master_volume(float volume);
float      vaud_get_master_volume(void);
void       vaud_get_stats(VaudStats *out_stats);

/* =========================================================================
 * Audio Clips (PCM, WAV, GameCube DSP-ADPCM, PS1/PS2 Sony VAG)
 * ========================================================================= */

VaudClip *vaud_clip_create_pcm(const int16_t *samples, uint32_t frame_count,
                               uint32_t sample_rate, VaudSampleFormat fmt);
VaudClip *vaud_clip_create_wav_mem(const void *wav_data, size_t wav_bytes);
VaudClip *vaud_clip_create_gc_adpcm(const uint8_t *adpcm_data, size_t adpcm_bytes,
                                    uint32_t num_samples, uint32_t sample_rate,
                                    const int16_t coef[16]);
VaudClip *vaud_clip_create_ps2_vag(const uint8_t *vag_data, size_t vag_bytes,
                                   uint32_t sample_rate);
void      vaud_clip_destroy(VaudClip *clip);
uint32_t  vaud_clip_frame_count(const VaudClip *clip);
uint32_t  vaud_clip_sample_rate(const VaudClip *clip);

/* =========================================================================
 * Voice Playback & Real-Time Modulation
 * ========================================================================= */

VaudVoice vaud_play(const VaudClip *clip, const VaudPlayDesc *desc);
void      vaud_voice_stop(VaudVoice voice);
void      vaud_voice_stop_all(void);
void      vaud_voice_pause(VaudVoice voice, bool paused);
void      vaud_voice_set_volume(VaudVoice voice, float volume);
void      vaud_voice_set_pan(VaudVoice voice, float pan);
void      vaud_voice_set_pitch(VaudVoice voice, float pitch);
bool      vaud_voice_is_playing(VaudVoice voice);

/* =========================================================================
 * Lock-Free Streaming Ring Buffers (Emulators, Decomps & Music Streams)
 * ========================================================================= */

/**
 * Create a lock-free SPSC stereo S16 audio stream (automatically resampled from
 * `source_rate` to Vita's 48 kHz output rate). `ring_frames` is rounded up to power-of-two.
 */
VaudStream *vaud_stream_create(uint32_t source_rate, uint32_t channels, uint32_t ring_frames);
void        vaud_stream_destroy(VaudStream *stream);
uint32_t    vaud_stream_push_s16(VaudStream *stream, const int16_t *samples, uint32_t frame_count);
uint32_t    vaud_stream_queued_frames(const VaudStream *stream);
uint32_t    vaud_stream_free_frames(const VaudStream *stream);
void        vaud_stream_clear(VaudStream *stream);
void        vaud_stream_set_volume(VaudStream *stream, float volume);
void        vaud_stream_set_paused(VaudStream *stream, bool paused);

/* =========================================================================
 * Pure Codec & Offline Mixer Entry Points (Also Host-Testable)
 * ========================================================================= */

/** Decode a single 8-byte GameCube/Wii DSP-ADPCM frame into 14 signed 16-bit PCM samples. */
void vaud_decode_gc_adpcm_frame(const uint8_t frame[8], VaudGcAdpcmState *state, int16_t out14[14]);

/** Decode a single 16-byte PS1/PS2 Sony VAG ADPCM block into 28 signed 16-bit PCM samples.
 *  Returns the VAG flags byte (bit 0 = loop end, bit 1 = loop repeat, bit 2 = loop start). */
uint8_t vaud_decode_ps2_vag_block(const uint8_t block[16], VaudPs2VagState *state, int16_t out28[28]);

/** Parse an in-memory PCM WAV buffer (8-bit or 16-bit, mono or stereo) into interleaved S16. */
VaudResult vaud_parse_wav_s16(const void *wav_data, size_t wav_bytes,
                              int16_t **out_pcm, uint32_t *out_frames,
                              uint32_t *out_rate, uint32_t *out_channels);

/** Render `frame_count` stereo S16 output frames from all active voices & streams (NEON-accelerated). */
void vaud_mix_render_s16(int16_t *out_stereo_s16, uint32_t frame_count);

#ifdef __cplusplus
}
#endif

#endif /* VITAAUDIO_H */
