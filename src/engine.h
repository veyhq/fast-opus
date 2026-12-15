/*
 * engine.h — внутрішній стан движка (не публічний API).
 *
 * Один fo_engine = одне джерело (файл/пам'ять/callback),
 * один декодер, одне кільце PCM, один ресемплер і (при play) один
 * аудіовивід. Публічні функції з fast_opus.h оперують покажчиком на цю
 * структуру під маскою void*.
 *
 * Потокова модель:
 *   - push/pull API (fo_push_opus_packet / fo_read_pcm): без потоків,
 *     викликаючий потік робить усю роботу;
 *   - плеєр із FO_FLAG_DECODE_THREAD: фоновий потік декодера читає джерело
 *     і наповнює кільце, потік рендеру пристрою тягне PCM через supply.
 *   - без прапора: потік постачання пристрою напряму декодує з кільця
 *     (pull з демультиплексора) — менше потоків, гірша стійкість до
 *     повільних джерел; дефолт для файлів.
 */
#ifndef FO_ENGINE_H
#define FO_ENGINE_H

#include "fast_opus.h"
#include "ogg_demux.h"
#include "decoder.h"
#include "ring_buffer.h"
#include "resampler.h"
#include "thread_compat.h"
#include "atomics.h"

typedef struct fo_output fo_output; /* output/output.h */

typedef struct fo_engine {
    fo_config   cfg;             /* нормалізована конфігурація */
    fo_allocator alloc;          /* ефективний алокатор (malloc якщо нуль) */

    /* декодер і ресемплер (створені при першому OpusHead) */
    fo_decoder   decoder;
    int          decoder_ready;
    fo_resampler resampler;
    int          resampler_ready;
    uint32_t     stream_channels;   /* канальність потоку (OpusHead): 1/2 */
    uint32_t     work_channels;     /* канальність робочого шляху (resampler+ring) */
    uint32_t     pre_skip_left;     /* семплів pre-skip ще не відкинуто (48k) */

    /* демультиплексор і джерело */
    fo_ogg_demux demux;
    fo_bytes_io  io;
    int          opened;         /* джерело відкрите */

    /* кільце PCM після ресемплу (формат cfg.format, частота cfg.target) */
    fo_ring      ring;

    /* Буфер декодера: лише один формат живий за раз (union економить
       ~23 КБ у структурі движка). */
    union {
        float   tmp_f32[5760 * 2];
        int16_t tmp_s16[5760 * 2];
    };
    /* робочі буфери канального мапінгу: upmix декодера -> ресемплер -> кільце */
    void        *ring_work;                 /* work_channels, формат dec_fmt */
    size_t       ring_work_cap_frames;      /* 5760 */
    void        *ring_work_resample_buf;    /* вихід ресемплера cfg.format */
    size_t       ring_work_resample_cap_frames;

    /* транспорт */
    fo_atomic_int  state;          /* fo_player_state */
    fo_atomic_int  volume_q15;     /* гучність 0..32768 */
    fo_atomic_int  stop_request;   /* фоновий потік: завершит движок */
    fo_atomic_int  eof;            /* досягнуто кінця джерела */

    /* статистика (атомні лічильники на гарячому шляху) */
    fo_atomic_u64 st_decoded;
    fo_atomic_u64 st_dropped;
    fo_atomic_u64 st_plc;
    fo_atomic_u64 st_underrun;
    fo_atomic_u64 st_frames_out;
    fo_atomic_u64 st_samples_dropped;

    /* позиція: frames декодовано у кільце = ефірний час; seconds = /48000 */
    fo_atomic_u64 total_decoded_frames;
    fo_atomic_u64 total_played_frames;
    double           duration_seconds; /* -1 = невідомо (скан при open) */

    /* метадані OpusTags (парсяться pull-шляхом при першому пакеті) */
    fo_tags      tags;
    int          tags_ready;
    char        *lyrics_xml;     /* сирий TTML із custom LYRICS (якщо був) */
    size_t       lyrics_xml_len;

    /* плеєр */
    fo_output   *output;
    fo_thread    decode_thread;
    int          decode_thread_running;
    fo_mutex     mutex;          /* контрольні операції (open/seek/play) */
    fo_event_fn  event_fn;
    void        *event_user;

    /* gapless-черга: шлях наступного треку (копія), відкривається на EOF */
    char        *next_path;
    size_t       next_path_len;

    /* допоміжні */
    uint8_t     *file_buf;       /* буфер для fo_open_file (весь файл) */
    size_t       file_size;
    int          own_source;     /* чи закривати src при close */
} fo_engine;

/* Створення/знищення движка без прив'язки до джерела. */
fo_status fo_engine_create(fo_engine **out, const fo_config *cfg);
void      fo_engine_destroy(fo_engine *e);

/* --- внутрішні операції (викликає fast_opus.c під м'ютексом) --- */
/* Відкрити джерело в пам'яті (data не копіюється) або через callback. */
fo_status fo_engine_open_memory(fo_engine *e, const uint8_t *data, size_t len);
/* Gapless advance: відкрити наступний файл черги замість поточного. */
fo_status fo_gapless_advance(fo_engine *e);
fo_status fo_engine_open_source(fo_engine *e, const fo_source *src);
/* Заповнити кільце одним пакетом із демультиплексора. 1=пакет був, 0=EOF. */
int64_t   fo_engine_pull_one_packet(fo_engine *e);
/* Декодувати «голий» Opus-пакет (push API) у кільце. FO_OK або код. */
int64_t   fo_engine_push_packet_internal(fo_engine *e,
                                         const uint8_t *pkt, size_t len);
/* Канальне мапінгування одного блоку в робочу канальність (mono->stereo тощо). */
void      fo_engine_upmix_block(fo_engine *e, const void *src_pcm, fo_pcm_format fmt,
                                size_t frames, void *dst_pcm);
/* Те саме + volume за один прохід (fused). vol_q15: 32768 = нейтрально. */
void      fo_engine_upmix_block_v(fo_engine *e, const void *src_pcm, fo_pcm_format fmt,
                                  size_t frames, void *dst_pcm, int vol_q15);
/* Supply-колбек для потоків рендеру пристроїв: тягне PCM у dst. */
int64_t   fo_engine_supply(void *user, void *dst, size_t frames, fo_pcm_format fmt);
/* Фоновий потік декодера (FO_FLAG_DECODE_THREAD). */
int       fo_engine_decode_thread_fn(void *arg);
/* Встановити стан плеєра (генерує FO_EVENT_STATE при зміні). */
fo_status fo_engine_set_state(fo_engine *e, int st);
/* Запит зупинки фонового потоку декодера. */
void      fo_engine_request_stop(fo_engine *e);
/* Очистити кільце і лічильники програвання (stop/seek). */
void      fo_engine_clear_ring_and_stats(fo_engine *e);

#endif /* FO_ENGINE_H */
