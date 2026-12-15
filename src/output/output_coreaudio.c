/*
 * output_coreaudio.c — macOS/iOS CoreAudio бекенд (AudioUnit RemoteIO/Output).
 *
 * Використовується AudioUnit типу kAudioUnitType_Output (системний вивід),
 * IOProc отягує PCM через supply-колбек движка в буфері AudioBufferList.
 * Компіляція — тільки на Apple платформах (CMake обирає файл).
 */
#include "output.h"
#include <AudioUnit/AudioUnit.h>
#include <AudioToolbox/AudioToolbox.h>
#include <CoreFoundation/CoreFoundation.h>
#include <stdlib.h>
#include <string.h>

typedef int64_t (*fo_supply_fn)(void *user, void *dst, size_t frames, fo_pcm_format fmt);

struct fo_output {
    AudioUnit unit;
    fo_output_desc desc;
    fo_supply_fn supply;
    void *supply_user;
};

static OSStatus io_proc(void *in_ref,
                        AudioUnitRenderActionFlags *flags,
                        const AudioTimeStamp *ts,
                        UInt32 bus,
                        UInt32 frames,
                        AudioBufferList *io_data)
{
    (void)flags; (void)ts; (void)bus;
    fo_output *o = (fo_output *)in_ref;
    if (!o->supply) {
        /* тиша */
        for (UInt32 i = 0; i < io_data->mNumberBuffers; ++i)
            memset(io_data->mBuffers[i].mData, 0, io_data->mBuffers[i].mDataByteSize);
        return noErr;
    }
    /* перший буфер — interleaved; решту заповнюємо тим же сигналом копією */
    void *dst = io_data->mBuffers[0].mData;
    size_t want = frames;
    if (io_data->mBuffers[0].mDataByteSize / (o->desc.channels * sizeof(float)) < want)
        want = io_data->mBuffers[0].mDataByteSize / (o->desc.channels * sizeof(float));
    int64_t n = o->supply(o->supply_user, dst, want, o->desc.format);
    if (n < (int64_t)want) {
        size_t es = (o->desc.format == FO_PCM_FLOAT) ? sizeof(float) : sizeof(int16_t);
        memset((char *)dst + (size_t)(n > 0 ? n : 0) * o->desc.channels * es, 0,
               (size_t)(want - (n > 0 ? (size_t)n : 0)) * o->desc.channels * es);
    }
    for (UInt32 i = 1; i < io_data->mNumberBuffers; ++i)
        memcpy(io_data->mBuffers[i].mData, dst,
               io_data->mBuffers[i].mDataByteSize < io_data->mBuffers[0].mDataByteSize
                   ? io_data->mBuffers[i].mDataByteSize
                   : io_data->mBuffers[0].mDataByteSize);
    return noErr;
}

static fo_status ca_open(fo_output **out, const fo_output_desc *desc) {
    if (!out || !desc) return FO_INVALID_ARG;
    fo_output *o = (fo_output *)calloc(1, sizeof(*o));
    if (!o) return FO_OOM;
    o->desc = *desc;

    AudioComponentDescription acd;
    memset(&acd, 0, sizeof(acd));
    acd.componentType = kAudioUnitType_Output;
#if TARGET_OS_IPHONE
    acd.componentSubType = kAudioUnitSubType_RemoteIO;
#else
    acd.componentSubType = kAudioUnitSubType_DefaultOutput;
#endif
    acd.componentManufacturer = kAudioUnitManufacturer_Apple;

    AudioComponent comp = AudioComponentFindNext(NULL, &acd);
    if (!comp) { free(o); return FO_DEVICE_ERROR; }
    OSStatus st = AudioComponentInstanceNew(comp, &o->unit);
    if (st != noErr) { free(o); return FO_DEVICE_ERROR; }

    AudioStreamBasicDescription fmt;
    memset(&fmt, 0, sizeof(fmt));
    fmt.mSampleRate = (double)desc->sample_rate;
    fmt.mFormatID = kAudioFormatLinearPCM;
    fmt.mFormatFlags = (desc->format == FO_PCM_FLOAT)
                           ? (kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked)
                           : (kAudioFormatFlagIsSignedInteger | kAudioFormatFlagIsPacked);
    fmt.mFramesPerPacket = 1;
    fmt.mChannelsPerFrame = desc->channels;
    fmt.mBitsPerChannel = (desc->format == FO_PCM_FLOAT) ? 32 : 16;
    fmt.mBytesPerPacket = fmt.mBytesPerFrame =
        fmt.mChannelsPerFrame * (fmt.mBitsPerChannel / 8);

    st = AudioUnitSetProperty(o->unit, kAudioUnitProperty_StreamFormat,
                              kAudioUnitScope_Input, 0, &fmt, sizeof(fmt));
    if (st != noErr) { AudioComponentInstanceDispose(o->unit); free(o); return FO_DEVICE_ERROR; }

    AURenderCallbackStruct rc;
    rc.inputProc = io_proc;
    rc.inputProcRefCon = o;
    st = AudioUnitSetProperty(o->unit, kAudioUnitProperty_SetRenderCallback,
                              kAudioUnitScope_Input, 0, &rc, sizeof(rc));
    if (st != noErr) { AudioComponentInstanceDispose(o->unit); free(o); return FO_DEVICE_ERROR; }

    st = AudioUnitInitialize(o->unit);
    if (st != noErr) { AudioComponentInstanceDispose(o->unit); free(o); return FO_DEVICE_ERROR; }
    *out = o;
    return FO_OK;
}

static fo_status ca_start(fo_output *o) {
    if (!o) return FO_INVALID_ARG;
    return (AudioOutputUnitStart(o->unit) == noErr) ? FO_OK : FO_DEVICE_ERROR;
}
static fo_status ca_stop(fo_output *o) {
    if (!o) return FO_INVALID_ARG;
    AudioOutputUnitStop(o->unit);
    return FO_OK;
}
static void ca_close(fo_output *o) {
    if (!o) return;
    AudioOutputUnitStop(o->unit);
    AudioUnitUninitialize(o->unit);
    AudioComponentInstanceDispose(o->unit);
    free(o);
}
static int64_t ca_write(fo_output *o, const void *data, size_t frames) {
    (void)o; (void)data; (void)frames;
    return FO_DEVICE_ERROR; /* pull-модель: дані тягне IOProc через supply */
}
static uint64_t ca_queued(fo_output *o) {
    (void)o;
    return 0;
}

static const fo_output_vtable ca_vt = {
    "coreaudio", ca_open, ca_start, ca_stop, ca_close, ca_write, ca_queued
};
const fo_output_vtable *fo_output_platform(void) { return &ca_vt; }

void fo_output_set_supply(fo_output *o, void *fn, void *user) {
    if (!o) return;
    o->supply = (fo_supply_fn)fn;
    o->supply_user = user;
}
