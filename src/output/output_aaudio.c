/*
 * output_aaudio.c — Android AAudio бекенд (data callback = pull-модель).
 *
 * Виявлення: AAudio сам обирає найкращий пристрій/маршрут (AAUDIO_
 * PERFORMANCE_MODE_LOW_LATENCY, usage MEDIA). Data callback тягне PCM
 * через supply-колбек движка в буфер AAudio.
 *
 * Компіляція — тільки Android NDK (CMake; -laaudio). API 26+.
 */
#include "output.h"
#include <aaudio/AAudio.h>
#include <stdlib.h>
#include <string.h>

typedef int64_t (*fo_supply_fn)(void *user, void *dst, size_t frames, fo_pcm_format fmt);

struct fo_output {
    AAudioStream *stream;
    fo_output_desc desc;
    fo_supply_fn supply;
    void *supply_user;
    int started;
};

static aaudio_data_callback_result_t data_callback(AAudioStream *stream,
                                                   void *user_data,
                                                   void *audio_data,
                                                   int32_t num_frames) {
    fo_output *o = (fo_output *)user_data;
    (void)stream;
    if (!o->supply || num_frames <= 0) {
        if (audio_data && num_frames > 0) {
            size_t es = (o->desc.format == FO_PCM_FLOAT) ? sizeof(float) : sizeof(int16_t);
            memset(audio_data, 0, (size_t)num_frames * o->desc.channels * es);
        }
        return AAUDIO_CALLBACK_RESULT_CONTINUE;
    }
    int64_t n = o->supply(o->supply_user, audio_data, (size_t)num_frames, o->desc.format);
    if (n < num_frames) {
        size_t es = (o->desc.format == FO_PCM_FLOAT) ? sizeof(float) : sizeof(int16_t);
        size_t got = (n > 0) ? (size_t)n : 0;
        memset((char *)audio_data + got * o->desc.channels * es, 0,
               (size_t)(num_frames - (int32_t)got) * o->desc.channels * es);
    }
    return AAUDIO_CALLBACK_RESULT_CONTINUE;
}

static fo_status aa_open(fo_output **out, const fo_output_desc *desc) {
    if (!out || !desc) return FO_INVALID_ARG;
    fo_output *o = (fo_output *)calloc(1, sizeof(*o));
    if (!o) return FO_OOM;
    o->desc = *desc;

    AAudioStreamBuilder *builder = NULL;
    aaudio_result_t rc = AAudio_createStreamBuilder(&builder);
    if (rc != AAUDIO_OK || !builder) { free(o); return FO_DEVICE_ERROR; }

    AAudioStreamBuilder_setDataCallback(builder, data_callback, o);
    AAudioStreamBuilder_setDirection(builder, AAUDIO_DIRECTION_OUTPUT);
    AAudioStreamBuilder_setSharingMode(builder, AAUDIO_SHARING_MODE_EXCLUSIVE);
    AAudioStreamBuilder_setPerformanceMode(builder, AAUDIO_PERFORMANCE_MODE_LOW_LATENCY);
    AAudioStreamBuilder_setUsage(builder, AAUDIO_USAGE_MEDIA);
    AAudioStreamBuilder_setContentType(builder, AAUDIO_CONTENT_TYPE_MUSIC);
    AAudioStreamBuilder_setChannelCount(builder, (int32_t)desc->channels);
    AAudioStreamBuilder_setSampleRate(builder, (int32_t)desc->sample_rate);
    AAudioStreamBuilder_setFormat(builder,
        desc->format == FO_PCM_FLOAT ? AAUDIO_FORMAT_PCM_FLOAT : AAUDIO_FORMAT_PCM_I16);
    if (desc->latency_frames)
        AAudioStreamBuilder_setFramesPerDataCallback(builder, (int32_t)desc->latency_frames);

    rc = AAudioStreamBuilder_openStream(builder, &o->stream);
    AAudioStreamBuilder_delete(builder);
    if (rc != AAUDIO_OK || !o->stream) { free(o); return FO_DEVICE_ERROR; }

    /* Якщо exclusive не завівся (AAudio сам фолбечиться на shared всередині
       openStream), повторювати не треба — стрім уже робочий. */
    *out = o;
    return FO_OK;
}

static fo_status aa_start(fo_output *o) {
    if (!o || !o->stream) return FO_INVALID_ARG;
    if (o->started) return FO_OK;
    aaudio_result_t rc = AAudioStream_requestStart(o->stream);
    if (rc != AAUDIO_OK) return FO_DEVICE_ERROR;
    o->started = 1;
    return FO_OK;
}
static fo_status aa_stop(fo_output *o) {
    if (!o || !o->stream) return FO_INVALID_ARG;
    if (o->started) {
        AAudioStream_requestPause(o->stream);
        AAudioStream_waitForStateChange(o->stream, AAUDIO_STREAM_STATE_PAUSED,
                                        100 * 1000000 /* нс */);
        o->started = 0;
    }
    return FO_OK;
}
static void aa_close(fo_output *o) {
    if (!o) return;
    if (o->stream) {
        if (o->started) AAudioStream_requestStop(o->stream);
        AAudioStream_close(o->stream);
    }
    free(o);
}
static int64_t aa_write(fo_output *o, const void *data, size_t frames) {
    (void)o; (void)data; (void)frames;
    return FO_DEVICE_ERROR; /* pull-модель: дані тягне data callback через supply */
}
static uint64_t aa_queued(fo_output *o) {
    if (!o || !o->stream) return 0;
    int32_t frames = 0;
    if (AAudioStream_getFramesWritten(o->stream) >= 0 &&
        AAudioStream_getFramesRead(o->stream) >= 0)
        frames = (int32_t)(AAudioStream_getFramesWritten(o->stream) -
                           AAudioStream_getFramesRead(o->stream));
    return frames > 0 ? (uint64_t)frames : 0;
}

static const fo_output_vtable aa_vt = {
    "aaudio", aa_open, aa_start, aa_stop, aa_close, aa_write, aa_queued
};
const fo_output_vtable *fo_output_platform(void) { return &aa_vt; }

fo_output_kind fo_output_platform_kind(void) { return FO_KIND_AAUDIO; }
const char *fo_output_backend_name(void) { return "aaudio"; }

void fo_output_set_supply(fo_output *o, void *fn, void *user) {
    if (!o) return;
    o->supply = (fo_supply_fn)fn;
    o->supply_user = user;
}
