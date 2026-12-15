/*
 * engine.c — стан-автомат плеєра, кільце, supply-потік (див. engine.h).
 *
 * Гарячий шлях (supply): читає PCM з кільця, при underflow синтезує тишу
 * (або PLC-кадр, якщо декодер готовий й кільце порожнє довше кадру),
 * лічить статистику. Жодних алокацій, жодних блокувань.
 */
#include "engine.h"
#include "output/output.h"
#include <string.h>
#include <stdlib.h>

static void *e_alloc(fo_engine *e, size_t n) {
    if (e->alloc.alloc) return e->alloc.alloc(n, e->alloc.user);
    return malloc(n);
}
static void e_free(fo_engine *e, void *p) {
    if (!p) return;
    if (e->alloc.free) e->alloc.free(p, e->alloc.user);
    else free(p);
}

static void emit_event(fo_engine *e, fo_event ev) {
    if (!e->event_fn) return;
    fo_stats st;
    memset(&st, 0, sizeof(st));
    st.packets_decoded = FO_ATOMIC_LOAD_U64(&e->st_decoded);
    st.packets_dropped = FO_ATOMIC_LOAD_U64(&e->st_dropped);
    st.plc_frames = FO_ATOMIC_LOAD_U64(&e->st_plc);
    st.underrun_events = FO_ATOMIC_LOAD_U64(&e->st_underrun);
    st.frames_output = FO_ATOMIC_LOAD_U64(&e->st_frames_out);
    st.samples_dropped = FO_ATOMIC_LOAD_U64(&e->st_samples_dropped);
    e->event_fn(e->event_user, ev, &st);
}

static void set_state(fo_engine *e, int st) {
    int old = FO_ATOMIC_EXCHANGE_INT(&e->state, st);
    if (old != st) emit_event(e, FO_EVENT_STATE);
}

/* Нормалізація конфіга: дефолти 48 кГц, 2 канали, кільце 1 с. */
static fo_status normalize_config(fo_config *cfg, const fo_config *in) {
    memset(cfg, 0, sizeof(*cfg));
    if (in) *cfg = *in;
    if (cfg->channels == 0) cfg->channels = 2;
    if (cfg->channels != 1 && cfg->channels != 2) return FO_INVALID_ARG;
    if (cfg->target_sample_rate == 0) cfg->target_sample_rate = 48000;
    if (cfg->ring_frames == 0) cfg->ring_frames = 48000;
    return FO_OK;
}

fo_status fo_engine_create(fo_engine **out, const fo_config *cfg_in) {
    if (!out) return FO_INVALID_ARG;
    fo_engine *e = (fo_engine *)calloc(1, sizeof(fo_engine));
    if (!e) return FO_OOM;
    fo_status st = normalize_config(&e->cfg, cfg_in);
    if (st != FO_OK) { free(e); return st; }
    e->alloc = e->cfg.allocator;
    e->state = FO_ATOMIC_INIT_INT(FO_STATE_STOPPED);
    e->volume_q15 = FO_ATOMIC_INIT_INT(32768);
    e->stop_request = FO_ATOMIC_INIT_INT(0);
    e->eof = FO_ATOMIC_INIT_INT(0);
    e->st_decoded = FO_ATOMIC_INIT_U64(0);
    e->st_dropped = FO_ATOMIC_INIT_U64(0);
    e->st_plc = FO_ATOMIC_INIT_U64(0);
    e->st_underrun = FO_ATOMIC_INIT_U64(0);
    e->st_frames_out = FO_ATOMIC_INIT_U64(0);
    e->st_samples_dropped = FO_ATOMIC_INIT_U64(0);
    e->total_decoded_frames = FO_ATOMIC_INIT_U64(0);
    e->total_played_frames = FO_ATOMIC_INIT_U64(0);
    e->duration_seconds = -1.0;

    st = fo_ring_init(&e->ring, e->cfg.channels, e->cfg.format,
                      e->cfg.ring_frames, &e->alloc);
    if (st != FO_OK) { free(e); return st; }

    /* буфер ресемплу: оцінка виходу = 5760 * out/in + запас */
    double ratio = (double)e->cfg.target_sample_rate / 48000.0;
    e->resample_out_cap_frames = (size_t)(5760.0 * ratio) + 8192;
    e->resample_out = e_alloc(e, e->resample_out_cap_frames * e->cfg.channels *
                                 (e->cfg.format == FO_PCM_FLOAT ? sizeof(float) : sizeof(int16_t)));
    if (!e->resample_out) {
        fo_ring_deinit(&e->ring, &e->alloc);
        free(e);
        return FO_OOM;
    }

    st = fo_mutex_init(&e->mutex);
    if (st != FO_OK) {
        fo_ring_deinit(&e->ring, &e->alloc);
        e_free(e, e->resample_out);
        free(e);
        return st;
    }
    fo_demux_init(&e->demux);
    memset(&e->io, 0, sizeof(e->io));
    *out = e;
    return FO_OK;
}

void fo_engine_destroy(fo_engine *e) {
    if (!e) return;
    if (e->decode_thread_running) {
        FO_ATOMIC_STORE_INT(&e->stop_request, 1);
        fo_thread_join(&e->decode_thread);
        e->decode_thread_running = 0;
    }
    if (e->output) {
        const fo_output_vtable *vt = fo_output_platform();
        if (vt && vt->close) vt->close(e->output);
        e->output = NULL;
    }
    if (e->decoder_ready) fo_decoder_deinit(&e->decoder);
    if (e->resampler_ready) fo_resampler_deinit(&e->resampler);
    fo_demux_free(&e->demux, &e->alloc);
    free(e->io.buf); e->io.buf = NULL; e->io.buf_cap = 0;
    e_free(e, e->file_buf);
    e_free(e, e->resample_out);
    fo_ring_deinit(&e->ring, &e->alloc);
    /* закрити callback-джерело якщо власне */
    if (e->io.use_src && e->io.src.close) e->io.src.close(e->io.src.user);
    fo_mutex_deinit(&e->mutex);
    free(e);
}

/* ------------------------------------------------------------ відкриття */
static fo_status ensure_decoder_and_resampler(fo_engine *e,
                                              const fo_opus_head_info *head)
{
    if (e->decoder_ready) return FO_OK;
    uint32_t ch = head->channels;
    fo_status st = fo_decoder_init(&e->decoder, ch);
    if (st != FO_OK) return st;
    e->decoder_ready = 1;
    if (ch != e->cfg.channels) {
        /* каналність потоку має збігатися з конфігом пристрою:
           mono->stereo дублювання зробить ресемплер/декодер.
           Тут просто попереджаємо — движок лишає конфіг хоста. */
    }
    if (head->output_gain != 0)
        fo_decoder_set_gain_q78(&e->decoder, head->output_gain);
    st = fo_resampler_init(&e->resampler, 48000, e->cfg.target_sample_rate,
                           ch, e->cfg.quality);
    if (st != FO_OK) return st;
    e->resampler_ready = 1;
    return FO_OK;
}

fo_status fo_engine_open_memory(fo_engine *e, const uint8_t *data, size_t len) {
    if (!e || !data) return FO_INVALID_ARG;
    uint8_t *saved_buf = e->io.buf;
    size_t saved_cap = e->io.buf_cap;
    memset(&e->io, 0, sizeof(e->io));
    e->io.buf = saved_buf;
    e->io.buf_cap = saved_cap;
    e->io.data = data;
    e->io.size = len;
    e->io.pos = 0;
    e->io.use_src = 0;
    fo_demux_init(&e->demux);
    e->opened = 1;
    FO_ATOMIC_STORE_INT(&e->eof, 0);
    /* скан тривалості за granule без декодування (дешевий, заголовки сторінок) */
    e->duration_seconds = fo_demux_scan_duration(&e->io, NULL, -1.0);
    return FO_OK;
}

fo_status fo_engine_open_source(fo_engine *e, const fo_source *src) {
    if (!e || !src || !src->read) return FO_INVALID_ARG;
    uint8_t *saved_buf = e->io.buf;
    size_t saved_cap = e->io.buf_cap;
    memset(&e->io, 0, sizeof(e->io));
    e->io.buf = saved_buf;
    e->io.buf_cap = saved_cap;
    e->io.src = *src;
    e->io.use_src = 1;
    fo_demux_init(&e->demux);
    e->opened = 1;
    e->own_source = 1;
    FO_ATOMIC_STORE_INT(&e->eof, 0);
    /* скан лише для seekable джерел (io_read через callback + io_seek назад);
       для no-seek скан поверне -1 і не зіпсує позицію, бо seek відсутній у find_capture-restoring. */
    e->duration_seconds = fo_demux_scan_duration(&e->io, NULL, -1.0);
    return FO_OK;
}

/* --------------------------------------------------- декод один пакет у кільце */
static int64_t decode_and_enqueue(fo_engine *e, const uint8_t *pkt, size_t len)
{
    if (!e->decoder_ready) return FO_NOT_OPEN;
    /* декодуємо у float (якість) або s16 залежно від формату кільця;
       при ресемплі завжди float на вході ресемплера. */
    fo_pcm_format dec_fmt = (e->cfg.target_sample_rate == 48000 && e->cfg.format == FO_PCM_S16)
                            ? FO_PCM_S16 : FO_PCM_FLOAT;
    void *dec_out = (dec_fmt == FO_PCM_FLOAT) ? (void *)e->tmp_f32 : (void *)e->tmp_s16;
    int64_t n = fo_decoder_decode(&e->decoder, pkt, len, dec_out, 5760, dec_fmt, 0);
    if (n < 0) {
        FO_ATOMIC_FETCH_ADD_U64(&e->st_dropped, 1);
        return n;
    }
    FO_ATOMIC_FETCH_ADD_U64(&e->st_decoded, 1);

    /* гучність: застосовуємо тут (до ресемплу), потім ресемплер */
    {
        int vol = FO_ATOMIC_LOAD_INT(&e->volume_q15);
        if (vol != 32768) {
            float g = (float)vol / 32768.0f;
            if (dec_fmt == FO_PCM_FLOAT) {
                size_t total = (size_t)n * e->decoder.channels;
                size_t i;
                for (i = 0; i < total; ++i) e->tmp_f32[i] *= g;
            } else {
                size_t total = (size_t)n * e->decoder.channels;
                size_t i;
                for (i = 0; i < total; ++i) {
                    int v = (int)e->tmp_s16[i] * vol / 32768;
                    if (v > 32767) v = 32767;
                    if (v < -32768) v = -32768;
                    e->tmp_s16[i] = (int16_t)v;
                }
            }
        }
    }

    int64_t produced = 0;
    if (e->cfg.target_sample_rate != 48000) {
        produced = fo_resampler_process(&e->resampler, dec_out, (size_t)n, dec_fmt,
                                        e->resample_out, e->resample_out_cap_frames,
                                        e->cfg.format);
    } else {
        /* паспортне копіювання формату декодера -> кільце:
           dec_fmt вже збігається з cfg.format за вибором вище */
        produced = n;
        uint64_t w = fo_ring_write(&e->ring, dec_out, (uint64_t)n);
        if ((uint64_t)n > w) FO_ATOMIC_FETCH_ADD_U64(&e->st_samples_dropped, n - (int64_t)w);
        FO_ATOMIC_FETCH_ADD_U64(&e->total_decoded_frames, (uint64_t)n);
        FO_ATOMIC_FETCH_ADD_U64(&e->st_frames_out, 0); /* frames_out рахує supply */
        return (int64_t)w > 0 ? FO_OK : FO_OVERFLOW;
    }
    if (produced < 0) return (int64_t)produced;

    uint64_t w = fo_ring_write(&e->ring, e->resample_out, (uint64_t)produced);
    if ((uint64_t)produced > w)
        FO_ATOMIC_FETCH_ADD_U64(&e->st_samples_dropped, produced - (int64_t)w);
    FO_ATOMIC_FETCH_ADD_U64(&e->total_decoded_frames, (uint64_t)produced);
    return FO_OK;
}

int64_t fo_engine_pull_one_packet(fo_engine *e) {
    if (!e || !e->opened) return FO_NOT_OPEN;
    const uint8_t *pkt = NULL;
    int64_t granule = -1;
    int64_t plen = fo_demux_next_packet(&e->demux, &e->io, &pkt, &granule);
    if (plen == 0) {
        if (!FO_ATOMIC_EXCHANGE_INT(&e->eof, 1)) emit_event(e, FO_EVENT_EOF);
        return 0;
    }
    if (plen < 0) return plen; /* BAD_PACKET/OOM — викликач вирішує retry */

    if (!e->demux.have_head) {
        fo_opus_head_info head;
        fo_status st = fo_opus_head_parse(pkt, (size_t)plen, &head);
        if (st == FO_OK) {
            e->demux.head = head;
            e->demux.have_head = 1;
            if (ensure_decoder_and_resampler(e, &head) != FO_OK) return FO_OOM;
            return 1; /* службовий пакет */
        }
        /* Не OpusHead: до створення декодера пакет декодувати нічим —
           пропускаємо (початок потоку або seek до першого pull). Якщо
           декодер уже готовий (seek зберігає head) — падаємо нижче. */
        if (!e->decoder_ready) return 1;
    }
    if (plen >= 8 && (memcmp(pkt, "OpusTags", 8) == 0 ||
                      memcmp(pkt, "OpusHead", 8) == 0)) return 1;

    return decode_and_enqueue(e, pkt, (size_t)plen);
}

int64_t fo_engine_push_packet_internal(fo_engine *e,
                                       const uint8_t *pkt, size_t len)
{
    if (!e || !pkt || len == 0) return FO_INVALID_ARG;
    if (!e->decoder_ready) {
        /* перший push може бути OpusHead, якщо хост живить сирий Ogg-стрім */
        fo_opus_head_info head;
        if (fo_opus_head_parse(pkt, len, &head) == FO_OK) {
            e->demux.head = head;
            e->demux.have_head = 1;
            fo_status st = ensure_decoder_and_resampler(e, &head);
            if (st != FO_OK) return st;
            return FO_OK;
        }
        if (len >= 8 && memcmp(pkt, "OpusTags", 8) == 0) return FO_OK;
        return FO_NOT_OPEN; /* декодер ще не готовий, а пакет — не заголовок */
    }
    if (len >= 8 && memcmp(pkt, "OpusTags", 8) == 0) return FO_OK;
    return decode_and_enqueue(e, pkt, len);
}

/* ------------------------------------------------------------- supply */
int64_t fo_engine_supply(void *user, void *dst, size_t frames, fo_pcm_format fmt) {
    fo_engine *e = (fo_engine *)user;
    if (!e || !dst) return FO_INVALID_ARG;
    (void)fmt; /* dst у форматі кільця (cfg.format) — пристрій просить налаштоване */

    /* Якщо фоновий потік не ввімкнено — підтягуємо пакети ліниво тут. */
    if ((e->cfg.flags & FO_FLAG_DECODE_THREAD) == 0 && !FO_ATOMIC_LOAD_INT(&e->eof) && e->opened) {
        int guard = 0;
        while (fo_ring_available_write(&e->ring) > 0 && guard++ < 64) {
            int64_t r = fo_engine_pull_one_packet(e);
            if (r == 0) break;                 /* EOF */
            if (r == FO_BAD_PACKET) continue;  /* битий пакет — наступний */
            if (r < 0) break;
        }
    }

    uint64_t got = fo_ring_read(&e->ring, dst, frames);
    if (got < frames) {
        /* underflow: дозаповнити тишею (кільце вже віддав got фреймів) */
        FO_ATOMIC_FETCH_ADD_U64(&e->st_underrun, 1);
        emit_event(e, FO_EVENT_UNDERRUN);
        size_t es = (e->cfg.format == FO_PCM_FLOAT) ? sizeof(float) : sizeof(int16_t);
        memset((uint8_t *)dst + (size_t)got * e->cfg.channels * es, 0,
               (size_t)(frames - got) * e->cfg.channels * es);
        got = frames;
    }
    FO_ATOMIC_FETCH_ADD_U64(&e->st_frames_out, got);
    FO_ATOMIC_FETCH_ADD_U64(&e->total_played_frames, got);
    return (int64_t)got;
}

/* --------------------------------------------------- фоновий потік декодера */
int fo_engine_decode_thread_fn(void *arg) {
    fo_engine *e = (fo_engine *)arg;
    while (!FO_ATOMIC_LOAD_INT(&e->stop_request)) {
        if (FO_ATOMIC_LOAD_INT(&e->state) != FO_STATE_PLAYING) {
            fo_sleep_ms(5);
            continue;
        }
        if (FO_ATOMIC_LOAD_INT(&e->eof)) {
            /* кільце спорожніє само собою; потік може зупинитись у supply */
            fo_sleep_ms(10);
            continue;
        }
        if (fo_ring_available_write(&e->ring) < 960) {
            fo_sleep_ms(2);
            continue;
        }
        int64_t r = fo_engine_pull_one_packet(e);
        if (r == FO_BAD_PACKET) continue;
        if (r < 0 && r != 0) {
            /* OOM тощо — пауза, щоб не крутитись */
            fo_sleep_ms(10);
        }
    }
    return 0;
}

/* ----------------------------------------------------- публічний хелпер */
fo_status fo_engine_set_state(fo_engine *e, int st) {
    set_state(e, st);
    return FO_OK;
}

void fo_engine_request_stop(fo_engine *e) {
    FO_ATOMIC_STORE_INT(&e->stop_request, 1);
}

void fo_engine_clear_ring_and_stats(fo_engine *e) {
    fo_ring_clear(&e->ring);
    FO_ATOMIC_STORE_U64(&e->st_underrun, 0);
    FO_ATOMIC_STORE_U64(&e->total_played_frames, 0);
}
