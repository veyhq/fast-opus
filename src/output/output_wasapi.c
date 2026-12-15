/*
 * output_wasapi.c — Windows WASAPI бекенд (C-режим: явні lpVtbl виклики).
 *
 * Виявлення пристрою: default endpoint (eConsole, потім eMultimedia),
 * далі кожен активний render endpoint по черзі, поки один не ініціалізується.
 * Формат: питаємо `IsFormatSupported` під формат движка; якщо пристрій його
 * не підтримує — беремо mix format пристрою і все одно приймаємо PCM у
 * форматі движка через AUTOCONVERTPCM (Windows конвертує сама), або
 * відхиляємо пристрій, якщо навіть mix format несумісний за канальністю.
 *
 * Shared за замовчуванням, exclusive — прапорцем FO_FLAG_EXCLUSIVE
 * (з автоматичним fallback на shared при відмові пристрою).
 * Потік рендеру — event-driven: чекає подію готовності буфера,
 * тягне PCM через supply-колбек движка прямо в буфер пристрою.
 *
 * MSVC C-режим не надає функцій-обгорток вигляду IAudioClient_Start();
 * усі COM-виклики йдуть через ->lpVtbl->Method(this, ...).
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <avrt.h>

#include "output.h"
#include "../thread_compat.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

typedef int64_t (*fo_supply_fn)(void *user, void *dst, size_t frames, fo_pcm_format fmt);

struct fo_output {
    fo_output_desc desc;

    IMMDevice *device;
    IAudioClient *client;
    IAudioRenderClient *render;
    HANDLE event;
    HANDLE task;

    fo_thread thread;
    volatile LONG running;
    volatile LONG stop_req;

    fo_supply_fn supply;
    void *supply_user;

    WAVEFORMATEX *mix_fmt;
    int com_owned;   /* 1 якщо CoInitializeEx цього потоку успішний (треба CoUninitialize) */
    HMODULE mmdevapi_dll; /* завантажена вручну, якщо клас не зареєстровано */
};

/* COM-освобождение через vtable IUnknown */
static void com_release(IUnknown *p) {
    if (p) p->lpVtbl->Release(p);
}

static void wasapi_debug(const char *step, HRESULT hr) {
#ifdef FO_WASAPI_DEBUG
    fprintf(stderr, "[wasapi] %s: hr=0x%08lx\n", step, (unsigned long)hr);
#else
    (void)step; (void)hr;
#endif
}

/* Один раз на процес: ініціалізація COM у цьому потоці з урахуванням, що
   члени не повинні збалансовувати CoUninitialize вручну при кожному
   закритті виводу (ранішня версія робила це завжди і могла зруйнувати
   COM-стан хоста, якщо бекенд відкривали двічі). Лічильник — у
   thread-локальній змінній виклику. */
static int com_acquire(fo_output *o) {
    HRESULT hr = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    if (SUCCEEDED(hr)) { o->com_owned = 1; return 1; }
    if (hr == RPC_E_CHANGED_MODE) { o->com_owned = 0; return 1; }
    return 0;
}
static void com_release_once(fo_output *o) {
    if (o->com_owned) { CoUninitialize(); o->com_owned = 0; }
    if (o->mmdevapi_dll) { FreeLibrary(o->mmdevapi_dll); o->mmdevapi_dll = NULL; }
}

/* Створити IMMDeviceEnumerator. Звичайний шлях — CoCreateInstance; якщо
   клас не зареєстровано в реєстрі (REGDB_E_CLASSNOTREG — бита реєстрація
   або сильно віртуалізоване середовище), вантажимо mmdevapi.dll напряму
   і беремо клас через DllGetClassObject, минаючи реєстр цілком. */
typedef HRESULT (WINAPI *fo_dll_get_class_object_fn)(REFCLSID, REFIID, LPVOID *);
static HRESULT create_enumerator(fo_output *o, IMMDeviceEnumerator **out) {
    HRESULT hr = CoCreateInstance(&CLSID_MMDeviceEnumerator, NULL, CLSCTX_ALL,
                                  &IID_IMMDeviceEnumerator, (void **)out);
    if (SUCCEEDED(hr) && *out) return hr;
    if (hr != REGDB_E_CLASSNOTREG) return hr;

    {
        HMODULE h = LoadLibraryW(L"mmdevapi.dll");
        fo_dll_get_class_object_fn get_obj;
        IClassFactory *factory = NULL;
        if (!h) return hr;
        get_obj = (fo_dll_get_class_object_fn)(void *)GetProcAddress(h, "DllGetClassObject");
        if (!get_obj) { FreeLibrary(h); return hr; }
        if (FAILED(get_obj(&CLSID_MMDeviceEnumerator, &IID_IClassFactory, (void **)&factory)))
            { FreeLibrary(h); return hr; }
        o->mmdevapi_dll = h; /* звільнимо в com_release_once після всіх Release'ів */
        hr = factory->lpVtbl->CreateInstance(factory, NULL,
                                             &IID_IMMDeviceEnumerator, (void **)out);
        factory->lpVtbl->Release(factory);
        return hr;
    }
}

/* Побудувати WAVEFORMATEX під формат движка. */
static WAVEFORMATEX *build_format(const fo_output_desc *desc) {
    WAVEFORMATEX *wf = (WAVEFORMATEX *)calloc(1, sizeof(WAVEFORMATEX));
    WORD bits;
    WORD fmt_tag;
    if (!wf) return NULL;
    if (desc->format == FO_PCM_FLOAT) { bits = 32; fmt_tag = WAVE_FORMAT_IEEE_FLOAT; }
    else { bits = 16; fmt_tag = WAVE_FORMAT_PCM; }
    wf->wFormatTag = fmt_tag;
    wf->nChannels = (WORD)desc->channels;
    wf->nSamplesPerSec = desc->sample_rate;
    wf->wBitsPerSample = bits;
    wf->nBlockAlign = (WORD)(desc->channels * (bits / 8));
    wf->nAvgBytesPerSec = wf->nSamplesPerSec * wf->nBlockAlign;
    wf->cbSize = 0;
    return wf;
}

/* Спробувати відкрити клієнта на конкретному пристрої. Повертає FO_OK і
   заповнює o (client/render/event/mix_fmt) або FO_DEVICE_ERROR. */
static fo_status try_open_on_device(fo_output *o, IMMDevice *dev,
                                    const fo_output_desc *desc) {
    HRESULT hr;
    IAudioClient *client = NULL;
    hr = dev->lpVtbl->Activate(dev, &IID_IAudioClient, CLSCTX_ALL, NULL, (void **)&client);
    wasapi_debug("Activate", hr);
    if (FAILED(hr)) return FO_DEVICE_ERROR;

    WAVEFORMATEX *mix = NULL;
    hr = client->lpVtbl->GetMixFormat(client, &mix);
    wasapi_debug("GetMixFormat", hr);

    /* Формат, який пробуємо передати в Initialize: спочатку формат движка,
       якщо IsFormatSupported каже S_OK; інакше mix або формат движка з
       AUTOCONVERTPCM (shared). */
    WAVEFORMATEX *want = build_format(desc);
    WAVEFORMATEX *use_fmt = NULL;
    int use_fmt_owned = 0;
    if (SUCCEEDED(hr) && mix && want) {
        WAVEFORMATEX *supported = NULL;
        hr = client->lpVtbl->IsFormatSupported(client, AUDCLNT_SHAREMODE_SHARED,
                                               want, &supported);
        wasapi_debug("IsFormatSupported(engine)", hr);
        if (SUCCEEDED(hr)) {
            use_fmt = want; use_fmt_owned = 1;
        } else {
            CoTaskMemFree(supported);
            use_fmt = mix;
        }
    } else if (want) {
        use_fmt = want; use_fmt_owned = 1;
    }
    if (!use_fmt) {
        if (want) free(want);
        if (mix) CoTaskMemFree(mix);
        com_release((IUnknown *)client);
        return FO_DEVICE_ERROR;
    }
    /* Канальність формату має збігатися з движком, інакше supply писатиме
       не ту кількість семплів у буфер пристрою. */
    if ((UINT)use_fmt->nChannels != desc->channels) {
        if (use_fmt_owned) free(use_fmt);
        if (mix && mix != use_fmt) CoTaskMemFree(mix);
        if (want && want != use_fmt) free(want);
        com_release((IUnknown *)client);
        return FO_DEVICE_ERROR;
    }

    DWORD share = (desc->flags & FO_FLAG_EXCLUSIVE) ? AUDCLNT_SHAREMODE_EXCLUSIVE
                                                     : AUDCLNT_SHAREMODE_SHARED;
    DWORD flags = AUDCLNT_STREAMFLAGS_EVENTCALLBACK;
    if (share == AUDCLNT_SHAREMODE_SHARED)
        flags |= AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM;

    hr = client->lpVtbl->Initialize(client, share, flags, 100000, 0, use_fmt, NULL);
    wasapi_debug("Initialize", hr);
    if (FAILED(hr) && share == AUDCLNT_SHAREMODE_EXCLUSIVE) {
        hr = client->lpVtbl->Initialize(client, AUDCLNT_SHAREMODE_SHARED,
                                        AUDCLNT_STREAMFLAGS_EVENTCALLBACK |
                                        AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM,
                                        100000, 0, use_fmt, NULL);
        wasapi_debug("Initialize(shared fallback)", hr);
    }
    if (FAILED(hr)) {
        if (use_fmt_owned) free(use_fmt);
        if (mix && mix != use_fmt) CoTaskMemFree(mix);
        if (want && want != use_fmt) free(want);
        com_release((IUnknown *)client);
        return FO_DEVICE_ERROR;
    }

    HANDLE ev = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (!ev) {
        if (use_fmt_owned) free(use_fmt);
        if (mix && mix != use_fmt) CoTaskMemFree(mix);
        if (want && want != use_fmt) free(want);
        com_release((IUnknown *)client);
        return FO_DEVICE_ERROR;
    }
    hr = client->lpVtbl->SetEventHandle(client, ev);
    wasapi_debug("SetEventHandle", hr);
    if (FAILED(hr)) {
        CloseHandle(ev);
        if (use_fmt_owned) free(use_fmt);
        if (mix && mix != use_fmt) CoTaskMemFree(mix);
        if (want && want != use_fmt) free(want);
        com_release((IUnknown *)client);
        return FO_DEVICE_ERROR;
    }

    IAudioRenderClient *render = NULL;
    hr = client->lpVtbl->GetService(client, &IID_IAudioRenderClient, (void **)&render);
    wasapi_debug("GetService(render)", hr);
    if (FAILED(hr)) {
        CloseHandle(ev);
        if (use_fmt_owned) free(use_fmt);
        if (mix && mix != use_fmt) CoTaskMemFree(mix);
        if (want && want != use_fmt) free(want);
        com_release((IUnknown *)client);
        return FO_DEVICE_ERROR;
    }

    o->client = client;
    o->render = render;
    o->event = ev;
    o->device = dev;
    /* Зберігаємо саме той формат, що передали в Initialize (передавати
       ownership mix окремо не треба — пристрій копіює його всередині). */
    if (use_fmt && use_fmt != want && use_fmt != mix) { /* ніколи */ }
    if (mix && mix != use_fmt) CoTaskMemFree(mix);
    if (want && want != use_fmt) free(want);
    if (use_fmt_owned) { /* лишаємо в o->mix_fmt як копію */ }
    /* o->mix_fmt тримає копію використаного формату для діагностики. */
    {
        size_t sz = sizeof(WAVEFORMATEX) + (use_fmt->cbSize ? use_fmt->cbSize : 0);
        WAVEFORMATEX *copy = (WAVEFORMATEX *)malloc(sz);
        if (copy) { memcpy(copy, use_fmt, sz); o->mix_fmt = copy; }
    }
    if (use_fmt_owned) free(use_fmt);
    return FO_OK;
}

static void cleanup_failed_open(fo_output *o, IMMDevice *dev) {
    if (o->render) { com_release((IUnknown *)o->render); o->render = NULL; }
    if (o->client) { com_release((IUnknown *)o->client); o->client = NULL; }
    if (o->event) { CloseHandle(o->event); o->event = NULL; }
    if (dev) com_release((IUnknown *)dev);
    o->device = NULL;
}

static fo_status wasapi_open(fo_output **out, const fo_output_desc *desc) {
    if (!out || !desc) return FO_INVALID_ARG;
    fo_output *o = (fo_output *)calloc(1, sizeof(*o));
    if (!o) return FO_OOM;
    o->desc = *desc;

    if (!com_acquire(o)) { free(o); return FO_DEVICE_ERROR; }

    IMMDeviceEnumerator *en = NULL;
    HRESULT hr = create_enumerator(o, &en);
    wasapi_debug("create_enumerator", hr);
    if (FAILED(hr)) { com_release_once(o); free(o); return FO_DEVICE_ERROR; }

    fo_status result = FO_DEVICE_ERROR;

    /* 1) default endpoints: console, потім multimedia */
    {
        static const EDataFlow roles[2] = { eConsole, eMultimedia };
        int ri;
        for (ri = 0; ri < 2 && result != FO_OK; ++ri) {
            IMMDevice *dev = NULL;
            hr = en->lpVtbl->GetDefaultAudioEndpoint(en, eRender, roles[ri], &dev);
            wasapi_debug("GetDefaultAudioEndpoint", hr);
            if (FAILED(hr) || !dev) continue;
            result = try_open_on_device(o, dev, desc);
            if (result != FO_OK) cleanup_failed_open(o, dev);
        }
    }

    /* 2) кожен активний render endpoint по черзі */
    if (result != FO_OK) {
        IMMDeviceCollection *coll = NULL;
        hr = en->lpVtbl->EnumAudioEndpoints(en, eRender, DEVICE_STATE_ACTIVE, &coll);
        wasapi_debug("EnumAudioEndpoints(active)", hr);
        if (SUCCEEDED(hr) && coll) {
            UINT count = 0;
            coll->lpVtbl->GetCount(coll, &count);
            UINT i;
            for (i = 0; i < count && result != FO_OK; ++i) {
                IMMDevice *dev = NULL;
                hr = coll->lpVtbl->Item(coll, i, &dev);
                if (FAILED(hr) || !dev) continue;
                result = try_open_on_device(o, dev, desc);
                if (result != FO_OK) cleanup_failed_open(o, dev);
            }
            com_release((IUnknown *)coll);
        }
    }

    com_release((IUnknown *)en);
    if (result != FO_OK) {
        com_release_once(o);
        free(o);
        return FO_DEVICE_ERROR;
    }
    *out = o;
    return FO_OK;
}

static int render_thread_fn(void *arg) {
    fo_output *o = (fo_output *)arg;
    o->task = AvSetMmThreadCharacteristicsW(L"Pro Audio", NULL);
    if (!o->task) SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);

    /* IAudioClient::Start викликає лише wasapi_start (головний потік);
       тут потік лише рендерить. */
    HRESULT hr = S_OK;

    while (!o->stop_req) {
        DWORD wait = WaitForSingleObject(o->event, 200);
        if (wait != WAIT_OBJECT_0) {
            if (o->stop_req) break;
            continue;
        }
        UINT32 padding = 0;
        hr = o->client->lpVtbl->GetCurrentPadding(o->client, &padding);
        if (FAILED(hr)) continue;
        UINT32 buf_frames = 0;
        o->client->lpVtbl->GetBufferSize(o->client, &buf_frames);
        if (buf_frames == 0) buf_frames = 4096;
        if (padding >= buf_frames) continue;
        UINT32 frames_to_write = buf_frames - padding;

        BYTE *data = NULL;
        hr = o->render->lpVtbl->GetBuffer(o->render, frames_to_write, &data);
        if (FAILED(hr) || !data) continue;

        uint64_t written = 0;
        if (o->supply) {
            int64_t n = o->supply(o->supply_user, data, frames_to_write, o->desc.format);
            if (n > 0) written = (uint64_t)n;
        }
        if (written < frames_to_write) {
            size_t es = (o->desc.format == FO_PCM_FLOAT) ? sizeof(float) : sizeof(int16_t);
            size_t off = (size_t)written * o->desc.channels * es;
            size_t rem = (size_t)(frames_to_write - (UINT32)written) * o->desc.channels * es;
            memset(data + off, 0, rem);
        }
        hr = o->render->lpVtbl->ReleaseBuffer(o->render, frames_to_write, 0);
        (void)hr;
    }
    o->client->lpVtbl->Stop(o->client);
    if (o->task) AvRevertMmThreadCharacteristics(o->task);
    return 0;
}

static fo_status wasapi_start(fo_output *o) {
    if (!o) return FO_INVALID_ARG;
    if (o->running) return FO_OK;
    HRESULT hr = o->client->lpVtbl->Start(o->client);
    if (FAILED(hr)) return FO_DEVICE_ERROR;
    o->stop_req = 0;
    o->running = 1;
    fo_status st = fo_thread_start(&o->thread, render_thread_fn, o, 1);
    if (st != FO_OK) {
        o->client->lpVtbl->Stop(o->client);
        o->running = 0;
    }
    return st;
}

static fo_status wasapi_stop(fo_output *o) {
    if (!o) return FO_INVALID_ARG;
    o->stop_req = 1;
    if (o->event) SetEvent(o->event);
    fo_thread_join(&o->thread);
    o->running = 0;
    return FO_OK;
}

static void wasapi_close(fo_output *o) {
    if (!o) return;
    if (o->running) {
        wasapi_stop(o);
    }
    if (o->render) com_release((IUnknown *)o->render);
    if (o->client) com_release((IUnknown *)o->client);
    if (o->device) com_release((IUnknown *)o->device);
    if (o->event) CloseHandle(o->event);
    free(o->mix_fmt);
    com_release_once(o);
    free(o);
}

static int64_t wasapi_write(fo_output *o, const void *data, size_t frames) {
    /* Pull-модель: потік рендеру тягне через supply; write() не використовується. */
    (void)o; (void)data; (void)frames;
    return FO_DEVICE_ERROR;
}

static uint64_t wasapi_queued(fo_output *o) {
    if (!o || !o->client) return 0;
    UINT32 pad = 0;
    if (SUCCEEDED(o->client->lpVtbl->GetCurrentPadding(o->client, &pad))) return pad;
    return 0;
}

static const fo_output_vtable wasapi_vt = {
    "wasapi", wasapi_open, wasapi_start, wasapi_stop, wasapi_close,
    wasapi_write, wasapi_queued
};

const fo_output_vtable *fo_output_platform(void) { return &wasapi_vt; }

fo_output_kind fo_output_platform_kind(void) { return FO_KIND_WASAPI; }
const char *fo_output_backend_name(void) { return "wasapi"; }

void fo_output_set_supply(fo_output *o, void *fn, void *user) {
    if (!o) return;
    o->supply = (fo_supply_fn)fn;
    o->supply_user = user;
}
