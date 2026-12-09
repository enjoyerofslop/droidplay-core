// AudioToolbox output AudioUnit implementation on Windows 11 WASAPI (shared mode, event-driven).
// Uses AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY so any PCM16
// rate/channel format requested by hle_audio.c plays cleanly on the default Windows audio endpoint.
// Gracefully falls back to monotonic 5 ms silent pacing if no audio output device is present
// (e.g. headless/RDP session) or if DM_AUDIO_NULL=1 is set.
// SPDX-License-Identifier: MIT

#define WIN32_LEAN_AND_MEAN
#define COBJMACROS
#include <windows.h>
#include <objbase.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <avrt.h>

#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "dm.h"
#include <AudioToolbox/AudioToolbox.h>

#ifndef AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM
#define AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM 0x80000000u
#endif
#ifndef AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY
#define AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY 0x08000000u
#endif

static const GUID kCLSID_MMDeviceEnumerator = {
    0xBCDE0395, 0xE52F, 0x467C, {0x8E, 0x3D, 0xC4, 0x57, 0x92, 0x91, 0x69, 0x2E}
};
static const GUID kIID_IMMDeviceEnumerator = {
    0xA95664D2, 0x9614, 0x4F35, {0xA7, 0x46, 0xDE, 0x8D, 0xB6, 0x36, 0x17, 0xE6}
};
static const GUID kIID_IAudioClient = {
    0x1CB9AD4C, 0xDBFA, 0x4C32, {0xB1, 0x78, 0xC2, 0xF5, 0x68, 0xA7, 0x03, 0xB2}
};
static const GUID kIID_IAudioRenderClient = {
    0xF294ACFC, 0x3146, 0x4483, {0xA7, 0xBF, 0xAD, 0xDC, 0xA7, 0xC2, 0x60, 0xE2}
};

struct dm_au_component { int unused; };
struct dm_au {
    AudioStreamBasicDescription fmt;
    AURenderCallbackStruct cb;
    pthread_t th;
    HANDLE stop_ev;
    _Atomic int running;
    int started;
    int id;
};

static struct dm_au_component g_output;
static _Atomic int g_au_id;

static void au_pull(struct dm_au *au, void *dst, uint32_t frames) {
    uint32_t ch = au->fmt.mChannelsPerFrame ? au->fmt.mChannelsPerFrame : 2u;
    uint32_t bpf = au->fmt.mBytesPerFrame ? au->fmt.mBytesPerFrame : ch * 2u;
    uint32_t bytes = frames * bpf;
    if (!au->cb.inputProc) {
        memset(dst, 0, bytes);
        return;
    }
    AudioUnitRenderActionFlags flags = 0;
    AudioTimeStamp ts = {0.0, mach_absolute_time()};
    AudioBufferList abl;
    abl.mNumberBuffers = 1;
    abl.mBuffers[0].mNumberChannels = ch;
    abl.mBuffers[0].mDataByteSize = bytes;
    abl.mBuffers[0].mData = dst;
    if (au->cb.inputProc(au->cb.inputProcRefCon, &flags, &ts, 0, frames, &abl) != noErr) {
        memset(dst, 0, bytes);
    }
}

static void run_silent_pacer(struct dm_au *au) {
    uint32_t rate = au->fmt.mSampleRate > 0 ? (uint32_t)au->fmt.mSampleRate : 48000u;
    uint32_t ch = au->fmt.mChannelsPerFrame ? au->fmt.mChannelsPerFrame : 2u;
    uint32_t bpf = au->fmt.mBytesPerFrame ? au->fmt.mBytesPerFrame : ch * 2u;
    uint32_t frames = rate / 200u;
    if (frames < 64) frames = 240;
    uint8_t *buf = (uint8_t *)calloc(frames, bpf);
    if (!buf) return;
    uint64_t period_ns = (uint64_t)frames * 1000000000ull / rate;
    uint64_t next = mach_absolute_time();
    while (atomic_load(&au->running)) {
        next += period_ns;
        mach_wait_until(next);
        au_pull(au, buf, frames);
    }
    free(buf);
}

static void *wasapi_thread(void *arg) {
    struct dm_au *au = (struct dm_au *)arg;
    const char *force_null = getenv("DM_AUDIO_NULL");
    if (force_null && atoi(force_null)) {
        LOG("[audio] WASAPI stream %d: DM_AUDIO_NULL=1, using silent pacer", au->id);
        run_silent_pacer(au);
        return NULL;
    }

    HRESULT hr = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    int com_inited = (hr == S_OK || hr == S_FALSE);

    DWORD task_idx = 0;
    HANDLE mmcss = AvSetMmThreadCharacteristicsA("Pro Audio", &task_idx);

    IMMDeviceEnumerator *en = NULL;
    IMMDevice *dev = NULL;
    IAudioClient *client = NULL;
    IAudioRenderClient *render = NULL;
    HANDLE audio_ev = CreateEventA(NULL, FALSE, FALSE, NULL);
    int opened = 0;

    uint32_t rate = au->fmt.mSampleRate > 0 ? (uint32_t)au->fmt.mSampleRate : 48000u;
    uint32_t ch = au->fmt.mChannelsPerFrame ? au->fmt.mChannelsPerFrame : 2u;
    uint32_t bits = au->fmt.mBitsPerChannel ? au->fmt.mBitsPerChannel : 16u;

    WAVEFORMATEX wfx = {0};
    wfx.wFormatTag = WAVE_FORMAT_PCM;
    wfx.nChannels = (WORD)ch;
    wfx.nSamplesPerSec = rate;
    wfx.wBitsPerSample = (WORD)bits;
    wfx.nBlockAlign = (WORD)(ch * (bits / 8u));
    wfx.nAvgBytesPerSec = rate * wfx.nBlockAlign;

    hr = CoCreateInstance(&kCLSID_MMDeviceEnumerator, NULL, CLSCTX_ALL, &kIID_IMMDeviceEnumerator, (void **)&en);
    if (SUCCEEDED(hr) && en) {
        hr = IMMDeviceEnumerator_GetDefaultAudioEndpoint(en, eRender, eConsole, &dev);
    }
    if (SUCCEEDED(hr) && dev) {
        hr = IMMDevice_Activate(dev, &kIID_IAudioClient, CLSCTX_ALL, NULL, (void **)&client);
    }
    if (SUCCEEDED(hr) && client && audio_ev) {
        DWORD flags = AUDCLNT_STREAMFLAGS_EVENTCALLBACK |
                      AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM |
                      AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;
        REFERENCE_TIME hns_buf = 200000;   // 20 ms shared-mode buffer
        hr = IAudioClient_Initialize(client, AUDCLNT_SHAREMODE_SHARED, flags, hns_buf, 0, &wfx, NULL);
        if (FAILED(hr)) {
            // Retry with default period buffer (0) if driver rejects 20 ms
            hr = IAudioClient_Initialize(client, AUDCLNT_SHAREMODE_SHARED, flags, 0, 0, &wfx, NULL);
        }
    }
    UINT32 buf_frames = 0;
    if (SUCCEEDED(hr) && client) hr = IAudioClient_GetBufferSize(client, &buf_frames);
    if (SUCCEEDED(hr) && client) hr = IAudioClient_SetEventHandle(client, audio_ev);
    if (SUCCEEDED(hr) && client) hr = IAudioClient_GetService(client, &kIID_IAudioRenderClient, (void **)&render);
    if (SUCCEEDED(hr) && render && buf_frames > 0) {
        BYTE *data = NULL;
        if (SUCCEEDED(IAudioRenderClient_GetBuffer(render, buf_frames, &data)) && data) {
            memset(data, 0, (size_t)buf_frames * wfx.nBlockAlign);
            IAudioRenderClient_ReleaseBuffer(render, buf_frames, 0);
        }
        hr = IAudioClient_Start(client);
        if (SUCCEEDED(hr)) opened = 1;
    }

    if (!opened) {
        LOG("[audio] WASAPI stream %d: unavailable (hr=0x%08lx, %u Hz %u ch) -- falling back to silent pacer",
            au->id, (unsigned long)hr, rate, ch);
        if (render) IAudioRenderClient_Release(render);
        if (client) IAudioClient_Release(client);
        if (dev) IMMDevice_Release(dev);
        if (en) IMMDeviceEnumerator_Release(en);
        if (audio_ev) CloseHandle(audio_ev);
        if (mmcss) AvRevertMmThreadCharacteristics(mmcss);
        if (com_inited) CoUninitialize();
        run_silent_pacer(au);
        return NULL;
    }

    LOG("[audio] WASAPI stream %d: %u Hz %u ch PCM%u, shared-mode buffer %u frames (%.1f ms)",
        au->id, rate, ch, bits, (unsigned)buf_frames, (double)buf_frames * 1000.0 / (double)rate);

    HANDLE handles[2] = {au->stop_ev, audio_ev};
    uint32_t quantum = rate / 200u;   // 5 ms (240 frames @ 48 kHz)
    if (quantum < 64) quantum = 240;

    int device_lost = 0;
    while (atomic_load(&au->running)) {
        DWORD w = WaitForMultipleObjects(2, handles, FALSE, 50);
        if (w == WAIT_OBJECT_0 || !atomic_load(&au->running)) break;
        UINT32 pad = 0;
        hr = IAudioClient_GetCurrentPadding(client, &pad);
        if (FAILED(hr)) {
            LOG("[audio] WASAPI stream %d: GetCurrentPadding failed (hr=0x%08lx), switching to silent pacer",
                au->id, (unsigned long)hr);
            device_lost = 1;
            break;
        }
        if (pad >= buf_frames) continue;
        UINT32 avail = buf_frames - pad;
        BYTE *data = NULL;
        hr = IAudioRenderClient_GetBuffer(render, avail, &data);
        if (FAILED(hr) || !data) {
            if (hr == AUDCLNT_E_DEVICE_INVALIDATED) { device_lost = 1; break; }
            continue;
        }
        // Pull in <= 5 ms quanta so hle_audio.c sees steady Switch-sized callbacks
        UINT32 off = 0;
        while (off < avail) {
            UINT32 chunk = avail - off;
            if (chunk > quantum) chunk = quantum;
            au_pull(au, data + (size_t)off * wfx.nBlockAlign, chunk);
            off += chunk;
        }
        IAudioRenderClient_ReleaseBuffer(render, avail, 0);
    }

    IAudioClient_Stop(client);
    IAudioRenderClient_Release(render);
    IAudioClient_Release(client);
    IMMDevice_Release(dev);
    IMMDeviceEnumerator_Release(en);
    if (audio_ev) CloseHandle(audio_ev);
    if (mmcss) AvRevertMmThreadCharacteristics(mmcss);
    if (com_inited) CoUninitialize();

    if (device_lost && atomic_load(&au->running)) {
        run_silent_pacer(au);
    }
    return NULL;
}

AudioComponent AudioComponentFindNext(AudioComponent after, const AudioComponentDescription *d) {
    return (!after && d && d->componentType == kAudioUnitType_Output) ? &g_output : NULL;
}

OSStatus AudioComponentInstanceNew(AudioComponent c, AudioComponentInstance *out) {
    if (c != &g_output || !out) return -1;
    struct dm_au *au = (struct dm_au *)calloc(1, sizeof *au);
    if (!au) return -1;
    au->id = atomic_fetch_add(&g_au_id, 1);
    au->fmt.mSampleRate = 48000.0;
    au->fmt.mChannelsPerFrame = 2;
    au->fmt.mBitsPerChannel = 16;
    au->fmt.mBytesPerFrame = 4;
    au->stop_ev = CreateEventA(NULL, TRUE, FALSE, NULL);
    *out = au;
    return noErr;
}

OSStatus AudioOutputUnitStart(AudioUnit au) {
    if (!au) return -1;
    if (atomic_exchange(&au->running, 1)) return noErr;
    if (au->stop_ev) ResetEvent(au->stop_ev);
    au->started = 1;
    if (pthread_create(&au->th, NULL, wasapi_thread, au) != 0) {
        atomic_store(&au->running, 0);
        au->started = 0;
        return -1;
    }
    return noErr;
}

OSStatus AudioOutputUnitStop(AudioUnit au) {
    if (!au) return noErr;
    if (atomic_exchange(&au->running, 0) && au->started) {
        if (au->stop_ev) SetEvent(au->stop_ev);
        pthread_join(au->th, NULL);
        au->started = 0;
    }
    return noErr;
}

OSStatus AudioComponentInstanceDispose(AudioComponentInstance au) {
    if (!au) return noErr;
    AudioOutputUnitStop(au);
    if (au->stop_ev) CloseHandle(au->stop_ev);
    free(au);
    return noErr;
}

OSStatus AudioUnitSetProperty(AudioUnit au, AudioUnitPropertyID id, AudioUnitScope scope,
                              AudioUnitElement el, const void *data, UInt32 size) {
    (void)scope; (void)el;
    if (!au || !data) return -50;
    if (id == kAudioUnitProperty_StreamFormat && size >= sizeof au->fmt) {
        const AudioStreamBasicDescription *f = (const AudioStreamBasicDescription *)data;
        if (f->mFormatID != kAudioFormatLinearPCM || f->mBitsPerChannel != 16 ||
            !(f->mFormatFlags & kLinearPCMFormatFlagIsSignedInteger)) {
            return -50;
        }
        au->fmt = *f;
        return noErr;
    }
    if (id == kAudioUnitProperty_SetRenderCallback && size >= sizeof au->cb) {
        memcpy(&au->cb, data, sizeof au->cb);
        return noErr;
    }
    return -10879;
}

OSStatus AudioUnitGetProperty(AudioUnit au, AudioUnitPropertyID id, AudioUnitScope scope,
                              AudioUnitElement el, void *data, UInt32 *size) {
    (void)scope; (void)el;
    if (!au || !data || !size) return -50;
    if (id == kAudioUnitProperty_StreamFormat && *size >= sizeof au->fmt) {
        memcpy(data, &au->fmt, sizeof au->fmt);
        *size = sizeof au->fmt;
        return noErr;
    }
    if (id == kAudioDevicePropertyBufferFrameSize && *size >= sizeof(UInt32)) {
        *(UInt32 *)data = 240;
        *size = sizeof(UInt32);
        return noErr;
    }
    if (id == kAudioDevicePropertyBufferFrameSizeRange && *size >= sizeof(AudioValueRange)) {
        AudioValueRange r = {120.0, 2048.0};
        memcpy(data, &r, sizeof r);
        *size = sizeof r;
        return noErr;
    }
    return -10879;
}

OSStatus AudioUnitAddPropertyListener(AudioUnit au, AudioUnitPropertyID id,
                                      AudioUnitPropertyListenerProc fn, void *ctx) {
    (void)au; (void)id; (void)fn; (void)ctx; return noErr;
}

OSStatus AudioUnitRemovePropertyListenerWithUserData(AudioUnit au, AudioUnitPropertyID id,
                                                     AudioUnitPropertyListenerProc fn, void *ctx) {
    (void)au; (void)id; (void)fn; (void)ctx; return noErr;
}

OSStatus AudioUnitInitialize(AudioUnit au) {
    if (!au || !au->fmt.mChannelsPerFrame || !au->fmt.mSampleRate) return -50;
    return noErr;
}

OSStatus AudioUnitUninitialize(AudioUnit au) {
    if (!au) return noErr;
    AudioOutputUnitStop(au);
    return noErr;
}

// AAC movie audio converter stubs (hle_movie.c gracefully plays silent movie audio when AudioConverterNew fails)
OSStatus AudioConverterNew(const AudioStreamBasicDescription *in, const AudioStreamBasicDescription *out, AudioConverterRef *c) {
    (void)in; (void)out; if (c) *c = NULL; return -1;
}
OSStatus AudioConverterSetProperty(AudioConverterRef c, AudioConverterPropertyID id, UInt32 size, const void *data) {
    (void)c; (void)id; (void)size; (void)data; return -1;
}
OSStatus AudioConverterFillComplexBuffer(AudioConverterRef c, AudioConverterComplexInputDataProc fn, void *ctx,
                                         UInt32 *packets, AudioBufferList *out, AudioStreamPacketDescription *desc) {
    (void)c; (void)fn; (void)ctx; (void)packets; (void)out; (void)desc; return -1;
}
OSStatus AudioConverterDispose(AudioConverterRef c) { (void)c; return noErr; }
