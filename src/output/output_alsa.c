/*
 * output_alsa.c — Linux ALSA бекенд (push-модель, foreground supply-цикл).
 *
 * snd_pcm_writei блокується сам; тому separate-поток рендеру тягне PCM
 * з движка через supply-колбек і пише у пристрій періодами. Це той самий
 * контракт, що pull-моделі WASAPI/CoreAudio, лише навпаки: пристрій
 * тут не викликає движок, а потік рендеру викликає обох.
 * Працює і поверх PulseAudio/PipeWire (ALSA-плагін "default").
 * Компіляція — тільки Linux (CMake; -lasound).
 */
#include "output.h"
#include "../thread_compat.h"
#include <alsa/asoundlib.h>
#include <stdlib.h>
#include <string.h>

typedef int64_t (*fo_supply_fn)(void *user, void *dst, size_t frames, fo_pcm_format fmt);

struct fo_output {
    snd_pcm_t *pcm;
    fo_output_desc desc;
    fo_supply_fn supply;
    void *supply_user;
    fo_thread thread;
    volatile int stop_req;
};

static fo_status alsa_open(fo_output **out, const fo_output_desc *desc) {
    if (!out || !desc) return FO_INVALID_ARG;
    fo_output *o = (fo_output *)calloc(1, sizeof(*o));
    if (!o) return FO_OOM;
    o->desc = *desc;

    int rc = snd_pcm_open(&o->pcm, "default", SND_PCM_STREAM_PLAYBACK, 0);
    if (rc < 0) { free(o); return FO_DEVICE_ERROR; }

    snd_pcm_hw_params_t *hw;
    snd_pcm_hw_params_alloca(&hw);
    if (snd_pcm_hw_params_any(o->pcm, hw) < 0) goto fail;
    if (snd_pcm_hw_params_set_access(o->pcm, hw, SND_PCM_ACCESS_RW_INTERLEAVED) < 0) goto fail;
    snd_pcm_format_t fmt = (desc->format == FO_PCM_FLOAT) ? SND_PCM_FORMAT_FLOAT_LE
                                                          : SND_PCM_FORMAT_S16_LE;
    if (snd_pcm_hw_params_set_format(o->pcm, hw, fmt) < 0) goto fail;
    unsigned rate = desc->sample_rate;
    if (snd_pcm_hw_params_set_rate_near(o->pcm, hw, &rate, NULL) < 0) goto fail;
    if (snd_pcm_hw_params_set_channels(o->pcm, hw, desc->channels) < 0) goto fail;

    snd_pcm_uframes_t buffer_size = (desc->sample_rate * 2) / 10; /* 200 мс */
    if (desc->latency_frames) buffer_size = desc->sample_rate / 10 + desc->latency_frames;
    snd_pcm_uframes_t period_time = (desc->latency_frames)
                                        ? (snd_pcm_uframes_t)(desc->latency_frames * 1000000u / desc->sample_rate)
                                        : 20000; /* 20 мс */
    snd_pcm_hw_params_set_buffer_time_near(o->pcm, hw, &buffer_size, NULL);
    if (snd_pcm_hw_params_set_period_time_near(o->pcm, hw, &period_time, NULL) < 0) goto fail;
    if (snd_pcm_hw_params(o->pcm, hw) < 0) goto fail;
    *out = o;
    return FO_OK;
fail:
    snd_pcm_close(o->pcm);
    free(o);
    return FO_DEVICE_ERROR;
}

static int alsa_render_fn(void *arg) {
    fo_output *o = (fo_output *)arg;
    size_t frames = 1024;
    size_t es = (o->desc.format == FO_PCM_FLOAT) ? sizeof(float) : sizeof(int16_t);
    void *buf = malloc(frames * o->desc.channels * es);
    if (!buf) return 1;
    while (!o->stop_req) {
        if (o->supply) {
            int64_t n = o->supply(o->supply_user, buf, frames, o->desc.format);
            if (n < 0) n = 0;
            snd_pcm_sframes_t w = snd_pcm_writei(o->pcm, buf, (snd_pcm_uframes_t)(n > 0 ? n : (snd_pcm_sframes_t)frames));
            if (w < 0) {
                if (snd_pcm_recover(o->pcm, (int)w, 0) < 0) break;
            }
        } else {
            fo_sleep_ms(10);
        }
    }
    free(buf);
    return 0;
}

static fo_status alsa_start(fo_output *o) {
    if (!o || !o->pcm) return FO_INVALID_ARG;
    if (snd_pcm_prepare(o->pcm) < 0) return FO_DEVICE_ERROR;
    o->stop_req = 0;
    return fo_thread_start(&o->thread, alsa_render_fn, o, 1);
}
static fo_status alsa_stop(fo_output *o) {
    if (!o) return FO_INVALID_ARG;
    o->stop_req = 1;
    fo_thread_join(&o->thread);
    if (o->pcm) snd_pcm_drop(o->pcm);
    return FO_OK;
}
static void alsa_close(fo_output *o) {
    if (!o) return;
    o->stop_req = 1;
    fo_thread_join(&o->thread);
    if (o->pcm) { snd_pcm_drop(o->pcm); snd_pcm_close(o->pcm); }
    free(o);
}
static int64_t alsa_write(fo_output *o, const void *data, size_t frames) {
    (void)o; (void)data; (void)frames;
    return FO_DEVICE_ERROR; /* push-модель: пише потік рендеру через supply */
}
static uint64_t alsa_queued(fo_output *o) {
    if (!o || !o->pcm) return 0;
    snd_pcm_sframes_t avail = snd_pcm_avail(o->pcm);
    return (avail < 0) ? 0 : (uint64_t)avail;
}

static const fo_output_vtable alsa_vt = {
    "alsa", alsa_open, alsa_start, alsa_stop, alsa_close, alsa_write, alsa_queued
};
const fo_output_vtable *fo_output_platform(void) { return &alsa_vt; }

void fo_output_set_supply(fo_output *o, void *fn, void *user) {
    if (!o) return;
    o->supply = (fo_supply_fn)fn;
    o->supply_user = user;
}
