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
    vaud_shutdown();
}

int main(void) {
    test_gc_adpcm_and_ps2_vag();
    test_wav_parser();
    test_mixer_voices_pan_and_stream();
    printf("[PASS] test_vitaaudio (GC DSP-ADPCM, PS2 VAG, WAV, equal-power pan, 32->48kHz SPSC stream)\n");
    return 0;
}
