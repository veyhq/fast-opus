/*
 * output_web.c — Web (Emscripten) бекенд: WebAudio через JS-міст.
 *
 * Основний шлях — AudioWorklet (сучасний, рендер на окремому потоці);
 * ScriptProcessor — fallback для старих браузерів без audioWorklet.
 * Обидва тягнуть PCM через C `fo_web_pull(handle, dst, frames)`.
 *
 * Контракт із JS: fo_web_pull(handle, dst_ptr, frames) заповнює
 * dst_ptr[0..frames*channels) float32 движка; JS виділяє через
 * Module._malloc і читає HEAPF32. WebAudio завжди float32, тому
 * хост для Web має ставити cfg.format == FO_PCM_FLOAT.
 *
 * Компіляція — тільки Emscripten. Потребує
 * EXPORTED_FUNCTIONS=_fo_web_pull,_malloc,_free у споживача
 * (CMake бібліотеки виставляє їх сам для цілі fastopus).
 */
#include "output.h"
#include <emscripten/emscripten.h>
#include <stdlib.h>
#include <string.h>

struct fo_output {
    fo_output_desc desc;
    fo_supply_fn supply;
    void *supply_user;
    int started;
    int use_worklet;
};

/* JS викликає це з рендер-колбека: заповнити float-буфер у WASM-пам'яті. */
EMSCRIPTEN_KEEPALIVE void fo_web_pull(void *handle, float *dst, int frames) {
    fo_output *o = (fo_output *)handle;
    if (!o || !dst || frames <= 0) return;
    if (!o->supply) {
        memset(dst, 0, (size_t)frames * (size_t)o->desc.channels * sizeof(float));
        return;
    }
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

    o->use_worklet = EM_ASM_INT({
        var id = $0, channels = $1;
        var ctx = window.__foCtx;
        if (!ctx) {
            ctx = new (window.AudioContext || window.webkitAudioContext)();
            window.__foCtx = ctx;
            window.__foNodes = {};
        }
        if (ctx.state === 'suspended') ctx.resume();
        if (window.__foNodes[id]) return window.__foWorkletOk ? 1 : 0;

        var makeProcessor = function(ch) {
            var proc;
            if (ctx.audioWorklet && window.__foWorkletOk) return null;
            proc = ctx.createScriptProcessor(4096, ch, ch);
            proc.onaudioprocess = function(e) {
                var n = 4096, bytes = n * ch * 4;
                var ptr = Module._malloc(bytes);
                if (!ptr) return;
                Module._fo_web_pull(id, ptr, n);
                var f32 = new Float32Array(Module.HEAPF32.buffer, ptr, n * ch);
                var c0 = e.outputBuffer.getChannelData(0);
                var c1 = ch > 1 ? e.outputBuffer.getChannelData(1) : null;
                for (var i = 0; i < n; ++i) {
                    c0[i] = f32[i * ch];
                    if (c1) c1[i] = f32[i * ch + 1];
                }
                Module._free(ptr);
            };
            proc.connect(ctx.destination);
            return proc;
        };

        if (ctx.audioWorklet && !window.__foWorkletOk) {
            var src = "class FOPull extends AudioWorkletProcessor{process(i,o){var ch=o.numberOfChannels;var n=o.length;var bytes=n*ch*4;var ptr=Module._malloc(bytes);if(!ptr)return true;Module._fo_web_pull(" + id + ",ptr,n);var f32=new Float32Array(Module.HEAPF32.buffer,ptr,n*ch);for(var c=0;c<ch;c++){var d=o[c];for(var i=0;i<n;i++)d[i]=f32[i*ch+c];}Module._free(ptr);return true;}}registerProcessor('fo-pull',FOPull);";
            var url = URL.createObjectURL(new Blob([src], {type: 'application/javascript'}));
            ctx.audioWorklet.addModule(url).then(function() {
                var node = new AudioWorkletNode(ctx, 'fo-pull', {numberOfInputs: 0, numberOfOutputs: channels});
                node.connect(ctx.destination);
                window.__foNodes[id] = node;
                window.__foWorkletOk = true;
            }).catch(function() {
                window.__foNodes[id] = makeProcessor(channels);
                window.__foWorkletOk = false;
            });
            return 1;
        }
        var p = makeProcessor(channels);
        if (p) window.__foNodes[id] = p;
        return window.__foWorkletOk ? 1 : 0;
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
    return FO_DEVICE_ERROR; /* pull-модель через ворклет/процесор */
}
static uint64_t web_queued(fo_output *o) {
    (void)o;
    return 0;
}

static const fo_output_vtable web_vt = {
    "web", web_open, web_start, web_stop, web_close, web_write, web_queued, NULL
};
const fo_output_vtable *fo_output_platform(void) { return &web_vt; }

fo_output_kind fo_output_platform_kind(void) { return FO_KIND_WEB; }
const char *fo_output_backend_name(void) { return "web"; }

void fo_output_set_supply(fo_output *o, fo_supply_fn fn, void *user) {
    if (!o) return;
    o->supply = fn;
    o->supply_user = user;
}
