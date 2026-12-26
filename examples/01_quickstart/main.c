/* SPDX-License-Identifier: MIT */
/* VitaAudio Quickstart: Core-2 NEON mixer + synthesized 440 Hz tone */
#include <math.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include <stdlib.h>
#include <vitaaudio/vitaaudio.h>

int main(void) {
    VaudDesc desc;
    vaud_desc_defaults(&desc);
    if (vaud_init(&desc) != VAUD_OK) sceKernelExitProcess(1);

    const uint32_t frames = 24000u; /* 0.5 s @ 48 kHz */
    int16_t *pcm = (int16_t *)malloc(frames * 2u * sizeof(int16_t));
    if (pcm) {
        for (uint32_t i = 0; i < frames; ++i) {
            int16_t s = (int16_t)(sinf(2.0f * 3.14159265f * 440.0f * ((float)i / 48000.0f)) * 8000.0f);
            pcm[i * 2u + 0u] = s;
            pcm[i * 2u + 1u] = s;
        }
        VaudClip *clip = vaud_clip_create_pcm(pcm, frames, 48000u, VAUD_FMT_S16_STEREO);
        free(pcm);
        if (clip) {
            VaudPlayDesc pd;
            vaud_play_desc_defaults(&pd);
            pd.volume = 0.4f;
            vaud_play(clip, &pd);
            sceKernelDelayThread(600000);
            vaud_voice_stop_all();
            vaud_clip_destroy(clip);
        }
    }

    vaud_shutdown();
    sceKernelExitProcess(0);
    return 0;
}
