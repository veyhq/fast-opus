/*
 * ogg_demux.h — мінімальний стримінговий парсер Ogg-сторінок без libogg.
 *
 * Власний парсер = повний контроль над resync при пошкоджених файлах:
 * сторінка перевіряється (сигнатура "OggS", версія, CRC-32 Ogg-варіант),
 * сегменти склеюються в пакети; при збої шукаємо наступну сигнатуру, а не
 * падаємо. Пакети, що перетинають сторінки (continuation flag), збираються
 * коректно; пакети зі zero-pad на кінці сторінки не втрачаються.
 */
#ifndef FO_OGG_DEMUX_H
#define FO_OGG_DEMUX_H

#include "fast_opus.h"
#include <stddef.h>
#include <stdint.h>

/* -------------------------------------------------------- байтовий вхід */
typedef struct fo_bytes_io {
    const uint8_t *data;
    size_t         size;
    size_t         pos;      /* абсолютна позиція у джерелі */
    fo_source      src;      /* callback-джерело (якщо io == memory/file wrapper) */
    int            use_src;  /* 1 — читати через src, 0 — з пам'яті */
    fo_allocator   alloc;    /* ефективний алокатор (buf і pkt демюксера) */
    uint8_t       *buf;      /* власний буфер під сторінки/пакети */
    size_t         buf_cap;
} fo_bytes_io;

/* ----------------------------------------------------------- заголовки */
typedef struct fo_opus_head {
    uint8_t  version;        /* має бути 1 */
    uint8_t  channels;       /* 1 або 2 */
    uint16_t pre_skip;       /* семпли пре-скіпу (48 кГц) */
    uint32_t input_rate;     /* оригінальна частота (зазвичай 48000) */
    int16_t  output_gain;    /* Q7.8 gain (dB * 256) */
    uint8_t  channel_mapping;/* 0 = тривіальне стерео/моно */
} fo_opus_head_info;

fo_status fo_opus_head_parse(const uint8_t *pkt, size_t len, fo_opus_head_info *out);

/* Розпарсити OpusTags (vendor + коментарі KEY=VALUE) у публічну структуру.
   replay_gain_db = NAN, якщо R128_TRACK_GAIN/REPLAYGAIN_TRACK_GAIN відсутні. */
fo_status fo_opus_tags_parse(const uint8_t *pkt, size_t len, fo_tags *out);

/* Серіалізувати теги в OpusTags-пакет (vendor + коментарі). Ключі
   normalізуються: пробіли/{} не допускаються (відхиляються записом).
   Повертає довжину пакета через out_len або FO_INVALID_ARG/OOM. */
fo_status fo_opus_tags_build(const fo_tags *tags, uint8_t **out_pkt, size_t *out_len,
                             const fo_allocator *alloc);

/* --------------------------------------------------------------- стан */
typedef struct fo_ogg_demux {
    fo_allocator alloc;   /* ефективний алокатор (pkt-аккумулятор) */
    /* потокова машина сторінок */
    uint64_t serial;
    uint32_t seq;         /* очікуваний номер сторінки */
    int      started;     /* чи бачили першу сторінку цього серійника */
    int      resync;      /* треба шукати "OggS" */
    uint64_t granule;     /* granule останньої сторінки (для пакета) */

    /* позиція всередині поточної сторінки (тіло вже в io->buf):
       сегменти, ще не видані як пакети, + granule цієї сторінки.
       Без цього кожен виклик повертав лише ПЕРШИЙ пакет сторінки,
       а решта (до 99) безповоротно втрачалася. */
    int      page_active; /* сторінка завантажена і має невидані сегменти */
    int      seg_index;   /* наступний сегмент для обробки */
    size_t   seg_off;     /* байт-зсув у тілі сторінки */
    uint8_t  segtab[255]; /* таблиця сегментів активної сторінки */
    int      seg_n;       /* кількість сегментів активної сторінки */
    int64_t  page_granule;/* granule активної сторінки */

    /* збірка пакета між сторінками */
    uint8_t *pkt;         /* акумулятор сегмента(packet continuation) */
    size_t   pkt_len;
    size_t   pkt_cap;
    int      pkt_continued; /* пакет почався не з початку сторінки */

    /* заголовки */
    int             have_head;
    fo_opus_head_info head;

    /* позиція останнього прочитаного пакета */
    uint64_t last_granule;
    int      last_granule_valid;
} fo_ogg_demux;

/* Повна ініціалізація: стан обнуляється цілком (pkt=NULL, pkt_cap=0).
   Безпечна на НЕініціалізованому об'єкті (напр. стековому в тестах). */
void fo_demux_init(fo_ogg_demux *d, const fo_allocator *alloc);
/* М'який reset використовуваного стані: скидає потокову машину, але
   ЗБЕРІГАЄ буфер пакета (pkt/pkt_cap) для перевикористання. Вимагати
   об'єкта, що вже пройшов fo_demux_init (інакше рівноцінний init). */
void fo_demux_reset(fo_ogg_demux *d, const fo_allocator *alloc);
void fo_demux_free(fo_ogg_demux *d);

/*
 * Прочитати наступний повний пакет із джерела.
 * Повертає: >0 — довжина пакета (pkt_alloc через allocator демексера),
 * 0 — EOF, FO_BAD_PACKET — сторінка бита (стан виправлюється, можна retry).
 * *out_packet вказує на бампер всередині d (копіювати не треба до наступного виклику).
 * *out_granule — granule позиція кінця пакета або -1 (невідомо).
 */
int64_t fo_demux_next_packet(fo_ogg_demux *d, fo_bytes_io *io,
                             const uint8_t **out_packet,
                             int64_t *out_granule);

/*
 * Сканування заголовків сторінок без декодування: повертає тривалість
 * у секундах (останній валідний granule / 48000) або -1. Також для seek:
 * *out_bytepos дає позицію сторінки, чий granule найближчий не менший за
 * seconds*48000 (або розмір джерела, якщо така сторінка відсутня).
 * Джерело читається через io і повертається на старт (позиція зберігається).
 */
double fo_demux_scan_duration(fo_bytes_io *io,
                              int64_t *out_bytepos, double seek_seconds);

/* Granule -> секунди при 48 кГц. -1 якщо невалідн. */
static inline double fo_granule_to_seconds(int64_t granule) {
    if (granule < 0) return -1.0;
    return (double)granule / 48000.0;
}

#endif /* FO_OGG_DEMUX_H */
