/*
 * thread_compat.c — див. thread_compat.h.
 *
 * Windows: _beginthreadex + CRITICAL_SECTION, пріоритет через
 * AvSetMmThreadCharacteristicsW (AVRT, "Pro Audio") БЕЗ фатального падіння:
 * якщо AVRT недоступний (стара ОС/політики) — fallback SetThreadPriority.
 * POSIX: pthread, пріоритет через sched_setscheduler(SCHED_FIFO) найкращим чином.
 */
#include "thread_compat.h"
#include <stdlib.h>
#include <string.h>

#if defined(FO_WIN32_THREADS)
#  define WIN32_LEAN_AND_MEAN
#  include <windows.h>
#  include <process.h>
#  include <avrt.h>
#  if defined(_MSC_VER)
#    pragma comment(lib, "avrt.lib")
#  endif

typedef struct fo_win_thread_ctx {
    fo_thread_fn fn;
    void *arg;
    int high;
} fo_win_thread_ctx;

static unsigned __stdcall thread_proc(void *arg) {
    fo_win_thread_ctx *ctx = (fo_win_thread_ctx *)arg;
    if (ctx->high) {
        HANDLE task = AvSetMmThreadCharacteristicsW(L"Pro Audio", NULL);
        if (!task) SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
    }
    int rc = ctx->fn(ctx->arg);
    free(ctx);
    return (unsigned)rc;
}

fo_status fo_thread_start(fo_thread *t, fo_thread_fn fn, void *arg, int high_priority) {
    if (!t || !fn) return FO_INVALID_ARG;
    fo_win_thread_ctx *ctx = (fo_win_thread_ctx *)malloc(sizeof(*ctx));
    if (!ctx) return FO_OOM;
    ctx->fn = fn;
    ctx->arg = arg;
    ctx->high = high_priority;
    uintptr_t h = _beginthreadex(NULL, 0, thread_proc, ctx, 0, &t->id);
    if (h == 0) { free(ctx); return FO_OOM; }
    t->handle = (void *)h;
    return FO_OK;
}

void fo_thread_join(fo_thread *t) {
    if (!t || !t->handle) return;
    WaitForSingleObject((HANDLE)t->handle, INFINITE);
    CloseHandle((HANDLE)t->handle);
    t->handle = NULL;
}

fo_status fo_mutex_init(fo_mutex *m) {
    if (!m) return FO_INVALID_ARG;
    m->h = malloc(sizeof(CRITICAL_SECTION));
    if (!m->h) return FO_OOM;
    InitializeCriticalSection((CRITICAL_SECTION *)m->h);
    return FO_OK;
}
void fo_mutex_deinit(fo_mutex *m) {
    if (!m || !m->h) return;
    DeleteCriticalSection((CRITICAL_SECTION *)m->h);
    free(m->h);
    m->h = NULL;
}
void fo_mutex_lock(fo_mutex *m) {
    if (m && m->h) EnterCriticalSection((CRITICAL_SECTION *)m->h);
}
void fo_mutex_unlock(fo_mutex *m) {
    if (m && m->h) LeaveCriticalSection((CRITICAL_SECTION *)m->h);
}
void fo_sleep_ms(uint32_t ms) { Sleep(ms); }

#elif defined(FO_NO_THREADS)
fo_status fo_thread_start(fo_thread *t, fo_thread_fn fn, void *arg, int high_priority) {
    (void)t; (void)fn; (void)arg; (void)high_priority;
    return FO_UNSUPPORTED;
}
void fo_thread_join(fo_thread *t) { (void)t; }
fo_status fo_mutex_init(fo_mutex *m) { (void)m; return FO_OK; }
void fo_mutex_deinit(fo_mutex *m) { (void)m; }
void fo_mutex_lock(fo_mutex *m) { (void)m; }
void fo_mutex_unlock(fo_mutex *m) { (void)m; }
void fo_sleep_ms(uint32_t ms) { (void)ms; }

#else /* POSIX pthread (Linux/macOS/Android) */
#  include <pthread.h>
#  include <sched.h>
#  include <time.h>
#  include <unistd.h>

typedef struct fo_posix_ctx {
    pthread_t th;
    fo_thread_fn fn;
    void *arg;
    int high;
} fo_posix_ctx;

static void *thread_proc(void *arg) {
    fo_posix_ctx *ctx = (fo_posix_ctx *)arg;
    if (ctx->high) {
        struct sched_param sp;
        sp.sched_priority = sched_get_priority_max(SCHED_FIFO);
        pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp);
    }
    ctx->fn(ctx->arg);
    free(ctx);
    return NULL;
}

fo_status fo_thread_start(fo_thread *t, fo_thread_fn fn, void *arg, int high_priority) {
    if (!t || !fn) return FO_INVALID_ARG;
    fo_posix_ctx *ctx = (fo_posix_ctx *)malloc(sizeof(*ctx));
    if (!ctx) return FO_OOM;
    ctx->fn = fn;
    ctx->arg = arg;
    ctx->high = high_priority;
    if (pthread_create(&ctx->th, NULL, thread_proc, ctx) != 0) {
        free(ctx);
        return FO_OOM;
    }
    t->impl = ctx;
    return FO_OK;
}

void fo_thread_join(fo_thread *t) {
    if (!t || !t->impl) return;
    fo_posix_ctx *ctx = (fo_posix_ctx *)t->impl;
    pthread_join(ctx->th, NULL);
    free(ctx);
    t->impl = NULL;
}

fo_status fo_mutex_init(fo_mutex *m) {
    if (!m) return FO_INVALID_ARG;
    m->impl = malloc(sizeof(pthread_mutex_t));
    if (!m->impl) return FO_OOM;
    pthread_mutex_init((pthread_mutex_t *)m->impl, NULL);
    return FO_OK;
}
void fo_mutex_deinit(fo_mutex *m) {
    if (!m || !m->impl) return;
    pthread_mutex_destroy((pthread_mutex_t *)m->impl);
    free(m->impl);
    m->impl = NULL;
}
void fo_mutex_lock(fo_mutex *m) {
    if (m && m->impl) pthread_mutex_lock((pthread_mutex_t *)m->impl);
}
void fo_mutex_unlock(fo_mutex *m) {
    if (m && m->impl) pthread_mutex_unlock((pthread_mutex_t *)m->impl);
}
void fo_sleep_ms(uint32_t ms) {
    struct timespec ts;
    ts.tv_sec = (time_t)(ms / 1000);
    ts.tv_nsec = (long)(ms % 1000) * 1000000L;
    nanosleep(&ts, NULL);
}

#endif
