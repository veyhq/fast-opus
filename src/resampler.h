/*
 * resampler.h — власний windowed-sinc ресемплер 48 кГц -> будь-яка частота.
 *
 * Якість в пріоритеті: поліфазний FIR з вікном Kaiser, коефіцієнти
 * розраховуються під конкретне відношення частот один раз при init
 * (8 фільтрів на фазу в FAST, 32 у HQ — компроміс CPU/якість).
 * Інтерфейс стримінговий: стан на межах блоків зберігається.
 */
#ifndef FO_RESAMPLER_H
#define FO_RESAMPLER_H

#include "fast_opus.h"
#include <stddef.h>
#include <stdint.h>

typedef struct fo_resampler {
    uint32_t in_rate;   /* завжди 48000 у нас */
    uint32_t out_rate;
    uint32_t channels;
    fo_resample_quality quality;
    fo_allocator alloc; /* ефективний алокатор движка */

    /* коефіцієнти фільтра: phases * taps на один канал */
    float   *kernel;    /* [phases][taps] */
    uint32_t phases;    /* розрядність фази (ступінь 2) */
    uint32_t taps;      /* довжина вікна sinc */

    /* стримінговий стан: історія вхідних фреймів */
    float   *history;   /* кільце interleaved float32 */
    uint32_t hist_frames;
    uint64_t hist_write;/* наступна позиція запису у фреймах */
    /* Стримінгова фаза: абсолютна позиція наступного виходу у вхідних
       фреймах, * out_rate (точна раціональна арифметика, без дрейфу).
       Зберігається між викликами — інакше кожен блок скидає фазу до 0
       і на межах пакетів губиться/дублюється час (~6.6% на 48k→44.1k). */
    uint64_t phase_num;          /* наступний вихід: фаза * out_rate */
    uint64_t consumed_in;        /* фреймів входу вже «зʼїдено» виходами */
} fo_resampler;

fo_status fo_resampler_init(fo_resampler *r, uint32_t in_rate, uint32_t out_rate,
                            uint32_t channels, fo_resample_quality q,
                            const fo_allocator *alloc);
void      fo_resampler_deinit(fo_resampler *r);
void      fo_resampler_reset(fo_resampler *r);

/*
 * Пересемплювати блок: in_frames фреймів float32 @in_rate -> out у форматі
 * out_format (s16 з TPDF-dither або float) @out_rate.
 * Повертає кількість вихідних фреймів. out має бути достатнім
 * (оцінка: in_frames * out_rate / in_rate + 64 фреймів).
 */
int64_t fo_resampler_process(fo_resampler *r,
                             const void *in, size_t in_frames, fo_pcm_format in_fmt,
                             void *out, size_t out_cap_frames, fo_pcm_format out_fmt);

#endif /* FO_RESAMPLER_H */
