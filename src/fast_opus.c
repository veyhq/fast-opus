/*
 * fast_opus.c — реалізація публічного C ABI (див. include/fast_opus.h).
 *
 * Усі публічні функції валідують вказівники, повертають коди помилок
 * і ніколи не падають. Контрольні операції плеєра серіалізуються м'ютексом;
 * гарячий шлях (supply/read) працює без нього на атоміках.
 */
#include "fast_opus.h"
#include "engine.h"
#include "output/output.h"
#include <string.h>
#include <stdlib.h>
#include <stdio.h>

static fo_engine *cast(void *h) { return (fo_engine *)h; }

/* ------------------------------------------------------------- lifetime */
/*
 * Створення движка: `fo_create(&eng, &cfg)` ... `fo_destroy(eng)`.
 */
FO_API fo_status fo_create(void **handle_out, const fo_config *cfg_in) {
    if (!handle_out) return FO_INVALID_ARG;
    fo_engine *e = NULL;
    fo_status st = fo_engine_create(&e, cfg_in);
    if (st != FO_OK) return st;
    *handle_out = e;
    return FO_OK;
}

FO_API void fo_destroy(void *engine_handle) {
    fo_engine_destroy(cast(engine_handle));
}

/* ----------------------------------------------------- low-level push/pull */
fo_status fo_push_opus_packet(void *engine_handle,
                              const uint8_t *data, size_t len) {
    fo_engine *e = cast(engine_handle);
    if (!e || !data || len == 0) return FO_INVALID_ARG;
    extern int64_t fo_engine_push_packet_internal(fo_engine *e,
                                                  const uint8_t *pkt, size_t len);
    return (fo_status)fo_engine_push_packet_internal(e, data, len);
}

/*
 * PLC-шлях: той самий upmix, об'єм і fade, що й decode_and_enqueue.
 * PLC-синтез із libopus не гарантує гладких стиків; лінійний fade-out до
 * нуля на останніх 5 мс кадру прибирає клацання при втраті пакетів.
 */
/* Volume + fade одним проходом (workflow SAFE): перші frames-fade —
   лише volume, останні fade — volume, домножене на лінійний спад. */
static void apply_volume_fade_pcm(int vol_q15, void *data, fo_pcm_format fmt,
                                  uint32_t channels, size_t frames,
                                  size_t fade_frames)
{
    size_t i, start;
    if (frames == 0) return;
    if (fade_frames > frames) fade_frames = frames;
    start = frames - fade_frames;
    if (fmt == FO_PCM_FLOAT) {
        float *p = (float *)data;
        float g = (float)vol_q15 / 32768.0f;
        for (i = 0; i < start; ++i) {
            uint32_t c;
            for (c = 0; c < channels; ++c) p[i * channels + c] *= g;
        }
        for (i = start; i < frames; ++i) {
            float fg = g * (1.0f - (float)(i - start) / (float)fade_frames);
            uint32_t c;
            for (c = 0; c < channels; ++c) p[i * channels + c] *= fg;
        }
    } else {
        int16_t *p = (int16_t *)data;
        for (i = 0; i < start; ++i) {
            uint32_t c;
            for (c = 0; c < channels; ++c) {
                int v = (int)p[i * channels + c] * vol_q15 / 32768;
                if (v > 32767) v = 32767;
                if (v < -32768) v = -32768;
                p[i * channels + c] = (int16_t)v;
            }
        }
        for (i = start; i < frames; ++i) {
            int fade_q15 = 32768 - (int)(((uint64_t)(i - start) * 32768u) / fade_frames);
            int eff = vol_q15 * fade_q15 / 32768;
            uint32_t c;
            for (c = 0; c < channels; ++c) {
                int v = (int)p[i * channels + c] * eff / 32768;
                p[i * channels + c] = (int16_t)v;
            }
        }
    }
}

fo_status fo_decode_plc(void *engine_handle, uint32_t frame_size) {
    fo_engine *e = cast(engine_handle);
    if (!e) return FO_INVALID_ARG;
    if (!e->decoder_ready) return FO_NOT_OPEN;
    fo_pcm_format dec_fmt = (e->cfg.target_sample_rate == 48000 && e->cfg.format == FO_PCM_S16)
                            ? FO_PCM_S16 : FO_PCM_FLOAT;
    /* PLC прямо в ring_work за збігу каналів; інакше tmp + upmix */
    int same_ch = (e->stream_channels == e->work_channels);
    void *dec_out = same_ch ? e->ring_work
                            : (dec_fmt == FO_PCM_FLOAT ? (void *)e->tmp_f32 : (void *)e->tmp_s16);
    int64_t n = fo_decoder_plc(&e->decoder, dec_out, frame_size, dec_fmt);
    if (n < 0) return (fo_status)n;
    FO_ATOMIC_FETCH_ADD_U64(&e->st_plc, (uint64_t)n);
    apply_volume_fade_pcm(FO_ATOMIC_LOAD_INT(&e->volume_q15), dec_out, dec_fmt,
                          e->stream_channels, (size_t)n, 240 /* 5 мс */);
    if (e->cfg.target_sample_rate != 48000) {
        if (!same_ch)
            fo_engine_upmix_block(e, dec_out, dec_fmt, (size_t)n, e->ring_work);
        int64_t produced = fo_resampler_process(
            &e->resampler, e->ring_work, (size_t)n, dec_fmt,
            e->ring_work_resample_buf, e->ring_work_resample_cap_frames, e->cfg.format);
        if (produced < 0) return (fo_status)produced;
        uint64_t w = fo_ring_write(&e->ring, e->ring_work_resample_buf, (uint64_t)produced);
        (void)w;
    } else {
        const void *ring_src = dec_out;
        if (!same_ch) {
            fo_engine_upmix_block(e, dec_out, dec_fmt, (size_t)n, e->ring_work);
            ring_src = e->ring_work;
        }
        uint64_t w = fo_ring_write(&e->ring, ring_src, (uint64_t)n);
        (void)w;
    }
    return FO_OK;
}

int64_t fo_read_pcm(void *engine_handle, void *data, size_t max_frames) {
    fo_engine *e = cast(engine_handle);
    if (!e) return FO_INVALID_ARG;
    if ((e->cfg.flags & FO_FLAG_DECODE_THREAD) == 0 && !FO_ATOMIC_LOAD_INT(&e->eof) && e->opened) {
        int guard = 0;
        fo_mutex_lock(&e->mutex);
        /* Декодуємо лише коли в кільці є місце на цілий пакет: інакше
           частковий запис на межі кільця губить хвіст пакета, а фаза
           ресемплера вже просунута — для 44.1k це було −6.6% кадрів. */
        while (fo_ring_available_write(&e->ring) >= 5760 && guard++ < 64) {
            int64_t r = fo_engine_pull_one_packet(e);
            if (FO_ATOMIC_LOAD_INT(&e->eof)) break; /* EOF демюксера (pull повертає FO_OK==0 і при успіху) */
            if (r == FO_BAD_PACKET) continue;
            if (r < 0) break;
        }
        fo_mutex_unlock(&e->mutex);
    }
    if (!data) return (int64_t)fo_ring_available_read(&e->ring);
    uint64_t got = fo_ring_read(&e->ring, data, max_frames);
    if (got == 0) {
        /* Справжній кінець потоку відрізняємо від тимчасової порожнечі:
           інакше хост крутиться вічно, читаючи UNDERFLOW на тиші. */
        if (FO_ATOMIC_LOAD_INT(&e->eof)) return FO_EOF;
        return FO_UNDERFLOW;
    }
    FO_ATOMIC_FETCH_ADD_U64(&e->st_frames_out, got);
    FO_ATOMIC_FETCH_ADD_U64(&e->total_played_frames, got);
    return (int64_t)got;
}

fo_status fo_get_stats(void *engine_handle, fo_stats *out) {
    fo_engine *e = cast(engine_handle);
    if (!e || !out) return FO_INVALID_ARG;
    memset(out, 0, sizeof(*out));
    out->packets_decoded = FO_ATOMIC_LOAD_U64(&e->st_decoded);
    out->packets_dropped = FO_ATOMIC_LOAD_U64(&e->st_dropped);
    out->plc_frames = FO_ATOMIC_LOAD_U64(&e->st_plc);
    out->underrun_events = FO_ATOMIC_LOAD_U64(&e->st_underrun);
    out->frames_output = FO_ATOMIC_LOAD_U64(&e->st_frames_out);
    out->samples_dropped = FO_ATOMIC_LOAD_U64(&e->st_samples_dropped);
    return FO_OK;
}

double fo_get_position_seconds(void *engine_handle) {
    fo_engine *e = cast(engine_handle);
    if (!e) return -1.0;
    uint64_t played = FO_ATOMIC_LOAD_U64(&e->total_played_frames);
    uint32_t rate = e->cfg.target_sample_rate ? e->cfg.target_sample_rate : 48000;
    return (double)played / (double)rate;
}

double fo_get_duration_seconds(void *engine_handle) {
    fo_engine *e = cast(engine_handle);
    if (!e) return -1.0;
    if (e->duration_seconds >= 0) return e->duration_seconds;
    /* запасний шлях: декодовані кадри як нижня оцінка */
    uint64_t dec = FO_ATOMIC_LOAD_U64(&e->total_decoded_frames);
    if (dec == 0) return -1.0;
    return (double)dec / 48000.0;
}

/* ------------------------------------------------------------- opening */
fo_status fo_open_file(void *engine_handle, const char *path) {
    fo_engine *e = cast(engine_handle);
    if (!e || !path) return FO_INVALID_ARG;
    FILE *f = fopen(path, "rb");
    if (!f) return FO_NOT_OPEN;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return FO_NOT_OPEN; }
    long sz = ftell(f);
    if (sz < 0) { fclose(f); return FO_NOT_OPEN; }
    if (fseek(f, 0, SEEK_SET) != 0) { fclose(f); return FO_NOT_OPEN; }
    uint8_t *buf = (uint8_t *)malloc((size_t)sz > 0 ? (size_t)sz : 1);
    if (!buf) { fclose(f); return FO_OOM; }
    if (sz > 0 && fread(buf, 1, (size_t)sz, f) != (size_t)sz) {
        free(buf); fclose(f); return FO_NOT_OPEN;
    }
    fclose(f);
    e->file_buf = buf;
    e->file_size = (size_t)sz;
    return fo_engine_open_memory(e, buf, (size_t)sz);
}

fo_status fo_open_memory(void *engine_handle,
                         const uint8_t *data, size_t len) {
    fo_engine *e = cast(engine_handle);
    if (!e || !data) return FO_INVALID_ARG;
    return fo_engine_open_memory(e, data, len);
}

fo_status fo_open_source(void *engine_handle, const fo_source *src) {
    fo_engine *e = cast(engine_handle);
    if (!e || !src) return FO_INVALID_ARG;
    return fo_engine_open_source(e, src);
}

fo_status fo_enqueue_file(void *engine_handle, const char *path) {
    fo_engine *e = cast(engine_handle);
    if (!e || !path) return FO_INVALID_ARG;
    if (!e->opened) return FO_NOT_OPEN;
    size_t len = strlen(path);
    char *copy = (char *)(e->alloc.alloc ? e->alloc.alloc(len + 1, e->alloc.user)
                                         : malloc(len + 1));
    if (!copy) return FO_OOM;
    memcpy(copy, path, len + 1);
    if (e->next_path) {
        if (e->alloc.free) e->alloc.free(e->next_path, e->alloc.user);
        else free(e->next_path);
    }
    e->next_path = copy;
    e->next_path_len = len;
    return FO_OK;
}

/* Gapless advance: відкрити наступний файл замість поточного на EOF.
   Викликається з pull-шляху під м'ютексом; сама читає файл через
   fo_open_file-логіку напряму (без повторного захоплення м'ютекса). */
fo_status fo_gapless_advance(fo_engine *e) {
    char *path = e->next_path;
    e->next_path = NULL;
    e->next_path_len = 0;
    if (!path) return FO_NOT_OPEN;
    FILE *f = fopen(path, "rb");
    if (!f) { free(path); return FO_NOT_OPEN; }
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); free(path); return FO_NOT_OPEN; }
    long sz = ftell(f);
    if (sz < 0 || fseek(f, 0, SEEK_SET) != 0) { fclose(f); free(path); return FO_NOT_OPEN; }
    uint8_t *buf = (uint8_t *)(e->alloc.alloc ? e->alloc.alloc((size_t)sz > 0 ? (size_t)sz : 1, e->alloc.user)
                                              : malloc((size_t)sz > 0 ? (size_t)sz : 1));
    if (!buf) { fclose(f); free(path); return FO_OOM; }
    if (sz > 0 && fread(buf, 1, (size_t)sz, f) != (size_t)sz) {
        if (e->alloc.free) e->alloc.free(buf, e->alloc.user); else free(buf);
        fclose(f); free(path); return FO_NOT_OPEN;
    }
    fclose(f);
    free(path);
    if (e->file_buf) {
        if (e->alloc.free) e->alloc.free(e->file_buf, e->alloc.user);
        else free(e->file_buf);
    }
    e->file_buf = buf;
    e->file_size = (size_t)sz;
    return fo_engine_open_memory(e, buf, (size_t)sz);
}

fo_status fo_close_source(void *engine_handle) {
    fo_engine *e = cast(engine_handle);
    if (!e) return FO_INVALID_ARG;
    if (e->io.use_src && e->io.src.close) {
        e->io.src.close(e->io.src.user);
        uint8_t *saved_buf = e->io.buf;
        size_t saved_cap = e->io.buf_cap;
        fo_allocator saved_alloc = e->io.alloc;
        memset(&e->io, 0, sizeof(e->io));
        e->io.buf = saved_buf;
        e->io.buf_cap = saved_cap;
        e->io.alloc = saved_alloc;
    }
    if (e->file_buf) {
        if (e->alloc.free) e->alloc.free(e->file_buf, e->alloc.user);
        else free(e->file_buf);
        e->file_buf = NULL;
        e->file_size = 0;
    }
    e->opened = 0;
    return FO_OK;
}

/* ------------------------------------------------------------- transport */
static fo_status ensure_output(fo_engine *e) {
    if (e->output) return FO_OK;
    const fo_output_vtable *vt = fo_output_platform();
    if (!vt || !vt->open) return FO_UNSUPPORTED;
    fo_output_desc desc;
    memset(&desc, 0, sizeof(desc));
    desc.channels = e->cfg.channels;
    desc.sample_rate = e->cfg.target_sample_rate;
    desc.format = e->cfg.format;
    desc.latency_frames = 0;
    desc.flags = e->cfg.flags & FO_FLAG_EXCLUSIVE;
    fo_status st = vt->open(&e->output, &desc);
    return st;
}

fo_status fo_play(void *engine_handle) {
    fo_engine *e = cast(engine_handle);
    if (!e) return FO_INVALID_ARG;
    fo_mutex_lock(&e->mutex);
    fo_status st = ensure_output(e);
    if (st != FO_OK) { fo_mutex_unlock(&e->mutex); return st; }

    /* Рестарт після EOF/stop: перемотування на початок джерела, інакше
       supply назавжди бачить eof=1 і пише тишу. fo_seek_seconds сам бере
       м'ютекс — тому відпускаємо тут і викликаємо внутрішню логіку нижче
       через повторний захват після seek'у. */
    if (e->opened && FO_ATOMIC_LOAD_INT(&e->eof) &&
        FO_ATOMIC_LOAD_INT(&e->state) == FO_STATE_ENDED) {
        fo_mutex_unlock(&e->mutex);
        st = fo_seek_seconds(engine_handle, 0.0);
        if (st != FO_OK) return st;
        fo_mutex_lock(&e->mutex);
        st = ensure_output(e);
        if (st != FO_OK) { fo_mutex_unlock(&e->mutex); return st; }
    }

    const fo_output_vtable *vt = fo_output_platform();
    /* supply завжди float/int за конфігом; реєструємо колбек для бекенду */
    fo_output_set_supply(e->output, &fo_engine_supply, e);

    /* Передзаповнення кільця до старту пристрою: інакше перші буфери
       грають тишу й одразу лічать underrun. Без decode-потоку supply
       додатково тягне сам, але стартовий запас прибирає ривки. */
    if (e->opened && !FO_ATOMIC_LOAD_INT(&e->eof)) {
        int guard = 0;
        while (fo_ring_available_write(&e->ring) >= 5760 && guard++ < 256) {
            int64_t r = fo_engine_pull_one_packet(e);
            if (FO_ATOMIC_LOAD_INT(&e->eof)) break; /* EOF демюксера */
            if (r == FO_BAD_PACKET) continue;
            if (r < 0) break;
        }
    }

    if ((e->cfg.flags & FO_FLAG_DECODE_THREAD) && !e->decode_thread_running) {
        FO_ATOMIC_STORE_INT(&e->stop_request, 0);
        /* Аудіо-пріоритет: потік декодера не повинен програвати CPU рендеру */
        st = fo_thread_start(&e->decode_thread, fo_engine_decode_thread_fn, e, 1);
        if (st != FO_OK) { fo_mutex_unlock(&e->mutex); return st; }
        e->decode_thread_running = 1;
    }
    st = vt->start(e->output);
    if (st != FO_OK) { fo_mutex_unlock(&e->mutex); return st; }
    fo_engine_set_state(e, FO_STATE_PLAYING);
    fo_mutex_unlock(&e->mutex);
    return FO_OK;
}

fo_status fo_pause(void *engine_handle) {
    fo_engine *e = cast(engine_handle);
    if (!e) return FO_INVALID_ARG;
    /* Чесна пауза: зупиняємо пристрій (інакше supply продовжує грати).
       Стан ставимо ДО stop, щоб supply/потік декодера не тягнули пакети
       під час зупинки; м'ютекс на час stop не тримаємо (join усередині). */
    fo_engine_set_state(e, FO_STATE_PAUSED);
    const fo_output_vtable *vt = fo_output_platform();
    if (e->output && vt && vt->stop) (void)vt->stop(e->output);
    return FO_OK;
}

fo_status fo_resume(void *engine_handle) {
    fo_engine *e = cast(engine_handle);
    if (!e) return FO_INVALID_ARG;
    if (!e->output) return FO_NOT_OPEN;
    const fo_output_vtable *vt = fo_output_platform();
    fo_status st = vt->start(e->output);
    if (st != FO_OK) return st;
    fo_engine_set_state(e, FO_STATE_PLAYING);
    return FO_OK;
}

fo_status fo_stop(void *engine_handle) {
    fo_engine *e = cast(engine_handle);
    if (!e) return FO_INVALID_ARG;
    /* НЕ тримаємо м'ютекс на час join: render-потік пристрою всередині
       supply бере той самий м'ютекс (lazy pull) — утримання = дедлок. */
    const fo_output_vtable *vt = fo_output_platform();
    if (e->output && vt && vt->stop) vt->stop(e->output);
    if (e->decode_thread_running) {
        FO_ATOMIC_STORE_INT(&e->stop_request, 1);
        fo_thread_join(&e->decode_thread);
        e->decode_thread_running = 0;
    }
    fo_engine_set_state(e, FO_STATE_STOPPED);
    return FO_OK;
}

fo_status fo_seek_seconds(void *engine_handle, double seconds) {
    fo_engine *e = cast(engine_handle);
    if (!e || seconds < 0) return FO_INVALID_ARG;
    if (!e->opened) return FO_NOT_OPEN;
    if (e->io.use_src && !e->io.src.seek) return FO_UNSUPPORTED;
    fo_mutex_lock(&e->mutex);

    /* Чесний seek: скан сторінок шукає першу з granule >= target і дає
       її байт-позицію; демексер рестартує звідти, перші пакети до цілі
       додатково відкидаються pull-циклом у supply/read до потрібного часу.
       Скидаємо декодер/ресемплер/кільце, бо стан міжпозиційний недостовірний. */
    int64_t bytepos = -1;
    double dur = fo_demux_scan_duration(&e->io, &bytepos, seconds);
    (void)dur;
    if (bytepos < 0) {
        /* ціль за межами або скан не знайшов — кінець джерела */
        bytepos = e->io.use_src ? (int64_t)e->io.pos : (int64_t)e->io.size;
    }
    if (e->decoder_ready) fo_decoder_reset(&e->decoder);
    if (e->resampler_ready) fo_resampler_reset(&e->resampler);
    fo_ring_clear(&e->ring);
    /* ЗБЕРІГАЄМО OpusHead: reset скидає have_head, і pull-логіка
       без нього відкидає кожен аудіопакет («декодер не готовий») до EOF.
       Декодер уже існує і скинутий reset'ом — head йому не потрібен,
       але демексер мусить знати, що потік уже ідентифіковано. Буфер пакета
       зберігає fo_demux_reset; явно лишаємо лише head-прапори. */
    {
        int saved_have_head = e->demux.have_head;
        fo_opus_head_info saved_head = e->demux.head;
        fo_demux_reset(&e->demux, &e->alloc);
        e->demux.have_head = saved_have_head;
        e->demux.head = saved_head;
    }

    if (e->io.use_src) {
        e->io.src.seek(e->io.src.user, bytepos, 0);
        e->io.pos = (size_t)bytepos;
    } else {
        e->io.pos = (size_t)bytepos;
    }
    FO_ATOMIC_STORE_INT(&e->eof, 0);
    /* pre-skip після seek не застосовуємо (ціль уже всередині потоку) */
    e->pre_skip_left = 0;
    FO_ATOMIC_STORE_U64(&e->total_decoded_frames, 0);
    /* played_frames виставляємо в цільові (на цільовій частоті) */
    {
        uint64_t target_frames = (uint64_t)(seconds * (double)(e->cfg.target_sample_rate
                                                              ? e->cfg.target_sample_rate : 48000));
        FO_ATOMIC_STORE_U64(&e->total_played_frames, target_frames);
    }
    /* SEEKING — лише мить усередині критичної секції; після seek одразу
       повертаємося до попереднього транспортного стану, інакше
       decode-потік (який вимагає PLAYING) ніколи не відновить роботу. */
    {
        int cur = FO_ATOMIC_LOAD_INT(&e->state);
        int back = (cur == FO_STATE_PAUSED || cur == FO_STATE_ENDED)
                       ? cur : FO_STATE_PLAYING;
        /* Якщо движок стояв (STOPPED) — лишаємо STOPPED до fo_play */
        if (cur == FO_STATE_STOPPED) back = FO_STATE_STOPPED;
        fo_engine_set_state(e, back);
    }
    fo_mutex_unlock(&e->mutex);
    return FO_OK;
}

fo_player_state fo_get_state(void *engine_handle) {
    fo_engine *e = cast(engine_handle);
    if (!e) return FO_STATE_STOPPED;
    return (fo_player_state)FO_ATOMIC_LOAD_INT(&e->state);
}

fo_status fo_set_volume(void *engine_handle, float volume) {
    fo_engine *e = cast(engine_handle);
    if (!e || volume < 0.0f || volume > 1.0f) return FO_INVALID_ARG;
    FO_ATOMIC_STORE_INT(&e->volume_q15, (int)(volume * 32768.0f));
    return FO_OK;
}

float fo_get_volume(void *engine_handle) {
    fo_engine *e = cast(engine_handle);
    if (!e) return 0.0f;
    return (float)FO_ATOMIC_LOAD_INT(&e->volume_q15) / 32768.0f;
}

fo_status fo_set_event_callback(void *engine_handle,
                                fo_event_fn fn, void *user) {
    fo_engine *e = cast(engine_handle);
    if (!e) return FO_INVALID_ARG;
    e->event_fn = fn;
    e->event_user = user;
    return FO_OK;
}

uint32_t fo_version(void) {
    return (FO_VERSION_MAJOR << 16) | (FO_VERSION_MINOR << 8) | FO_VERSION_PATCH;
}

uint32_t fo_list_devices(fo_device_info *devs, uint32_t cap) {
    const fo_output_vtable *vt = fo_output_platform();
    if (!vt || !vt->list_devices || !devs || cap == 0) return 0;
    return vt->list_devices(devs, cap);
}

fo_status fo_get_tags(void *engine_handle, fo_tags *out) {
    fo_engine *e = cast(engine_handle);
    if (!e || !out) return FO_INVALID_ARG;
    if (!e->tags_ready) return FO_NOT_OPEN;
    *out = e->tags;
    return FO_OK;
}

fo_status fo_get_lyrics(void *engine_handle, fo_lyrics *out) {
    fo_engine *e = cast(engine_handle);
    fo_status st;
    if (!e || !out) return FO_INVALID_ARG;
    if (!e->lyrics_xml || e->lyrics_xml_len == 0) return FO_NOT_OPEN;
    st = fo_ttml_parse(e->lyrics_xml, out);
    return st;
}

fo_status fo_lyrics_read_file(const char *opus_path, fo_lyrics *out) {
    fo_tags t;
    fo_status st;
    uint32_t i;
    if (!opus_path || !out) return FO_INVALID_ARG;
    st = fo_tags_read_file(opus_path, &t);
    if (st != FO_OK) return st;
    for (i = 0; i < t.custom_count; ++i) {
        if (strcmp(t.custom[i].key, "LYRICS") == 0 ||
            strcmp(t.custom[i].key, "TTML") == 0) {
            if (!t.custom[i].value[0]) return FO_NOT_OPEN;
            return fo_ttml_parse(t.custom[i].value, out);
        }
    }
    return FO_NOT_OPEN;
}

fo_status fo_lyrics_write_file(const char *opus_path, const fo_lyrics *in) {
    char *xml = NULL;
    fo_tags t;
    fo_status st;
    uint8_t *pkt = NULL;
    size_t pkt_len = 0;
    if (!opus_path || !in) return FO_INVALID_ARG;
    /* Файл має існувати: не створюємо новий .opus із нічого */
    {
        FILE *probe = NULL;
#ifdef _MSC_VER
        if (fopen_s(&probe, opus_path, "rb") != 0) return FO_NOT_OPEN;
#else
        probe = fopen(opus_path, "rb");
        if (!probe) return FO_NOT_OPEN;
#endif
        fclose(probe);
    }
    st = fo_ttml_build(in, &xml, NULL);
    if (st != FO_OK) return st;
    /* Основа — поточні теги файлу; LYRICS пишемо повним пакетом напряму
       (TTML зазвичай довший за value[256] у fo_tags.custom). */
    memset(&t, 0, sizeof(t));
    if (fo_tags_read_file(opus_path, &t) != FO_OK) memset(&t, 0, sizeof(t));
    {
        /* Пакет вручну: vendor + відомі/custom (без старого LYRICS) + LYRICS=<xml> */
        size_t cap = 64 * 1024, used = 0;
        uint8_t *p = (uint8_t *)malloc(cap);
        uint32_t vendor_len, ncomments = 0, i, w = 0;
        const char *vendor = t.vendor[0] ? t.vendor : "fast-opus";
        if (!p) { free(xml); return FO_OOM; }
        memcpy(p + used, "OpusTags", 8); used += 8;
        vendor_len = (uint32_t)strlen(vendor);
        p[used++] = (uint8_t)vendor_len; p[used++] = (uint8_t)(vendor_len >> 8);
        p[used++] = (uint8_t)(vendor_len >> 16); p[used++] = (uint8_t)(vendor_len >> 24);
        memcpy(p + used, vendor, vendor_len); used += vendor_len;
        size_t count_pos = used; used += 4; /* placeholder */
        /* відомі поля */
        {
            const char *keys[4] = { "TITLE", "ARTIST", "ALBUM", "DATE" };
            const char *vals[4] = { t.title, t.artist, t.album, t.date };
            int k;
            for (k = 0; k < 4; ++k) {
                if (!vals[k][0]) continue;
                uint32_t cl = (uint32_t)(strlen(keys[k]) + 1 + strlen(vals[k]));
                if (used + 4 + cl > cap) { free(p); free(xml); return FO_OOM; }
                p[used++] = (uint8_t)cl; p[used++] = (uint8_t)(cl >> 8);
                p[used++] = (uint8_t)(cl >> 16); p[used++] = (uint8_t)(cl >> 24);
                memcpy(p + used, keys[k], strlen(keys[k])); used += strlen(keys[k]);
                p[used++] = '=';
                memcpy(p + used, vals[k], strlen(vals[k])); used += strlen(vals[k]);
                ncomments++;
            }
        }
        for (i = 0; i < t.custom_count; ++i) {
            if (strcmp(t.custom[i].key, "LYRICS") == 0 ||
                strcmp(t.custom[i].key, "TTML") == 0) continue;
            {
                uint32_t cl = (uint32_t)(strlen(t.custom[i].key) + 1 + strlen(t.custom[i].value));
                if (used + 4 + cl > cap) { free(p); free(xml); return FO_OOM; }
                p[used++] = (uint8_t)cl; p[used++] = (uint8_t)(cl >> 8);
                p[used++] = (uint8_t)(cl >> 16); p[used++] = (uint8_t)(cl >> 24);
                memcpy(p + used, t.custom[i].key, strlen(t.custom[i].key));
                used += strlen(t.custom[i].key);
                p[used++] = '=';
                memcpy(p + used, t.custom[i].value, strlen(t.custom[i].value));
                used += strlen(t.custom[i].value);
                ncomments++;
            }
            (void)w;
        }
        {
            size_t vl = strlen(xml);
            uint32_t cl = (uint32_t)(6 + 1 + vl);
            if (used + 4 + cl > cap) { free(p); free(xml); return FO_OOM; }
            p[used++] = (uint8_t)cl; p[used++] = (uint8_t)(cl >> 8);
            p[used++] = (uint8_t)(cl >> 16); p[used++] = (uint8_t)(cl >> 24);
            memcpy(p + used, "LYRICS", 6); used += 6;
            p[used++] = '=';
            memcpy(p + used, xml, vl); used += vl;
            ncomments++;
        }
        p[count_pos++] = (uint8_t)ncomments;
        p[count_pos++] = (uint8_t)(ncomments >> 8);
        p[count_pos++] = (uint8_t)(ncomments >> 16);
        p[count_pos] = (uint8_t)(ncomments >> 24);
        pkt = p; pkt_len = used;
    }
    free(xml);
    st = fo_tags_write_packet_file(opus_path, pkt, pkt_len);
    free(pkt);
    return st;
}

fo_platform_kind fo_platform(void) {
    switch (fo_output_platform_kind()) {
        case FO_KIND_WASAPI:    return FO_PLATFORM_WASAPI;
        case FO_KIND_ALSA:      return FO_PLATFORM_ALSA;
        case FO_KIND_COREAUDIO: return FO_PLATFORM_COREAUDIO;
        case FO_KIND_AAUDIO:    return FO_PLATFORM_AAUDIO;
        case FO_KIND_WEB:       return FO_PLATFORM_WEB;
        default:                return FO_PLATFORM_NONE;
    }
}

const char *fo_platform_name(void) {
    return fo_output_backend_name();
}
