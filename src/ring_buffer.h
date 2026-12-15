/*
 * ring_buffer.h — lock-free кільцевий буфер PCM (SPSC).
 *
 * Одне кільце на одну пару потік-продуцент / потік-споживач. Позиції —
 * монотонні лічильники на C11 `<stdatomic.h>`, дані — interleaved семпли
 * у форматі, обраному конфігом. Жодних алокацій і блокувань у гарячому шляху.
 */
#ifndef FO_RING_BUFFER_H
#define FO_RING_BUFFER_H

#include "fast_opus.h"
#include "atomics.h"
#include <stddef.h>
#include <stdint.h>

typedef struct fo_ring {
    void     *storage;        /* interleaved семпли, capacity_frames * channels елементів */
    size_t    capacity_frames;
    uint32_t  channels;
    fo_pcm_format format;

    /* Монотонні позиції у фреймах (на канал). Порожньо: head == tail.
       Повно: head - tail == capacity_frames. */
    fo_atomic_u64 head;    /* письменник */
    fo_atomic_u64 tail;    /* читач */
} fo_ring;

/* Ініціалізація: алокація storage через allocator (NULL = malloc/free). */
fo_status fo_ring_init(fo_ring *r, uint32_t channels, fo_pcm_format format,
                       uint32_t capacity_frames, const fo_allocator *alloc);

/* Звільнити storage. */
void fo_ring_deinit(fo_ring *r, const fo_allocator *alloc);

/* Доступна кількість фреймів для читання/запису (узгоджено). */
uint64_t fo_ring_available_read(const fo_ring *r);
uint64_t fo_ring_available_write(const fo_ring *r);

/*
 * Копіювати в кільце з лінійного буфера. Повертає записані фрейми
 * (може бути менше за frames при переповненні — надлишок губиться,
 * лічить статистика движка викликом).
 */
uint64_t fo_ring_write(fo_ring *r, const void *src, uint64_t frames);

/*
 * Копіювати з кільця в лінійний буфер. Повертає прочитані фрейми
 * (менше за frames при underflow — про це подбає движок сигналом).
 */
uint64_t fo_ring_read(fo_ring *r, void *dst, uint64_t frames);

/* Безпечний «skip» n фреймів без копіювання (flush/seek). */
void fo_ring_drop(fo_ring *r, uint64_t frames);

/* Скидання кільця в порожній стан (потрібна синхронізація з обох потоків). */
void fo_ring_clear(fo_ring *r);

#endif /* FO_RING_BUFFER_H */
