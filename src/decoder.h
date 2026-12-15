/*
 * decoder.h — обгортка над вшитим libopus (декодер + PLC/FEC/gain).
 *
 * libopus завжди працює на 48 кГц усередині; каналність — з OpusHead
 * (1 або 2). Вихід: float32 (для ресемплера/якості) або s16le напряму.
 */
#ifndef FO_DECODER_H
#define FO_DECODER_H

#include "fast_opus.h"
#include <stddef.h>
#include <stdint.h>

typedef struct OpusDecoder OpusDecoder; /* з opus.h, непрозорий тут */

typedef struct fo_decoder {
    OpusDecoder *dec;
    uint32_t     channels;     /* 1 або 2 */
    int          fec_enabled;  /* чи просити FEC при втраті */
    fo_allocator alloc;        /* ефективний алокатор движка */
    int16_t      gain_q78;     /* чинний gain; OPUS_RESET_STATE його скидає, тому зберігаємо і відновлюємо */
    /* Декодування zero-copy: PCM пишеться прямо в буфер викликувача,
       staging-буферів у декодера немає (економія ~69 КБ heap/екземпляр). */
} fo_decoder;

fo_status fo_decoder_init(fo_decoder *d, uint32_t channels,
                          const fo_allocator *alloc);
void      fo_decoder_deinit(fo_decoder *d);

/* Встановити gain у dB (Q7.8 int16 або float dB через обгортку). */
fo_status fo_decoder_set_gain_db(fo_decoder *d, float db);
fo_status fo_decoder_set_gain_q78(fo_decoder *d, int16_t q78);

/*
 * Декодувати пакет. Вихід: interleaved PCM у out (float32 або s16 залежно
 * від out_format), до max_frames фреймів при 48 кГц.
 * Контракт буфера: місткість >= max_frames*channels семплів, природне
 * вирівнювання float/int16; буфер не повинен збігатися з pkt.
 * Повертає кількість семплів на канал (>0), FO_BAD_PACKET, FO_INVALID_ARG.
 */
int64_t fo_decoder_decode(fo_decoder *d,
                          const uint8_t *pkt, size_t len,
                          void *out, size_t max_frames,
                          fo_pcm_format out_format,
                          int fec /* 1 = використати FEC, якщо є */);

/* PLC: синтезувати frame_size фреймів (зазвичай 960 = 20 мс) без пакета. */
int64_t fo_decoder_plc(fo_decoder *d, void *out, size_t frame_size,
                       fo_pcm_format out_format);

/* Скидання внутрішнього стану (seek). */
void fo_decoder_reset(fo_decoder *d);

#endif /* FO_DECODER_H */
