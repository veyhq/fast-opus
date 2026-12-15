/*
 * ring_buffer.c — SPSC кільце без блокувань (див. ring_buffer.h, atomics.h).
 *
 * Семантика пам'яті: письменник пише дані, потім release-запис head;
 * читач робить acquire-читання head, отже дані бачить свіжими. Симетрично
 * для tail. На MSVC — Interlocked-бар'єри шару atomics.h, на POSIX —
 * нативні C11 memory_order. Для одного продюсера/споживача це достатньо.
 */
#include "ring_buffer.h"
#include <string.h>
#include <stdlib.h>

static size_t elem_size(fo_pcm_format f) {
    return (f == FO_PCM_FLOAT) ? sizeof(float) : sizeof(int16_t);
}

static void *fo_alloc(const fo_allocator *a, size_t n) {
    if (a && a->alloc) return a->alloc(n, a->user);
    return malloc(n);
}

fo_status fo_ring_init(fo_ring *r, uint32_t channels, fo_pcm_format format,
                       uint32_t capacity_frames, const fo_allocator *alloc) {
    if (!r || capacity_frames == 0 || (channels != 1 && channels != 2))
        return FO_INVALID_ARG;
    r->capacity_frames = capacity_frames;
    r->channels = channels;
    r->format = format;
    r->storage = fo_alloc(alloc, (size_t)capacity_frames * channels * elem_size(format));
    if (!r->storage) return FO_OOM;
    r->head = FO_ATOMIC_INIT_U64(0);
    r->tail = FO_ATOMIC_INIT_U64(0);
    return FO_OK;
}

void fo_ring_deinit(fo_ring *r, const fo_allocator *alloc) {
    if (!r || !r->storage) return;
    if (alloc && alloc->free) alloc->free(r->storage, alloc->user);
    else free(r->storage);
    r->storage = NULL;
}

uint64_t fo_ring_available_read(const fo_ring *r) {
    uint64_t h = FO_ATOMIC_LOAD_U64(&r->head);
    uint64_t t = FO_ATOMIC_LOAD_U64(&r->tail);
    return h - t;
}

uint64_t fo_ring_available_write(const fo_ring *r) {
    uint64_t h = FO_ATOMIC_LOAD_U64(&r->head);
    uint64_t t = FO_ATOMIC_LOAD_U64(&r->tail);
    return (uint64_t)r->capacity_frames - (h - t);
}

static void copy_span(fo_ring *r, uint64_t pos, void *dst_or_null,
                      const void *src_or_null, uint64_t frames)
{
    /* pos — абсолютна позиція фрейму; розбиваємо на до двох неперервних шматків. */
    uint32_t cap = (uint32_t)r->capacity_frames;
    size_t es = elem_size(r->format);
    size_t stride = (size_t)r->channels * es;
    uint64_t off = pos % cap;
    uint64_t first = frames;
    if (off + first > cap) first = cap - off;

    uint8_t *base = (uint8_t *)r->storage;
    if (dst_or_null) {
        memcpy(dst_or_null, base + (size_t)off * stride, (size_t)first * stride);
        if (frames > first)
            memcpy((uint8_t *)dst_or_null + (size_t)first * stride,
                   base, (size_t)(frames - first) * stride);
    } else {
        memcpy(base + (size_t)off * stride, src_or_null, (size_t)first * stride);
        if (frames > first)
            memcpy(base, (const uint8_t *)src_or_null + (size_t)first * stride,
                   (size_t)(frames - first) * stride);
    }
}

uint64_t fo_ring_write(fo_ring *r, const void *src, uint64_t frames) {
    if (!r || !src || frames == 0) return 0;
    uint64_t avail = fo_ring_available_write(r);
    if (frames > avail) frames = avail;
    if (frames == 0) return 0;
    uint64_t h = FO_ATOMIC_LOAD_U64(&r->head);
    copy_span(r, h, NULL, src, frames);
    FO_ATOMIC_STORE_U64(&r->head, h + frames);
    return frames;
}

uint64_t fo_ring_read(fo_ring *r, void *dst, uint64_t frames) {
    if (!r || !dst || frames == 0) return 0;
    uint64_t avail = fo_ring_available_read(r);
    if (frames > avail) frames = avail;
    if (frames == 0) return 0;
    uint64_t t = FO_ATOMIC_LOAD_U64(&r->tail);
    copy_span(r, t, dst, NULL, frames);
    FO_ATOMIC_STORE_U64(&r->tail, t + frames);
    return frames;
}

void fo_ring_drop(fo_ring *r, uint64_t frames) {
    uint64_t avail = fo_ring_available_read(r);
    if (frames > avail) frames = avail;
    if (frames == 0) return;
    uint64_t t = FO_ATOMIC_LOAD_U64(&r->tail);
    FO_ATOMIC_STORE_U64(&r->tail, t + frames);
}

void fo_ring_clear(fo_ring *r) {
    uint64_t h = FO_ATOMIC_LOAD_U64(&r->head);
    FO_ATOMIC_STORE_U64(&r->tail, h);
}
