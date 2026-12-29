/* SPDX-License-Identifier: MIT */
#include <vitaaudio/vitaaudio.h>
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void test_gc_adpcm_and_ps2_vag(void) {
    /* GameCube DSP-ADPCM: predictor 0 (coef 0,0), scale=2 (1<<1), nibbles +1, -1, +2, -2 ... */
    VaudGcAdpcmState gc = { 0 };
    uint8_t frame[8] = { 0x01, 0x1F, 0x2E, 0x00, 0x00, 0x00, 0x00, 0x00 };
    int16_t out14[14];
    vaud_decode_gc_adpcm_frame(frame, &gc, out14);
    assert(out14[0] ==  2);
    assert(out14[1] == -2);
    assert(out14[2] ==  4);
    assert(out14[3] == -4);

    /* PS2 Sony VAG: predict=0, shift=8, flags=0x02 (loop), byte 0x21 -> nib0=+1<<4=16, nib1=+2<<4=32 */
    VaudPs2VagState vag = { 0, 0 };
    uint8_t blk[16];
    memset(blk, 0, sizeof(blk));
    blk[0] = 0x08u; /* predict=0, shift=8 */
    blk[1] = 0x02u; /* flags */
    blk[2] = 0x21u;
    int16_t out28[28];
    uint8_t fl = vaud_decode_ps2_vag_block(blk, &vag, out28);
    assert(fl == 0x02u);
    assert(out28[0] == 16 && out28[1] == 32);

    /* PS2 VAG clip: 1 active block + 0x07 silent terminator -> 28 frames (not 56) */
    uint8_t vag_eos[32];
    memset(vag_eos, 0, sizeof(vag_eos));
    vag_eos[0] = 0x08u; vag_eos[1] = 0x00u; vag_eos[2] = 0x21u;
    vag_eos[17] = 0x07u;
    VaudClip *vc = vaud_clip_create_ps2_vag(vag_eos, sizeof(vag_eos), 44100u);
    assert(vc != NULL && vaud_clip_frame_count(vc) == 28u);
    vaud_clip_destroy(vc);

    /* PS2 VAG clip: 0x01 one-shot final block -> decodes that block and stops */
    uint8_t vag_one[32];
    memset(vag_one, 0, sizeof(vag_one));
    vag_one[0] = 0x08u; vag_one[1] = 0x01u; vag_one[2] = 0x21u;
    vag_one[16] = 0x08u; vag_one[17] = 0x00u; vag_one[18] = 0x33u;
    VaudClip *vc1 = vaud_clip_create_ps2_vag(vag_one, sizeof(vag_one), 44100u);
    assert(vc1 != NULL && vaud_clip_frame_count(vc1) == 28u);
    vaud_clip_destroy(vc1);
}

static void test_wav_parser(void) {
    /* Minimal 4-frame 16-bit mono WAV @ 24000 Hz */
    uint8_t wav[44 + 8] = {
        'R','I','F','F', 44,0,0,0, 'W','A','V','E',
        'f','m','t',' ', 16,0,0,0,
        1,0, 1,0, 0xC0,0x5D,0,0, 0x80,0xBB,0,0, 2,0, 16,0,
        'd','a','t','a', 8,0,0,0,
        0x00,0x10, 0x00,0x20, 0x00,0xF0, 0x00,0xE0
    };
    int16_t *pcm = NULL;
    uint32_t frames = 0, rate = 0, ch = 0;
    assert(vaud_parse_wav_s16(wav, sizeof(wav), &pcm, &frames, &rate, &ch) == VAUD_OK);
    assert(frames == 4u && rate == 24000u && ch == 1u);
    assert(pcm[0] == 0x1000 && pcm[1] == 0x2000 && pcm[2] == (int16_t)0xF000);
    free(pcm);

    /* 8-bit unsigned WAV with negative shifted values & crafted huge trailing chunk size */
    uint8_t wav8[44 + 4 + 8] = {
        'R','I','F','F', 48,0,0,0, 'W','A','V','E',
        'f','m','t',' ', 16,0,0,0,
        1,0, 1,0, 0x80,0xBB,0,0, 0x80,0xBB,0,0, 1,0, 8,0,
        'd','a','t','a', 4,0,0,0,
        0, 128, 255, 64,
        'J','U','N','K', 0xFF,0xFF,0xFF,0xFF
    };
    assert(vaud_parse_wav_s16(wav8, sizeof(wav8), &pcm, &frames, &rate, &ch) == VAUD_OK);
    assert(frames == 4u && rate == 48000u && ch == 1u);
    assert(pcm[0] == -32768 && pcm[1] == 0 && pcm[2] == 127 * 256 && pcm[3] == -64 * 256);
    free(pcm);
}

static void test_mixer_voices_pan_and_stream(void) {
    VaudDesc d;
    vaud_desc_defaults(&d);
    d.sample_rate   = 48000u;
    d.grain_samples = 256u;
    d.soft_limiter  = true;
    assert(vaud_init(&d) == VAUD_OK);

    /* Constant +16384 mono clip @ 48 kHz panned hard right (+1.0) */
    int16_t mono[256];
    for (int i = 0; i < 256; ++i) mono[i] = 16384;
    VaudClip *clip = vaud_clip_create_pcm(mono, 256u, 48000u, VAUD_FMT_S16_MONO);
    assert(clip != NULL);

    VaudPlayDesc pd;
    vaud_play_desc_defaults(&pd);
    pd.pan = 1.0f; /* Hard right -> L=0, R~16384 */
    VaudVoice v = vaud_play(clip, &pd);
    assert(v != VAUD_INVALID_VOICE && vaud_voice_is_playing(v));

    int16_t out[256 * 2];
    vaud_mix_render_s16(out, 256u);
    assert(abs(out[0]) < 16);
    assert(out[1] > 15000 && out[1] < 17000);

    vaud_voice_stop(v);
    vaud_clip_destroy(clip);

    /* Lock-free SPSC stream @ 32 kHz (GameCube native rate) resampled to 48 kHz */
    VaudStream *st = vaud_stream_create(32000u, 2u, 512u);
    assert(st != NULL);
    int16_t src32[300 * 2];
    for (int i = 0; i < 300; ++i) {
        src32[i * 2 + 0] =  8192;
        src32[i * 2 + 1] = -8192;
    }
    assert(vaud_stream_push_s16(st, src32, 300u) == 300u);
    assert(vaud_stream_queued_frames(st) == 300u);

    vaud_mix_render_s16(out, 256u);
    assert(out[20] > 7000 && out[21] < -7000);
    /* 256 frames @ 48 kHz consumes ~170 frames @ 32 kHz -> ~130 remaining */
    uint32_t rem = vaud_stream_queued_frames(st);
    assert(rem >= 120u && rem <= 140u);

    vaud_stream_destroy(st);

    /* 1:1 48kHz stereo stream fast path & high-rate underrun resampler phase clamp */
    VaudStream *st48 = vaud_stream_create(48000u, 2u, 256u);
    assert(st48 != NULL);
    int16_t s48[64 * 2];
    for (int i = 0; i < 64; ++i) { s48[i * 2] = 4096; s48[i * 2 + 1] = -4096; }
    assert(vaud_stream_push_s16(st48, s48, 64u) == 64u);
    vaud_mix_render_s16(out, 64u);
    assert(abs(out[0] - 4096) <= 2 && abs(out[1] + 4096) <= 2);
    vaud_stream_clear(st48);
    assert(vaud_stream_queued_frames(st48) == 0u);
    vaud_stream_destroy(st48);

    /* High source rate (192 kHz, step=4.0) underrun -> next push must not extrapolate */
    VaudStream *st_hi = vaud_stream_create(192000u, 1u, 256u);
    assert(st_hi != NULL);
    int16_t hi_in[3] = { 1000, 1000, 1000 };
    assert(vaud_stream_push_s16(st_hi, hi_in, 3u) == 3u);
    vaud_mix_render_s16(out, 8u);
    int16_t hi_in2[8] = { 1000, 2000, 1000, 2000, 1000, 2000, 1000, 2000 };
    assert(vaud_stream_push_s16(st_hi, hi_in2, 8u) == 8u);
    vaud_mix_render_s16(out, 2u);
    assert(out[0] >= 900 && out[0] <= 2100);
    vaud_stream_destroy(st_hi);

    /* Q32.32 fixed-point voice resampler + lock-free SPSC volume/pan/pitch ramp + looping */
    {
        int16_t ramp_st[64 * 2];
        for (int i = 0; i < 64; ++i) {
            ramp_st[i * 2 + 0] = (int16_t)(i * 256);
            ramp_st[i * 2 + 1] = (int16_t)(-i * 256);
        }
        VaudClip *c_st = vaud_clip_create_pcm(ramp_st, 64u, 24000u, VAUD_FMT_S16_STEREO);
        assert(c_st != NULL);
        VaudPlayDesc pd2;
        vaud_play_desc_defaults(&pd2);
        pd2.loop   = true;
        pd2.volume = 0.25f;
        pd2.pan    = 0.0f;
        pd2.pitch  = 1.0f;
        VaudVoice v2 = vaud_play(c_st, &pd2);
        assert(v2 != VAUD_INVALID_VOICE);

        /* Push lock-free SPSC voice updates before mix pass */
        vaud_voice_set_volume(v2, 1.0f);
        vaud_voice_set_pan(v2, -1.0f); /* hard left */
        vaud_voice_set_pitch(v2, 1.5f);

        int16_t out2[128 * 2];
        vaud_mix_render_s16(out2, 128u);
        /* Hard left => right channel ~ 0, left channel non-zero & ramping */
        assert(abs(out2[64 * 2 + 1]) < 16);
        assert(out2[64 * 2 + 0] > 1000);
        vaud_voice_stop(v2);
        vaud_clip_destroy(c_st);

        /* 1:1 rate with linear volume ramp (48 kHz mono) */
        int16_t const48[64];
        for (int i = 0; i < 64; ++i) const48[i] = 16384;
        VaudClip *c48 = vaud_clip_create_pcm(const48, 64u, 48000u, VAUD_FMT_S16_MONO);
        assert(c48 != NULL);
        vaud_play_desc_defaults(&pd2);
        pd2.volume = 0.0f;
        pd2.pan    = 0.0f;
        VaudVoice v3 = vaud_play(c48, &pd2);
        vaud_voice_set_volume(v3, 1.0f);
        vaud_mix_render_s16(out2, 64u);
        /* Frame 0 near 0, frame 63 near 16384 * 0.7071 (~11585) */
        assert(abs(out2[0]) < 100);
        assert(out2[63 * 2] > 9000 && out2[63 * 2] < 13000);
        vaud_voice_stop(v3);
        vaud_clip_destroy(c48);
    }

    vaud_shutdown();
}

int main(void) {
    test_gc_adpcm_and_ps2_vag();
    test_wav_parser();
    test_mixer_voices_pan_and_stream();
    printf("[PASS] test_vitaaudio (GC DSP-ADPCM, PS2 VAG, WAV, equal-power pan, 32->48kHz SPSC stream)\n");
    return 0;
}
