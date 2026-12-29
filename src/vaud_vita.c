/* SPDX-License-Identifier: MIT */
#include <vitaaudio/vitaaudio.h>

#ifndef VITAAUDIO_HOST_ONLY
#include <psp2/audioout.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include <stdlib.h>
#include <string.h>

static SceKernelLwMutexWork g_mutex;
static bool          g_mutex_ok = false;
static SceUID        g_thread  = -1;
static int           g_port    = -1;
static uint32_t      g_grain   = VAUD_DEFAULT_GRAIN;
static bool          g_run     = false;
static int16_t      *g_bufs[2] = { NULL, NULL };

void vaud_hw_stop(void);
void vaud_report_mix_cpu_ms(float ms);

void vaud_lock(void) {
    if (g_mutex_ok) sceKernelLockLwMutex(&g_mutex, 1, NULL);
}

void vaud_unlock(void) {
    if (g_mutex_ok) sceKernelUnlockLwMutex(&g_mutex, 1);
}

static int audio_worker_thread(SceSize args, void *argp) {
    (void)args; (void)argp;
    uint32_t idx = 0u;
    uint32_t grain_cnt = 0u;
    while (__atomic_load_n(&g_run, __ATOMIC_ACQUIRE)) {
        int16_t *buf = g_bufs[idx];
        if ((grain_cnt & 7u) == 0u) {
            uint64_t t0 = sceKernelGetProcessTimeWide();
            vaud_mix_render_s16(buf, g_grain);
            uint64_t t1 = sceKernelGetProcessTimeWide();
            vaud_report_mix_cpu_ms((float)(t1 - t0) * 0.001f);
        } else {
            vaud_mix_render_s16(buf, g_grain);
        }
        sceAudioOutOutput(g_port, buf);
        idx ^= 1u;
        grain_cnt++;
    }
    return 0;
}

VaudResult vaud_hw_start(const VaudDesc *desc) {
    if (!desc) return VAUD_ERR_INVALID_ARG;
    g_grain = desc->grain_samples;
    uint32_t rate = desc->sample_rate;
    int ptype = (desc->port_type == VAUD_PORT_BGM)
              ? SCE_AUDIO_OUT_PORT_TYPE_BGM
              : SCE_AUDIO_OUT_PORT_TYPE_MAIN;

    if (sceKernelCreateLwMutex(&g_mutex, "VitaAudioMtx", 0, 0, NULL) < 0) return VAUD_ERR_SYS;
    g_mutex_ok = true;

    g_port = sceAudioOutOpenPort(ptype, (int)g_grain, (int)rate, SCE_AUDIO_OUT_MODE_STEREO);
    if (g_port < 0) {
        sceKernelDeleteLwMutex(&g_mutex);
        g_mutex_ok = false;
        return VAUD_ERR_SYS;
    }
    int vols[2] = { SCE_AUDIO_VOLUME_0DB, SCE_AUDIO_VOLUME_0DB };
    sceAudioOutSetVolume(g_port, SCE_AUDIO_VOLUME_FLAG_L_CH | SCE_AUDIO_VOLUME_FLAG_R_CH, vols);

    size_t buf_bytes = (size_t)g_grain * 2u * sizeof(int16_t);
    g_bufs[0] = (int16_t *)calloc(1, buf_bytes);
    g_bufs[1] = (int16_t *)calloc(1, buf_bytes);
    if (!g_bufs[0] || !g_bufs[1]) {
        vaud_hw_stop();
        return VAUD_ERR_OOM;
    }

    __atomic_store_n(&g_run, true, __ATOMIC_RELEASE);
    int prio = desc->thread_priority ? desc->thread_priority : 0x40;
    int cpu  = desc->thread_cpu_mask ? (int)desc->thread_cpu_mask : 0x40000;
    g_thread = sceKernelCreateThread("VitaAudioMix", audio_worker_thread, prio, 0x10000, 0, cpu, NULL);
    if (g_thread < 0) {
        __atomic_store_n(&g_run, false, __ATOMIC_RELEASE);
        vaud_hw_stop();
        return VAUD_ERR_SYS;
    }
    if (sceKernelStartThread(g_thread, 0, NULL) < 0) {
        __atomic_store_n(&g_run, false, __ATOMIC_RELEASE);
        sceKernelDeleteThread(g_thread);
        g_thread = -1;
        vaud_hw_stop();
        return VAUD_ERR_SYS;
    }
    return VAUD_OK;
}

void vaud_hw_stop(void) {
    __atomic_store_n(&g_run, false, __ATOMIC_RELEASE);
    if (g_thread >= 0) {
        sceKernelWaitThreadEnd(g_thread, NULL, NULL);
        sceKernelDeleteThread(g_thread);
        g_thread = -1;
    }
    if (g_port >= 0) {
        sceAudioOutReleasePort(g_port);
        g_port = -1;
    }
    free(g_bufs[0]); g_bufs[0] = NULL;
    free(g_bufs[1]); g_bufs[1] = NULL;
    if (g_mutex_ok) {
        sceKernelDeleteLwMutex(&g_mutex);
        g_mutex_ok = false;
    }
}

#else /* VITAAUDIO_HOST_ONLY */

void       vaud_lock(void) {}
void       vaud_unlock(void) {}
VaudResult vaud_hw_start(const VaudDesc *desc) { (void)desc; return VAUD_OK; }
void       vaud_hw_stop(void) {}

#endif
