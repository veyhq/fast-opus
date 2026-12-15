/*
 * atomics.h — тонкий шар атоміків для ядра.
 *
 * MSVC 19.44: C11 <stdatomic.h> лишає __STDC_NO_ATOMICS__ навіть із
 * /std:c11 + /Zc:__STDC__ (експериментальні атоміки) — для крос-платформної
 * збірки без прапорів використовуємо Windows Interlocked intrinsics.
 * POSIX (GCC/Clang/Zig): нативні C11 `<stdatomic.h>`.
 *
 * Підтримувані операції: load/store uint64 + int з acquire/release/relaxed,
 * fetch_add, exchange. Для SPSC-кільця і статистики цього достатньо,
 * і семантика гарантій відповідає C11 для наших сценаріїв.
 */
#ifndef FO_ATOMICS_H
#define FO_ATOMICS_H

#include <stdint.h>
#include <stddef.h>

#if defined(_MSC_VER) && !defined(__clang__)
/* ---------------- Windows / MSVC: Interlocked intrinsics ---------------- */
#include <windows.h>
#include <intrin.h>

typedef volatile uint64_t fo_atomic_u64;
typedef volatile int      fo_atomic_int;

static inline uint64_t fo_atomic_load_u64(const fo_atomic_u64 *p) {
    return (uint64_t)*p;
}
static inline void fo_atomic_store_u64(fo_atomic_u64 *p, uint64_t v) {
    /* x64: plain store на вирівняній 8-байтній адресі атомарний. */
    *p = (volatile uint64_t)v;
    _ReadWriteBarrier();
}
static inline uint64_t fo_atomic_exchange_u64(fo_atomic_u64 *p, uint64_t v) {
    return (uint64_t)_InterlockedExchange64((volatile LONG64 *)p, (LONG64)v);
}
static inline uint64_t fo_atomic_fetch_add_u64(fo_atomic_u64 *p, uint64_t v) {
    return (uint64_t)_InterlockedExchangeAdd64((volatile LONG64 *)p, (LONG64)v);
}

static inline int fo_atomic_load_int(const fo_atomic_int *p) {
    return (int)*p;
}
static inline void fo_atomic_store_int(fo_atomic_int *p, int v) {
    *p = (volatile int)v;
    _ReadWriteBarrier();
}
static inline int fo_atomic_exchange_int(fo_atomic_int *p, int v) {
    return (int)_InterlockedExchange((volatile LONG *)p, (LONG)v);
}
static inline int fo_atomic_fetch_add_int(fo_atomic_int *p, int v) {
    return (int)_InterlockedExchangeAdd((volatile LONG *)p, (LONG)v);
}

#define FO_ATOMIC_INIT_U64(v) ((fo_atomic_u64)(v))
#define FO_ATOMIC_INIT_INT(v) ((fo_atomic_int)(v))
#define FO_ATOMIC_LOAD_U64(p)   fo_atomic_load_u64(p)
#define FO_ATOMIC_STORE_U64(p,v) fo_atomic_store_u64(p, v)
#define FO_ATOMIC_EXCHANGE_U64(p,v) fo_atomic_exchange_u64(p, v)
#define FO_ATOMIC_FETCH_ADD_U64(p,v) fo_atomic_fetch_add_u64(p, v)
#define FO_ATOMIC_LOAD_INT(p)   fo_atomic_load_int(p)
#define FO_ATOMIC_STORE_INT(p,v) fo_atomic_store_int(p, v)
#define FO_ATOMIC_EXCHANGE_INT(p,v) fo_atomic_exchange_int(p, v)
#define FO_ATOMIC_FETCH_ADD_INT(p,v) fo_atomic_fetch_add_int(p, v)

#else
/* ---------------- POSIX: нативні C11 атоміки ---------------- */
#include <stdatomic.h>

typedef _Atomic uint64_t fo_atomic_u64;
typedef _Atomic int      fo_atomic_int;

#define FO_ATOMIC_INIT_U64(v) ATOMIC_VAR_INIT((uint64_t)(v))
#define FO_ATOMIC_INIT_INT(v) ATOMIC_VAR_INIT((int)(v))
#define FO_ATOMIC_LOAD_U64(p)   atomic_load_explicit(p, memory_order_acquire)
#define FO_ATOMIC_STORE_U64(p,v) atomic_store_explicit(p, (uint64_t)(v), memory_order_release)
#define FO_ATOMIC_EXCHANGE_U64(p,v) atomic_exchange_explicit(p, (uint64_t)(v), memory_order_acq_rel)
#define FO_ATOMIC_FETCH_ADD_U64(p,v) atomic_fetch_add_explicit(p, (uint64_t)(v), memory_order_acq_rel)
#define FO_ATOMIC_LOAD_INT(p)   atomic_load_explicit(p, memory_order_acquire)
#define FO_ATOMIC_STORE_INT(p,v) atomic_store_explicit(p, (int)(v), memory_order_release)
#define FO_ATOMIC_EXCHANGE_INT(p,v) atomic_exchange_explicit(p, (int)(v), memory_order_acq_rel)
#define FO_ATOMIC_FETCH_ADD_INT(p,v) atomic_fetch_add_explicit(p, (int)(v), memory_order_acq_rel)

#endif

#endif /* FO_ATOMICS_H */
