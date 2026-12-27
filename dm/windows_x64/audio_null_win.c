// Silent AudioToolbox AudioUnit stand-in for headless Phase W2.1 verification
// (pumps the render callback at 48 kHz / 240 frames = 5 ms so audio-paced games advance cleanly).
// Replaced by audio_wasapi.c in Phase W2.2.
// SPDX-License-Identifier: MIT
#include "dm.h"
#include <AudioToolbox/AudioToolbox.h>
#include <stdatomic.h>

struct dm_au {
    AudioStreamBasicDescription fmt;
    AURenderCallbackStruct cb;
    pthread_t th;
    _Atomic int running;
    int started;
};

static struct dm_au_component { int dummy; } g_au_comp;

AudioComponent AudioComponentFindNext(AudioComponent after, const AudioComponentDescription *d) {
    (void)d;
    return after ? NULL : &g_au_comp;
}
OSStatus AudioComponentInstanceNew(AudioComponent c, AudioComponentInstance *out) {
    (void)c;
    struct dm_au *au = (struct dm_au *)calloc(1, sizeof *au);
    if (!au) return -1;
    au->fmt.mSampleRate = 48000.0;
    au->fmt.mChannelsPerFrame = 2;
    au->fmt.mBitsPerChannel = 16;
    au->fmt.mBytesPerFrame = 4;
    *out = au;
    return noErr;
}
static void *null_audio_thread(void *arg) {
    struct dm_au *au = (struct dm_au *)arg;
    uint32_t rate = au->fmt.mSampleRate > 0 ? (uint32_t)au->fmt.mSampleRate : 48000u;
    uint32_t ch = au->fmt.mChannelsPerFrame ? au->fmt.mChannelsPerFrame : 2u;
    uint32_t bpf = au->fmt.mBytesPerFrame ? au->fmt.mBytesPerFrame : ch * 2u;
    uint32_t frames = 240;
    uint8_t *buf = (uint8_t *)calloc(frames, bpf);
    uint64_t next = mach_absolute_time();
    uint64_t period_ns = (uint64_t)frames * 1000000000ull / rate;
    while (atomic_load(&au->running)) {
        next += period_ns;
        mach_wait_until(next);
        if (au->cb.inputProc) {
            AudioUnitRenderActionFlags flags = 0;
            AudioTimeStamp ts = {0, mach_absolute_time()};
            AudioBufferList abl;
            abl.mNumberBuffers = 1;
            abl.mBuffers[0].mNumberChannels = ch;
            abl.mBuffers[0].mDataByteSize = frames * bpf;
            abl.mBuffers[0].mData = buf;
            au->cb.inputProc(au->cb.inputProcRefCon, &flags, &ts, 0, frames, &abl);
        }
    }
    free(buf);
    return NULL;
}
OSStatus AudioOutputUnitStart(AudioUnit au) {
    if (!au) return -1;
    if (atomic_exchange(&au->running, 1)) return noErr;
    au->started = 1;
    if (pthread_create(&au->th, NULL, null_audio_thread, au) != 0) {
        atomic_store(&au->running, 0);
        au->started = 0;
        return -1;
    }
    return noErr;
}
OSStatus AudioOutputUnitStop(AudioUnit au) {
    if (!au) return noErr;
    if (atomic_exchange(&au->running, 0) && au->started) {
        pthread_join(au->th, NULL);
        au->started = 0;
    }
    return noErr;
}
OSStatus AudioComponentInstanceDispose(AudioComponentInstance au) {
    if (!au) return noErr;
    AudioOutputUnitStop(au);
    free(au);
    return noErr;
}
OSStatus AudioUnitSetProperty(AudioUnit au, AudioUnitPropertyID id, AudioUnitScope scope, AudioUnitElement el, const void *data, UInt32 size) {
    (void)scope; (void)el;
    if (!au || !data) return -1;
    if (id == kAudioUnitProperty_StreamFormat && size >= sizeof(AudioStreamBasicDescription)) {
        memcpy(&au->fmt, data, sizeof au->fmt);
    } else if (id == kAudioUnitProperty_SetRenderCallback && size >= sizeof(AURenderCallbackStruct)) {
        memcpy(&au->cb, data, sizeof au->cb);
    }
    return noErr;
}
OSStatus AudioUnitGetProperty(AudioUnit au, AudioUnitPropertyID id, AudioUnitScope scope, AudioUnitElement el, void *data, UInt32 *size) {
    (void)scope; (void)el;
    if (!au || !data || !size) return -1;
    if (id == kAudioUnitProperty_StreamFormat && *size >= sizeof(AudioStreamBasicDescription)) {
        memcpy(data, &au->fmt, sizeof au->fmt);
        *size = sizeof au->fmt;
        return noErr;
    }
    if (id == kAudioDevicePropertyBufferFrameSize && *size >= sizeof(UInt32)) {
        *(UInt32 *)data = 240; *size = sizeof(UInt32); return noErr;
    }
    if (id == kAudioDevicePropertyBufferFrameSizeRange && *size >= sizeof(AudioValueRange)) {
        AudioValueRange r = {120.0, 2048.0}; memcpy(data, &r, sizeof r); *size = sizeof r; return noErr;
    }
    memset(data, 0, *size);
    return noErr;
}
OSStatus AudioUnitAddPropertyListener(AudioUnit au, AudioUnitPropertyID id, AudioUnitPropertyListenerProc fn, void *ctx) {
    (void)au; (void)id; (void)fn; (void)ctx; return noErr;
}
OSStatus AudioUnitRemovePropertyListenerWithUserData(AudioUnit au, AudioUnitPropertyID id, AudioUnitPropertyListenerProc fn, void *ctx) {
    (void)au; (void)id; (void)fn; (void)ctx; return noErr;
}
OSStatus AudioUnitInitialize(AudioUnit au) { (void)au; return noErr; }
OSStatus AudioUnitUninitialize(AudioUnit au) { (void)au; return noErr; }

// AAC AudioConverter stub
OSStatus AudioConverterNew(const AudioStreamBasicDescription *in, const AudioStreamBasicDescription *out, AudioConverterRef *c) {
    (void)in; (void)out; if (c) *c = NULL; return -1;
}
OSStatus AudioConverterSetProperty(AudioConverterRef c, AudioConverterPropertyID id, UInt32 size, const void *data) {
    (void)c; (void)id; (void)size; (void)data; return -1;
}
OSStatus AudioConverterFillComplexBuffer(AudioConverterRef c, AudioConverterComplexInputDataProc fn, void *ctx, UInt32 *packets, AudioBufferList *out, AudioStreamPacketDescription *desc) {
    (void)c; (void)fn; (void)ctx; (void)packets; (void)out; (void)desc; return -1;
}
OSStatus AudioConverterDispose(AudioConverterRef c) { (void)c; return noErr; }
