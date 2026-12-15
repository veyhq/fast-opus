/*
 * output.h — внутрішній віртуальний інтерфейс аудіовиводу.
 *
 * На кожну ОС — один бекенд (WASAPI/CoreAudio/ALSA) за цією таблицею.
 * Контракт: бекенд ніколи не блокується довше за власний період буфера
 * пристрою; write() копіює PCM у реальному часі й повертає FO_UNDERFLOW
 * при порожньому кільці (движок синтезує тишу та рапортує статистику).
 */
#ifndef FO_OUTPUT_H
#define FO_OUTPUT_H

#include "fast_opus.h"
#include <stddef.h>
#include <stdint.h>

typedef struct fo_output fo_output;

typedef struct fo_output_desc {
    uint32_t channels;      /* канальність пристрою */
    uint32_t sample_rate;   /* частота виводу (Гц) */
    fo_pcm_format format;   /* формат, який пристрій приймає */
    uint32_t latency_frames;/* цільова латентність (0 = дефолт бекенду) */
    uint32_t flags;         /* FO_FLAG_EXCLUSIVE лише Windows */
} fo_output_desc;

typedef fo_status (*fo_output_open_fn)(fo_output **out, const fo_output_desc *desc);
typedef fo_status (*fo_output_start_fn)(fo_output *o);
typedef fo_status (*fo_output_stop_fn)(fo_output *o);
typedef void      (*fo_output_close_fn)(fo_output *o);
/* Копіює фрейми у пристрій; повертає записані фрейми або код помилки.
   data — interleaved у desc.format. */
typedef int64_t   (*fo_output_write_fn)(fo_output *o, const void *data, size_t frames);
/* Скільки фреймів пристрій ще не програв (для статистики/синку). */
typedef uint64_t  (*fo_output_queued_fn)(fo_output *o);

typedef struct fo_output_vtable {
    const char       *name;
    fo_output_open_fn  open;
    fo_output_start_fn start;
    fo_output_stop_fn  stop;
    fo_output_close_fn close;
    fo_output_write_fn write;
    fo_output_queued_fn queued;
} fo_output_vtable;

/* Реалізація бекенду поточної ОС; NULL якщо ОС не підтримується. */
const fo_output_vtable *fo_output_platform(void);

/* Зручна обгортка движка: відкрити дефолтний пристрій. */
fo_status fo_output_open_default(fo_output **out, const fo_output_desc *desc);

/* Реєстрація supply-колбеку (pull-моделі WASAPI/CoreAudio; ALSA — push-потік). */
void fo_output_set_supply(fo_output *o, void *fn, void *user);

#endif /* FO_OUTPUT_H */
