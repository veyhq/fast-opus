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
/* Перелік render-пристроїв; записує до cap записів, повертає знайдено. */
typedef uint32_t (*fo_output_list_fn)(fo_device_info *devs, uint32_t cap);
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
    fo_output_list_fn  list_devices; /* може бути NULL (бекенд без переліку) */
} fo_output_vtable;

/* ------------------------------------------------ виявлення платформи */
/*
 * Єдина точка класифікації платформи для всього движка: бекенд, потоки й
 * CMake обираються за одним і тим самим значенням. iOS цілеспрямовано НЕ
 * підтримується (хост — десктоп/Android/Web).
 */
typedef enum fo_output_kind {
    FO_KIND_NONE      = 0, /* невідома/непідтримувана платформа */
    FO_KIND_WASAPI    = 1, /* Windows */
    FO_KIND_ALSA      = 2, /* Linux */
    FO_KIND_COREAUDIO = 3, /* macOS (не iOS) */
    FO_KIND_AAUDIO    = 4, /* Android */
    FO_KIND_WEB       = 5  /* Web / Emscripten */
} fo_output_kind;

/* Платформові макроси, видимі усім TU без CMake-залежності: */
#if defined(_WIN32) || defined(__CYGWIN__)
#  define FO_PLATFORM_WASAPI 1
#elif defined(__ANDROID__)
#  define FO_PLATFORM_AAUDIO 1
#elif defined(__EMSCRIPTEN__)
#  define FO_PLATFORM_WEB 1
#elif defined(__APPLE__) && !defined(TARGET_OS_IPHONE)
#  ifndef __MAC_OS_X_VERSION_MIN_REQUIRED
/* Чистий clang без -mmacosx-version-min: трактуємо Apple як macOS. */
#    define FO_PLATFORM_COREAUDIO 1
#  else
#    define FO_PLATFORM_COREAUDIO 1
#  endif
#elif defined(__linux__)
#  define FO_PLATFORM_ALSA 1
#endif

fo_output_kind fo_output_platform_kind(void);

/* Реалізація бекенду поточної ОС; NULL якщо ОС не підтримується. */
const fo_output_vtable *fo_output_platform(void);

/* Зручна обгортка движка: відкрити дефолтний пристрій. */
fo_status fo_output_open_default(fo_output **out, const fo_output_desc *desc);

/* Supply-колбек движка: наповнити dst формату fmt на frames фреймів. */
typedef int64_t (*fo_supply_fn)(void *user, void *dst, size_t frames, fo_pcm_format fmt);

/* Реєстрація supply-колбеку (pull-моделі WASAPI/CoreAudio/AAudio/Web;
   ALSA — push-потік рендеру, що тягне supply сам). Типований вказівник
   на функцію (НЕ void*): ISO C забороняє каст функція↔обʼєктний вказівник,
   і -Wpedantic на Linux це справедливо ламав збірку. */
void fo_output_set_supply(fo_output *o, fo_supply_fn fn, void *user);

/* Назва чинного бекенду для діагностики ("wasapi"/"alsa"/"coreaudio"/
   "aaudio"/"web"/"none"). */
const char *fo_output_backend_name(void);

#endif /* FO_OUTPUT_H */
