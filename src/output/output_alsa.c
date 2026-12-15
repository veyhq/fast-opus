/*
 * output_alsa.c — Linux ALSA бекенд (push-модель, foreground supply-цикл).
 *
 * Виявлення пристрою: кандидати по черзі — "default", "pipewire", "pulse",
 * потім device hints системи (snd_device_name_hint), поки один не
 * відкриється й не прийме hw-params. Це працює і поверх PipeWire/PulseAudio
 * плагінів, і на голому ALSA.
 *
 * snd_pcm_writei блокується сам; тому separate-поток рендеру тягне PCM
 * з движка через supply-колбек і пише у пристрій періодами.
 * Компіляція — тільки Linux (CMake; -lasound).
 */
#include "output.h"
#include "../thread_compat.h"
#include <alsa/asoundlib.h>
#include <alloca.h> /* snd_pcm_hw_params_alloca на glibc */
#include <stdlib.h>
#include <string.h>


struct fo_output {
    snd_pcm_t *pcm;
    fo_output_desc desc;
    fo_supply_fn supply;
    void *supply_user;
    fo_thread thread;
    volatile int stop_req;
    char device_name[64];
};

static int try_configure(snd_pcm_t *pcm, const fo_output_desc *desc, unsigned *rate_out) {
    snd_pcm_hw_params_t *hw;
    snd_pcm_hw_params_alloca(&hw);
    if (snd_pcm_hw_params_any(pcm, hw) < 0) return -1;
    if (snd_pcm_hw_params_set_access(pcm, hw, SND_PCM_ACCESS_RW_INTERLEAVED) < 0) return -1;
    snd_pcm_format_t fmt = (desc->format == FO_PCM_FLOAT) ? SND_PCM_FORMAT_FLOAT_LE
                                                          : SND_PCM_FORMAT_S16_LE;
    if (snd_pcm_hw_params_set_format(pcm, hw, fmt) < 0) return -1;
    unsigned rate = desc->sample_rate;
    if (snd_pcm_hw_params_set_rate_near(pcm, hw, &rate, NULL) < 0) return -1;
    if (snd_pcm_hw_params_set_channels(pcm, hw, desc->channels) < 0) return -1;

    /* ALSA *_time_near очікують unsigned int* (мікросекунди окремо для
       buffer/period); snd_pcm_uframes_t* тут — типова помилка бекенду. */
    unsigned int buffer_us = (desc->sample_rate * 2) / 10 * 1000000u / desc->sample_rate; /* 200 мс */
    if (desc->latency_frames)
        buffer_us = 100000u + desc->latency_frames * 1000000u / desc->sample_rate;
    unsigned int period_us = (desc->latency_frames)
                                 ? desc->latency_frames * 1000000u / desc->sample_rate
                                 : 20000u; /* 20 мс */
    snd_pcm_hw_params_set_buffer_time_near(pcm, hw, &buffer_us, NULL);
    if (snd_pcm_hw_params_set_period_time_near(pcm, hw, &period_us, NULL) < 0) return -1;
    if (snd_pcm_hw_params(pcm, hw) < 0) return -1;
    if (rate_out) *rate_out = rate;
    return 0;
}

static fo_status try_open_name(fo_output *o, const char *name, const fo_output_desc *desc) {
    snd_pcm_t *pcm = NULL;
    unsigned rate = 0;
    if (snd_pcm_open(&pcm, name, SND_PCM_STREAM_PLAYBACK, 0) < 0) return FO_DEVICE_ERROR;
    if (try_configure(pcm, desc, &rate) < 0) {
        snd_pcm_close(pcm);
        return FO_DEVICE_ERROR;
    }
    o->pcm = pcm;
    strncpy(o->device_name, name, sizeof(o->device_name) - 1);
    o->device_name[sizeof(o->device_name) - 1] = '\0';
    /* Фактичну частоту пристрою не підмінюємо в desc: движок уже
       ресемплить під desc->sample_rate; найближче ALSA-значення збігається
       для всіх реальних пристроїв (44100/48000). */
    return FO_OK;
}

static fo_status alsa_open(fo_output **out, const fo_output_desc *desc) {
    if (!out || !desc) return FO_INVALID_ARG;
    fo_output *o = (fo_output *)calloc(1, sizeof(*o));
    if (!o) return FO_OOM;
    o->desc = *desc;

    static const char *const candidates[] = { "default", "pipewire", "pulse" };
    size_t i;
    for (i = 0; i < sizeof(candidates) / sizeof(candidates[0]); ++i) {
        if (try_open_name(o, candidates[i], desc) == FO_OK) { *out = o; return FO_OK; }
    }

    /* hints системи: кожен playback-пристрій по черзі */
    {
        void **hints = NULL;
        if (snd_device_name_hint(-1, "pcm", &hints) == 0 && hints) {
            void **h;
            for (h = hints; *h; ++h) {
                const char *nm = snd_device_name_get_hint(*h, "NAME");
                if (nm && try_open_name(o, nm, desc) == FO_OK) {
                    snd_device_name_free_hint(hints);
                    *out = o;
                    return FO_OK;
                }
            }
            snd_device_name_free_hint(hints);
        }
    }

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

/* Кандидати + hints системи: id = ALSA name, name = NAME hint або id. */
static uint32_t alsa_list_devices(fo_device_info *devs, uint32_t cap) {
    if (!devs || cap == 0) return 0;
    uint32_t n = 0;
    static const char *const cands[] = { "default", "pipewire", "pulse" };
    size_t i;
    for (i = 0; i < sizeof(cands) / sizeof(cands[0]) && n < cap; ++i) {
        snd_pcm_t *pcm = NULL;
        if (snd_pcm_open(&pcm, cands[i], SND_PCM_STREAM_PLAYBACK, SND_PCM_NONBLOCK) == 0 && pcm) {
            fo_device_info *di = &devs[n++];
            memset(di, 0, sizeof(*di));
            strncpy(di->id, cands[i], sizeof(di->id) - 1);
            strncpy(di->name, cands[i], sizeof(di->name) - 1);
            di->is_default = (i == 0) ? 1 : 0;
            snd_pcm_close(pcm);
        }
    }
    {
        void **hints = NULL;
        if (snd_device_name_hint(-1, "pcm", &hints) == 0 && hints) {
            void **h;
            for (h = hints; *h && n < cap; ++h) {
                const char *nm = snd_device_name_get_hint(*h, "NAME");
                if (!nm) continue;
                uint32_t j; int dup = 0;
                for (j = 0; j < n; ++j) if (strcmp(devs[j].id, nm) == 0) dup = 1;
                if (dup) continue;
                snd_pcm_t *pcm = NULL;
                if (snd_pcm_open(&pcm, nm, SND_PCM_STREAM_PLAYBACK, SND_PCM_NONBLOCK) < 0 || !pcm)
                    continue;
                fo_device_info *di = &devs[n++];
                memset(di, 0, sizeof(*di));
                strncpy(di->id, nm, sizeof(di->id) - 1);
                const char *io = snd_device_name_get_hint(*h, "IOID");
                if (io && strcmp(io, "Output") != 0 && strcmp(io, "Both") != 0) { n--; }
                else {
                    strncpy(di->name, nm, sizeof(di->name) - 1);
                }
                snd_pcm_close(pcm);
            }
            snd_device_name_free_hint(hints);
        }
    }
    return n;
}

static const fo_output_vtable alsa_vt = {
    "alsa", alsa_open, alsa_start, alsa_stop, alsa_close, alsa_write, alsa_queued,
    alsa_list_devices
};
const fo_output_vtable *fo_output_platform(void) { return &alsa_vt; }

fo_output_kind fo_output_platform_kind(void) { return FO_KIND_ALSA; }
const char *fo_output_backend_name(void) { return "alsa"; }

void fo_output_set_supply(fo_output *o, fo_supply_fn fn, void *user) {
    if (!o) return;
    o->supply = fn;
    o->supply_user = user;
}
