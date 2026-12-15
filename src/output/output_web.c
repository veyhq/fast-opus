/*
 * output_web.c — Web (Emscripten) бекенд: WebAudio через JS-міст.
 *
 * Браузер не дає C доступу до AudioContext напряму, тож тут мінімальний
 * JS-шар (EM_ASM) створює AudioContext + ScriptProcessorNode; колбек
 * процесора з боку JS викликає наш C `fo_web_pull` через EM_ASM_INT, а він
 * тягне PCM через supply-колбек движка в буфері у форматі пристрою.
 *
 * Контракт із JS (єдиний вхід):
 *   fo_web_pull(handle, dst_ptr, frames) — заповнити dst_ptr[0..frames*ch)
 *   damу движка у форматі FO_PCM_FLOAT (WebAudio завжди float32).
 * JS виділяє dst через Module._malloc і читає HEAPF32 за цією адресою.
 *
 * Виявлення пристрою: AudioContext сам обирає default output браузера
 * (setSinkId — за межами базового контракту).
 *
 * Компіляція — тільки Emscripten (CMake, тулчейн emscripten). Потребує
 * EXPORTED_FUNCTIONS=_fo_web_pull,_malloc,_free у лінк-флагах споживача.
 */
#include "output.h"
#include <emscripten/emscripten.h>
#include <stdlib.h>
#include <string.h>

typedef int64_t (*fo_supply_fn)(void *user, void *dst, size_t frames, fo_pcm_format fmt);

struct fo_output {
    fo_output_desc desc;
    fo_supply_fn supply;
    void *supply_user;
    int started;
};

/* JS викликає це з onaudioprocess: заповнити float-буфер у WASM-пам'яті. */
EMSCRIPTEN_KEEPALIVE void fo_web_pull(void *handle, float *dst, int frames) {
    fo_output *o = (fo_output *)handle;
    if (!o || !dst || frames <= 0) return;
    if (!o->supply) {
        memset(dst, 0, (size_t)frames * (size_t)o->desc.channels * sizeof(float));
        return;
    }
    /* WebAudio завжди float32: якщо движок налаштовано на s16, supply пише
       s16 у той самий буфер — тому Web-бекенд вимагає float-конфіг движка.
       (fast_opus із cfg.format==FO_PCM_S16 сюди не викличе data callback
       із цією гарантією; хост для Web має ставити float.) */
    int64_t n = o->supply(o->supply_user, dst, (size_t)frames, FO_PCM_FLOAT);
    if (n < frames) {
        size_t got = (n > 0) ? (size_t)n : 0;
        memset(dst + got * (size_t)o->desc.channels, 0,
               (size_t)(frames - (int)got) * (size_t)o->desc.channels * sizeof(float));
    }
}

static fo_status web_open(fo_output **out, const fo_output_desc *desc) {
    if (!out || !desc) return FO_INVALID_ARG;
    fo_output *o = (fo_output *)calloc(1, sizeof(*o));
    if (!o) return FO_OOM;
    o->desc = *desc;

    EM_ASM({
        var ctx = window.__foCtx;
        if (!ctx) {
            ctx = new (window.AudioContext || window.webkitAudioContext)();
            window.__foCtx = ctx;
            window.__foNodes = {};
        }
        var id = $0;
        var channels = $1;
        if (!window.__foNodes[id]) {
            var proc = ctx.createScriptProcessor(4096, channels, channels);
            proc.onaudioprocess = function(e) {
                var n = 4096;
                var bytes = n * channels * 4;
                var ptr = Module._malloc(bytes);
                if (!ptr) return;
                Module._fo_web_pull(id, ptr, n);
                var f32 = new Float32Array(Module.HEAPF32.buffer, ptr, n * channels);
                var ch0 = e.outputBuffer.getChannelData(0);
                var ch1 = channels > 1 ? e.outputBuffer.getChannelData(1) : null;
                var i;
                for (i = 0; i < n; ++i) {
                    ch0[i] = f32[i * channels];
                    if (ch1) ch1[i] = f32[i * channels + 1];
                }
                Module._free(ptr);
            };
            proc.connect(ctx.destination);
            window.__foNodes[id] = proc;
        }
        if (ctx.state === 'suspended') ctx.resume();
    }, (int)(size_t)o, (int)desc->channels);

    *out = o;
    return FO_OK;
}

static fo_status web_start(fo_output *o) {
    if (!o) return FO_INVALID_ARG;
    if (o->started) return FO_OK;
    EM_ASM({ if (window.__foCtx && window.__foCtx.state === 'suspended') window.__foCtx.resume(); });
    o->started = 1;
    return FO_OK;
}
static fo_status web_stop(fo_output *o) {
    if (!o) return FO_INVALID_ARG;
    EM_ASM({
        var n = window.__foNodes && window.__foNodes[$0];
        if (n) { try { n.disconnect(); } catch(e) {} delete window.__foNodes[$0]; }
    }, (int)(size_t)o);
    o->started = 0;
    return FO_OK;
}
static void web_close(fo_output *o) {
    if (!o) return;
    web_stop(o);
    free(o);
}
static int64_t web_write(fo_output *o, const void *data, size_t frames) {
    (void)o; (void)data; (void)frames;
    return FO_DEVICE_ERROR; /* pull-модель через ScriptProcessor */
}
static uint64_t web_queued(fo_output *o) {
    (void)o;
    return 0;
}

static const fo_output_vtable web_vt = {
    "web", web_open, web_start, web_stop, web_close, web_write, web_queued
};
const fo_output_vtable *fo_output_platform(void) { return &web_vt; }

fo_output_kind fo_output_platform_kind(void) { return FO_KIND_WEB; }
const char *fo_output_backend_name(void) { return "web"; }

void fo_output_set_supply(fo_output *o, void *fn, void *user) {
    if (!o) return;
    o->supply = (fo_supply_fn)fn;
    o->supply_user = user;
}
