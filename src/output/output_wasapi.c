/*
 * output_wasapi.c — Windows WASAPI бекенд (C-режим: явні lpVtbl виклики).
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
};

/* COM-освобождение через vtable IUnknown */
static void com_release(IUnknown *p) {
    if (p) p->lpVtbl->Release(p);
}

static fo_status wasapi_open(fo_output **out, const fo_output_desc *desc) {
    if (!out || !desc) return FO_INVALID_ARG;
    fo_output *o = (fo_output *)calloc(1, sizeof(*o));
    if (!o) return FO_OOM;
    o->desc = *desc;

    HRESULT hr = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    if (FAILED(hr) && hr != RPC_E_CHANGED_MODE) { free(o); return FO_DEVICE_ERROR; }

    IMMDeviceEnumerator *en = NULL;
    hr = CoCreateInstance(&CLSID_MMDeviceEnumerator, NULL, CLSCTX_ALL,
                          &IID_IMMDeviceEnumerator, (void **)&en);
    if (FAILED(hr)) { free(o); return FO_DEVICE_ERROR; }

    IMMDevice *dev = NULL;
    hr = en->lpVtbl->GetDefaultAudioEndpoint(en, eRender, eConsole, &dev);
    com_release((IUnknown *)en);
    if (FAILED(hr)) { free(o); return FO_DEVICE_ERROR; }
    o->device = dev;

    IAudioClient *client = NULL;
    hr = dev->lpVtbl->Activate(dev, &IID_IAudioClient, CLSCTX_ALL, NULL, (void **)&client);
    if (FAILED(hr)) { com_release((IUnknown *)dev); free(o); return FO_DEVICE_ERROR; }
    o->client = client;

    WAVEFORMATEX *mix = NULL;
    hr = client->lpVtbl->GetMixFormat(client, &mix);
    if (FAILED(hr)) { com_release((IUnknown *)client); com_release((IUnknown *)dev); free(o); return FO_DEVICE_ERROR; }
    o->mix_fmt = mix;

    DWORD share = (desc->flags & FO_FLAG_EXCLUSIVE) ? AUDCLNT_SHAREMODE_EXCLUSIVE
                                                     : AUDCLNT_SHAREMODE_SHARED;
    hr = client->lpVtbl->Initialize(client, share,
                                    AUDCLNT_STREAMFLAGS_EVENTCALLBACK | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM,
                                    100000, 0, mix, NULL);
    if (FAILED(hr) && share == AUDCLNT_SHAREMODE_EXCLUSIVE) {
        hr = client->lpVtbl->Initialize(client, AUDCLNT_SHAREMODE_SHARED,
                                        AUDCLNT_STREAMFLAGS_EVENTCALLBACK | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM,
                                        100000, 0, mix, NULL);
    }
    if (FAILED(hr)) {
        CoTaskMemFree(mix);
        com_release((IUnknown *)client); com_release((IUnknown *)dev); free(o);
        return FO_DEVICE_ERROR;
    }

    HANDLE ev = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (!ev) { com_release((IUnknown *)client); com_release((IUnknown *)dev); CoTaskMemFree(mix); free(o); return FO_DEVICE_ERROR; }
    o->event = ev;
    hr = client->lpVtbl->SetEventHandle(client, ev);
    if (FAILED(hr)) {
        CloseHandle(ev); com_release((IUnknown *)client); com_release((IUnknown *)dev); CoTaskMemFree(mix); free(o);
        return FO_DEVICE_ERROR;
    }

    IAudioRenderClient *render = NULL;
    hr = client->lpVtbl->GetService(client, &IID_IAudioRenderClient, (void **)&render);
    if (FAILED(hr)) {
        CloseHandle(ev); com_release((IUnknown *)client); com_release((IUnknown *)dev); CoTaskMemFree(mix); free(o);
        return FO_DEVICE_ERROR;
    }
    o->render = render;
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
    if (o->mix_fmt) CoTaskMemFree(o->mix_fmt);
    CoUninitialize();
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

void fo_output_set_supply(fo_output *o, void *fn, void *user) {
    if (!o) return;
    o->supply = (fo_supply_fn)fn;
    o->supply_user = user;
}
