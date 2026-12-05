// SPDX-License-Identifier: MPL-2.0
// New 3DS audio: the software SPU (src/psyz/psyz_spu.c) mixes 44.1 kHz
// stereo PCM on a thread of its own, and NDSP plays it on one channel.
//
// NDSP cannot decode PS ADPCM or run the PS1 envelopes and reverb, so the 24
// voices stay in software; NDSP only resamples to its 32.7 kHz output. The
// mixing thread runs on the New 3DS's core 2 when the process may use it,
// else on the application core above the game's priority.
//
// NDSP needs the DSP firmware dumped to sdmc:/3ds/dspfirm.cdc (DSP1). Without
// it Psyz_AudioInit fails and the game runs silent.
#include "3ds_ctru.h"
#include <psyz.h>
#include <psyz/log.h>
#include <psyz/spu.h>
#include <stdlib.h>
#include <string.h>
#include "3ds_platform.h"

#define N_CHANNELS 2
#define BUF_FRAMES 512 // 11.6 ms at 44.1 kHz
#define N_BUFS 4       // about 46 ms queued
#define NDSP_CHANNEL 0

static ndspWaveBuf wave_bufs[N_BUFS];
static s16* pcm; // linear memory: the DSP reads it
static LightEvent wake;
static RecursiveLock lock;
static Thread thread;
static int thread_core = -1;
static volatile bool stop_requested;
static volatile bool is_paused;
static bool is_audio_init;

// instrumentation: time spent in the SPU mixer, and buffers the DSP played
// before a new one was queued
static volatile u64 mix_ticks, mix_calls;
static volatile u32 underruns;

// the SPU code takes the lock even when audio never starts
__attribute__((constructor)) static void InitLock(void) {
    RecursiveLock_Init(&lock);
}

static void NdspCallback(void* data) {
    (void)data;
    LightEvent_Signal(&wake);
}

static void FillBuffer(ndspWaveBuf* wb) {
    s16* out = (s16*)wb->data_pcm16;
    u64 start = svcGetSystemTick();
    Psyz_AudioLock();
    if (is_paused) {
        memset(out, 0, BUF_FRAMES * N_CHANNELS * sizeof(s16));
    } else {
        Psyz_SpuPullSamples(out, BUF_FRAMES);
    }
    Psyz_AudioUnlock();
    mix_ticks += svcGetSystemTick() - start;
    mix_calls++;
    DSP_FlushDataCache(out, BUF_FRAMES * N_CHANNELS * sizeof(s16));
    ndspChnWaveBufAdd(NDSP_CHANNEL, wb);
}

static void AudioThread(void* arg) {
    (void)arg;
    while (!stop_requested) {
        int queued = 0;
        for (int i = 0; i < N_BUFS; i++) {
            ndspWaveBuf* wb = &wave_bufs[i];
            if (wb->status == NDSP_WBUF_FREE || wb->status == NDSP_WBUF_DONE) {
                FillBuffer(wb);
            } else {
                queued++;
            }
        }
        if (!queued) {
            underruns++;
        }
        LightEvent_Wait(&wake);
    }
}

int Psyz_AudioInit(void) {
    if (is_audio_init) {
        return 0;
    }
    Psyz_SpuInit();
    Result rc = ndspInit();
    if (R_FAILED(rc)) {
        ERRORF("ndspInit failed (%08lX): is sdmc:/3ds/dspfirm.cdc there?",
               (unsigned long)rc);
        return -1;
    }
    pcm = linearAlloc(N_BUFS * BUF_FRAMES * N_CHANNELS * sizeof(s16));
    if (!pcm) {
        ERRORF("cannot allocate the audio buffers");
        ndspExit();
        return -1;
    }
    memset(pcm, 0, N_BUFS * BUF_FRAMES * N_CHANNELS * sizeof(s16));
    ndspSetOutputMode(NDSP_OUTPUT_STEREO);
    ndspChnReset(NDSP_CHANNEL);
    ndspChnSetInterp(NDSP_CHANNEL, NDSP_INTERP_LINEAR);
    ndspChnSetRate(NDSP_CHANNEL, PSYZ_SPU_SAMPLE_RATE);
    ndspChnSetFormat(NDSP_CHANNEL, NDSP_FORMAT_STEREO_PCM16);
    float mix[12] = {1.0f, 1.0f};
    ndspChnSetMix(NDSP_CHANNEL, mix);
    memset(wave_bufs, 0, sizeof(wave_bufs));
    for (int i = 0; i < N_BUFS; i++) {
        wave_bufs[i].data_pcm16 = pcm + i * BUF_FRAMES * N_CHANNELS;
        wave_bufs[i].nsamples = BUF_FRAMES;
        wave_bufs[i].status = NDSP_WBUF_FREE;
    }
    LightEvent_Init(&wake, RESET_ONESHOT);
    ndspSetCallback(NdspCallback, NULL);

    stop_requested = false;
    is_paused = false;
    int prio = Psyz_3dsMainPriority() - 3;
    thread = Psyz_3dsStartThread(AudioThread, NULL, 32 * 1024,
                                 prio < 0x18 ? 0x18 : prio, true, &thread_core);
    if (!thread) {
        ERRORF("cannot start the audio thread");
        ndspSetCallback(NULL, NULL);
        ndspExit();
        linearFree(pcm);
        pcm = NULL;
        return -1;
    }
    is_audio_init = true;
    INFOF("audio on core %d", thread_core);
    return 0;
}

void Psyz_AudioDestroy(void) {
    if (!is_audio_init) {
        return;
    }
    stop_requested = true;
    LightEvent_Signal(&wake);
    threadJoin(thread, U64_MAX);
    threadFree(thread);
    thread = NULL;
    ndspSetCallback(NULL, NULL);
    ndspChnReset(NDSP_CHANNEL);
    ndspExit();
    linearFree(pcm);
    pcm = NULL;
    is_audio_init = false;
}

void Psyz_3dsAudioShutdown(void) { Psyz_AudioDestroy(); }

// Recursive, as the SDL3 mutex is: the SPU code takes it again while held.
void Psyz_AudioLock(void) { RecursiveLock_Lock(&lock); }

void Psyz_AudioUnlock(void) { RecursiveLock_Unlock(&lock); }

void Psyz_AudioPause(void) { is_paused = true; }

void Psyz_AudioUnpause(void) { is_paused = false; }

void Psyz_3dsAudioStats(
    double* mix_us_per_buffer, unsigned* n_underruns, int* core) {
    *mix_us_per_buffer =
        mix_calls ? Psyz_3dsTicksToUs(mix_ticks) / (double)mix_calls : 0.0;
    *n_underruns = underruns;
    *core = is_audio_init ? thread_core : -1;
}
