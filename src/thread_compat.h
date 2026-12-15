/*
 * thread_compat.h — тонкий шар потоків для ядра.
 *
 * C11 `<threads.h>` відсутній у MSVC (на Windows недоступний), тому шар
 * мапиться на Win32 потоки, а на POSIX — на pthread. Пріоритет аудіопотоку
 * виставляється платформно (AVRT на Windows, SCHED_FIFO інакше) — за
 * можливості, без падінь при відсутності прав.
 */
#ifndef FO_THREAD_COMPAT_H
#define FO_THREAD_COMPAT_H

#include "fast_opus.h"
#include <stddef.h>

#if defined(_WIN32)
#  define FO_WIN32_THREADS 1
#elif defined(__linux__) || defined(__APPLE__) || defined(__unix__) || defined(__ANDROID__)
#  define FO_PTHREAD_THREADS 1
#elif defined(__EMSCRIPTEN__)
/* Web: потоки вимкнено базово; Emscripten pthread потребує PROXY_TO_PTHREAD
   у споживача. Бібліотека без потоків працює в pull-режимі (ScriptProcessor
   тягне supply напряму, без decode-потоку). */
#  define FO_NO_THREADS 1
#endif

#ifdef FO_WIN32_THREADS
typedef struct fo_thread {
    void *handle;  /* HANDLE */
    unsigned id;   /* thread id */
} fo_thread;
#else
typedef struct fo_thread {
    void *impl;    /* pthread_t* упакований */
} fo_thread;
#endif

typedef int (*fo_thread_fn)(void *arg);

/* Запуск потоку; пріоритет 0=звичайний, 1=високий (аудіо). Повертає FO_OK/FO_OOM. */
fo_status fo_thread_start(fo_thread *t, fo_thread_fn fn, void *arg, int high_priority);

/* Дочекатися завершення (якщо запущено). */
void fo_thread_join(fo_thread *t);

/* М'ютекс для рідкісних операцій керування (не гарячий шлях). */
typedef struct fo_mutex {
#ifdef FO_WIN32_THREADS
    void *h;       /* HANDLE CRITICAL_SECTION */
#else
    void *impl;    /* pthread_mutex_t* */
#endif
} fo_mutex;

fo_status fo_mutex_init(fo_mutex *m);
void      fo_mutex_deinit(fo_mutex *m);
void      fo_mutex_lock(fo_mutex *m);
void      fo_mutex_unlock(fo_mutex *m);

/* Сон на мілісекунди (для простою потоку декодера). */
void fo_sleep_ms(uint32_t ms);

#endif /* FO_THREAD_COMPAT_H */
