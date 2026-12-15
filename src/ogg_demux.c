/*
 * ogg_demux.c — див. ogg_demux.h.
 *
 * Формат сторінки Ogg:
 *   0..3   "OggS"
 *   4      версія (0)
 *   5      тип: 0x01 continuation, 0x02 BOS, 0x04 EOS
 *   6..13  granule position (LE qword)
 *   14..17 serial (LE dword)
 *   18..21 sequence (LE dword)
 *   22..25 CRC-32 (Ogg, поліном 0x04c11db7, ініт 0) по всій сторінці з нулями у 22..25
 *   26     кількість сегментів n
 *   27..   таблиця довжин сегментів (байтів), потім тіло
 */
#include "ogg_demux.h"
#include <string.h>
#include <stdlib.h>
#include <math.h>
#include <stdio.h>

static void *a_alloc(const fo_allocator *a, size_t n) {
    if (a && a->alloc) return a->alloc(n, a->user);
    return malloc(n);
}
static void a_free(const fo_allocator *a, void *p) {
    if (!p) return;
    if (a && a->free) a->free(p, a->user);
    else free(p);
}

/* CRC-32 за Ogg: поліном 0x04c11db7, без відображення, ініт/фінал 0. */
static uint32_t ogg_crc_update(uint32_t crc, const uint8_t *data, size_t len) {
    static const uint32_t poly = 0x04c11db7u;
    size_t i;
    for (i = 0; i < len; ++i) {
        crc ^= ((uint32_t)data[i]) << 24;
        int j;
        for (j = 0; j < 8; ++j)
            crc = (crc & 0x80000000u) ? ((crc << 1) ^ poly) : (crc << 1);
    }
    return crc;
}

static uint32_t rd32le(const uint8_t *p) {
    return ((uint32_t)p[0]) | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint64_t rd64le(const uint8_t *p) {
    return ((uint64_t)rd32le(p)) | ((uint64_t)rd32le(p + 4) << 32);
}

/* ------------------------------------------------------------------ io */
static int io_read(fo_bytes_io *io, uint8_t *dst, size_t len) {
    if (io->use_src) {
        size_t got = 0;
        while (got < len) {
            int64_t n = io->src.read(io->src.user, dst + got, len - got);
            if (n <= 0) break;
            got += (size_t)n;
        }
        io->pos += got;
        return got == len;
    }
    if (io->pos + len > io->size) return 0;
    memcpy(dst, io->data + io->pos, len);
    io->pos += len;
    return 1;
}

static int io_seek(fo_bytes_io *io, int64_t pos) {
    if (io->use_src) {
        if (!io->src.seek) return 0;
        if (io->src.seek(io->src.user, pos, 0 /* SEEK_SET */) < 0) return 0;
        io->pos = (size_t)pos;
        return 1;
    }
    if (pos < 0 || (uint64_t)pos > io->size) return 0;
    io->pos = (size_t)pos;
    return 1;
}

/* Зрощення скретч-буфера тіла сторінки ЧЕРЕЗ алокатор io (ніколи realloc:
   кастомний алокатор може не підтримувати його семантику, а вміст буфера
   все одно перезаписується читанням сторінки — копія не потрібна). */
static int io_ensure_buf(fo_bytes_io *io, size_t need) {
    uint8_t *nb;
    if (io->buf_cap >= need) return 1;
    nb = a_alloc(&io->alloc, need);
    if (!nb) return 0;
    a_free(&io->alloc, io->buf);
    io->buf = nb;
    io->buf_cap = need;
    return 1;
}

static int find_capture(fo_bytes_io *io) {
    /* KMP-автомат для сигнатури "OggS": читаємо по байту до повного збігу.
       Позиція io після повернення 1 — одразу ПІСЛЯ сигнатури (4 байти);
       викликач відкочує на 4 через io_seek назад, щоб перечитати заголовок.
       Стартовий matched=0 і перший байт читається в циклі — без початкового
       bulk-read, який ламав автоматику. */
    static const char sig[4] = {'O', 'g', 'g', 'S'};
    static const int lps[4] = {0, 0, 0, 0}; /* "OggS" не має самоперетину */
    int matched = 0;
    uint8_t c;
    while (io_read(io, &c, 1)) {
        while (matched > 0 && c != (uint8_t)sig[matched])
            matched = lps[matched - 1];
        if (c == (uint8_t)sig[matched]) {
            ++matched;
            if (matched == 4) return 1;
        }
    }
    return 0;
}

/* -------------------------------------------------------------- demux */
static void demux_setup(fo_ogg_demux *d, const fo_allocator *alloc, int keep_pkt) {
    uint8_t *old_pkt = NULL;
    size_t old_cap = 0;
    fo_allocator old_alloc;
    memset(&old_alloc, 0, sizeof(old_alloc));
    if (keep_pkt && d) {
        old_pkt = d->pkt;
        old_cap = d->pkt_cap;
        old_alloc = d->alloc;
    }
    memset(d, 0, sizeof(*d));
    if (alloc) d->alloc = *alloc;
    else if (keep_pkt) d->alloc = old_alloc;
    d->resync = 1;
    if (keep_pkt) {
        d->pkt = old_pkt;
        d->pkt_cap = old_cap;
        d->pkt_len = 0;
    }
}

void fo_demux_init(fo_ogg_demux *d, const fo_allocator *alloc) {
    if (!d) return;
    demux_setup(d, alloc, 0);
}

void fo_demux_reset(fo_ogg_demux *d, const fo_allocator *alloc) {
    if (!d) return;
    demux_setup(d, alloc, 1);
}

void fo_demux_free(fo_ogg_demux *d) {
    if (!d) return;
    a_free(&d->alloc, d->pkt);
    d->pkt = NULL;
    d->pkt_len = d->pkt_cap = 0;
}

fo_status fo_opus_head_parse(const uint8_t *pkt, size_t len, fo_opus_head_info *out) {
    if (!pkt || !out || len < 19) return FO_BAD_PACKET;
    if (memcmp(pkt, "OpusHead", 8) != 0) return FO_BAD_PACKET;
    out->version = pkt[8];
    out->channels = pkt[9];
    out->pre_skip = (uint16_t)(pkt[10] | (pkt[11] << 8));
    out->input_rate = rd32le(pkt + 12);
    out->output_gain = (int16_t)(pkt[16] | (pkt[17] << 8));
    out->channel_mapping = pkt[18];
    if (out->version != 1) return FO_UNSUPPORTED;
    /* Скелет 5.1: channel_mapping family 1 із N>2 каналами приймаємо
       (декодер лишаємо на 2 канальності даунміксу — повний мультичанельний
       шлях потребує окремого формату кільця, це наступний крок). */
    if (out->channels == 0 || out->channels > 8) return FO_UNSUPPORTED;
    if (out->channel_mapping == 0 && out->channels > 2) return FO_UNSUPPORTED;
    return FO_OK;
}

static void copy_str(char *dst, size_t cap, const uint8_t *src, size_t n) {
    size_t m = n < cap - 1 ? n : cap - 1;
    memcpy(dst, src, m);
    dst[m] = '\0';
}

fo_status fo_opus_tags_parse(const uint8_t *pkt, size_t len, fo_tags *out) {
    size_t pos;
    uint32_t vendor_len, count, i;
    if (!pkt || !out || len < 16) return FO_BAD_PACKET;
    if (memcmp(pkt, "OpusTags", 8) != 0) return FO_BAD_PACKET;
    memset(out, 0, sizeof(*out));
    out->replay_gain_db = (double)NAN;
    pos = 8;
    vendor_len = rd32le(pkt + pos); pos += 4;
    if (pos + vendor_len > len) return FO_BAD_PACKET;
    copy_str(out->vendor, sizeof(out->vendor), pkt + pos, vendor_len);
    pos += vendor_len;
    if (pos + 4 > len) return FO_BAD_PACKET;
    count = rd32le(pkt + pos); pos += 4;
    out->comment_count = count;
    for (i = 0; i < count; ++i) {
        uint32_t clen;
        const uint8_t *c;
        size_t eq = 0;
        int has_eq = 0;
        if (pos + 4 > len) break;
        clen = rd32le(pkt + pos); pos += 4;
        if (pos + clen > len) break;
        c = pkt + pos;
        {
            size_t k;
            for (k = 0; k < clen; ++k) { if (c[k] == '=') { eq = k; has_eq = 1; break; } }
        }
        if (has_eq) {
            const uint8_t *val = c + eq + 1;
            size_t vlen = clen - eq - 1;
            int known = 1;
            if (eq == 5 && memcmp(c, "TITLE", 5) == 0) copy_str(out->title, sizeof(out->title), val, vlen);
            else if (eq == 6 && memcmp(c, "ARTIST", 6) == 0) copy_str(out->artist, sizeof(out->artist), val, vlen);
            else if (eq == 5 && memcmp(c, "ALBUM", 5) == 0) copy_str(out->album, sizeof(out->album), val, vlen);
            else if (eq == 4 && memcmp(c, "DATE", 4) == 0) copy_str(out->date, sizeof(out->date), val, vlen);
            else if (eq == 15 && memcmp(c, "R128_TRACK_GAIN", 15) == 0) {
                char tmp[32]; size_t m = vlen < sizeof(tmp) - 1 ? vlen : sizeof(tmp) - 1;
                memcpy(tmp, val, m); tmp[m] = '\0';
                out->replay_gain_db = strtod(tmp, NULL) / 256.0; /* Q7.8 */
            } else if (eq == 23 && memcmp(c, "REPLAYGAIN_TRACK_GAIN", 23) == 0) {
                char tmp[32]; size_t m = vlen < sizeof(tmp) - 1 ? vlen : sizeof(tmp) - 1;
                memcpy(tmp, val, m); tmp[m] = '\0';
                out->replay_gain_db = strtod(tmp, NULL);
            } else known = 0;
            if (!known && out->custom_count < FO_MAX_CUSTOM_TAGS) {
                copy_str(out->custom[out->custom_count].key,
                         sizeof(out->custom[0].key), c, eq);
                copy_str(out->custom[out->custom_count].value,
                         sizeof(out->custom[0].value), val, vlen);
                out->custom_count++;
            }
        }
        pos += clen;
    }
    return FO_OK;
}

static void wr32le(uint8_t *p, uint32_t v) {
    p[0]=(uint8_t)v; p[1]=(uint8_t)(v>>8); p[2]=(uint8_t)(v>>16); p[3]=(uint8_t)(v>>24);
}

static int key_valid(const char *k) {
    /* OpusTags KEY: ASCII без пробілів і символу '='; верхній регістр
       нормалізуємо при записі, тут лише перевіряємо придатність. */
    int i;
    if (!k || !k[0]) return 0;
    for (i = 0; k[i]; ++i) {
        unsigned char c = (unsigned char)k[i];
        if (c <= 0x20 || c >= 0x7f || c == '=' || c == '{' || c == '}') return 0;
    }
    return 1;
}

static void key_upper(char *dst, size_t cap, const char *src) {
    size_t i;
    for (i = 0; src[i] && i < cap - 1; ++i) {
        unsigned char c = (unsigned char)src[i];
        if (c >= 'a' && c <= 'z') c = (unsigned char)(c - 'a' + 'A');
        dst[i] = (char)c;
    }
    dst[i] = '\0';
}

fo_status fo_opus_tags_build(const fo_tags *tags, uint8_t **out_pkt, size_t *out_len,
                             const fo_allocator *alloc)
{
    /* Коментарі для запису: відомі поля (якщо непорожні) + custom.
       replay_gain: NAN пропускаємо; інакше R128 у Q7.8. */
    struct { const char *key; const char *val; } rows[40];
    int nrows = 0;
    size_t total, pos;
    uint32_t vendor_len;
    const char *vendor;
    if (!tags || !out_pkt || !out_len) return FO_INVALID_ARG;
    vendor = tags->vendor[0] ? tags->vendor : "fast-opus";
    vendor_len = (uint32_t)strlen(vendor);

    if (tags->title[0])  { rows[nrows].key = "TITLE";  rows[nrows++].val = tags->title; }
    if (tags->artist[0]) { rows[nrows].key = "ARTIST"; rows[nrows++].val = tags->artist; }
    if (tags->album[0])  { rows[nrows].key = "ALBUM";  rows[nrows++].val = tags->album; }
    if (tags->date[0])   { rows[nrows].key = "DATE";   rows[nrows++].val = tags->date; }
    {
        uint32_t i, cn = tags->custom_count;
        if (cn > FO_MAX_CUSTOM_TAGS) cn = FO_MAX_CUSTOM_TAGS;
        for (i = 0; i < cn; ++i) {
            if (!key_valid(tags->custom[i].key)) return FO_INVALID_ARG;
            if (nrows >= 39) break;
            rows[nrows].key = tags->custom[i].key;
            rows[nrows++].val = tags->custom[i].value;
        }
    }

    total = 8 + 4 + vendor_len + 4;
    {
        int i;
        for (i = 0; i < nrows; ++i)
            total += 4 + strlen(rows[i].key) + 1 + strlen(rows[i].val);
    }
    if (!isnan(tags->replay_gain_db)) total += 4 + 15 + 1 + 16;

    {
        uint8_t *pkt = (uint8_t *)a_alloc(alloc, total);
        if (!pkt) return FO_OOM;
        memcpy(pkt, "OpusTags", 8);
        pos = 8;
        wr32le(pkt + pos, vendor_len); pos += 4;
        memcpy(pkt + pos, vendor, vendor_len); pos += vendor_len;
        wr32le(pkt + pos, (uint32_t)nrows + (!isnan(tags->replay_gain_db) ? 1u : 0u)); pos += 4;
        {
            int i;
            for (i = 0; i < nrows; ++i) {
                char kup[64];
                size_t kl, vl = strlen(rows[i].val);
                key_upper(kup, sizeof(kup), rows[i].key);
                kl = strlen(kup);
                wr32le(pkt + pos, (uint32_t)(kl + 1 + vl)); pos += 4;
                memcpy(pkt + pos, kup, kl); pos += kl;
                pkt[pos++] = '=';
                memcpy(pkt + pos, rows[i].val, vl); pos += vl;
            }
        }
        if (!isnan(tags->replay_gain_db)) {
            char tmp[24];
            int q = (int)lrint(tags->replay_gain_db * 256.0);
            size_t tl;
            snprintf(tmp, sizeof(tmp), "%d", q);
            tl = strlen(tmp);
            wr32le(pkt + pos, (uint32_t)(15 + 1 + tl)); pos += 4;
            memcpy(pkt + pos, "R128_TRACK_GAIN", 15); pos += 15;
            pkt[pos++] = '=';
            memcpy(pkt + pos, tmp, tl); pos += tl;
        }
        *out_pkt = pkt;
        *out_len = pos;
        return FO_OK;
    }
}

static fo_status pkt_append(fo_ogg_demux *d, const uint8_t *data, size_t len) {
    if (d->pkt_len + len > d->pkt_cap) {
        size_t nc = d->pkt_cap ? d->pkt_cap * 2 : 4096;
        while (nc < d->pkt_len + len) nc *= 2;
        uint8_t *np = a_alloc(&d->alloc, nc);
        if (!np) return FO_OOM;
        if (d->pkt) {
            memcpy(np, d->pkt, d->pkt_len);
            a_free(&d->alloc, d->pkt);
        }
        d->pkt = np;
        d->pkt_cap = nc;
    }
    memcpy(d->pkt + d->pkt_len, data, len);
    d->pkt_len += len;
    return FO_OK;
}

/*
 * Ітеративний парсер сторінок: кожний виклик або видає пакет, або потребує
 * ще сторінок (внутрішній цикл до наступного пакета чи EOF).
 *
 * Семантика granule: *out_granule = granule сторінки, на якій пакет
 * завершився, ТІЛЬКИ якщо це останній пакет сторінки; інакше -1.
 * Точний час пакета все одно рахує движок за decoded_frames.
 */
int64_t fo_demux_next_packet(fo_ogg_demux *d, fo_bytes_io *io,
                             const uint8_t **out_packet,
                             int64_t *out_granule)
{
    uint8_t hdr[27];
    if (!d || !io || !out_packet) return FO_INVALID_ARG;
    *out_packet = NULL;
    if (out_granule) *out_granule = -1;

    /* 0) Продовжити активну сторінку: сегменти, ще не видані пакетами.
       Раніше тут повертався лише перший пакет сторінки, решта втрачалася —
       на файлі зі 100 пакетами/сторінку це давало хибний EOF після ~107. */
    if (d->page_active) {
        const uint8_t *body = io->buf;
        while (d->seg_index < d->seg_n) {
            uint8_t slen = d->segtab[d->seg_index];
            size_t off = d->seg_off;
            if (slen < 255) {
                fo_status st = pkt_append(d, body + off, slen);
                if (st != FO_OK) return st;
                d->seg_index++;
                d->seg_off += slen;
                if (d->seg_index >= d->seg_n) d->page_active = 0;
                if (d->pkt_len == 0) continue; /* порожній пакет пропускаємо */
                *out_packet = d->pkt;
                d->last_granule = (uint64_t)d->page_granule;
                d->last_granule_valid = 1;
                if (out_granule)
                    *out_granule = (d->seg_index >= d->seg_n) ? d->page_granule : -1;
                int64_t plen = (int64_t)d->pkt_len;
                d->pkt_len = 0;
                return plen;
            }
            fo_status st = pkt_append(d, body + off, 255);
            if (st != FO_OK) return st;
            d->seg_index++;
            d->seg_off += 255;
            if (d->seg_index >= d->seg_n) {
                d->page_active = 0;
                break; /* пакет продовжиться наступною сторінкою */
            }
        }
        if (d->page_active) d->page_active = 0; /* всі сегменти по 255 */
    }

    for (;;) {
        if (d->resync) {
            if (!find_capture(io)) return 0; /* EOF */
            d->resync = 0;
            d->started = 0;
            /* find_capture лишає io одразу після "OggS" — відкат на 4
               через io_seek (працює і для callback-джерел із seek). */
            if (!io_seek(io, (int64_t)io->pos - 4)) return 0;
        }

        if (!io_read(io, hdr, 27)) return 0; /* EOF на пів-заголовку */
        if (memcmp(hdr, "OggS", 4) != 0 || hdr[4] != 0) {
            d->resync = 1;
            if (!io_seek(io, (int64_t)io->pos - 27)) return 0;
            continue;
        }

        uint8_t type = hdr[5];
        int64_t page_granule = (int64_t)rd64le(hdr + 6);
        uint32_t serial = rd32le(hdr + 14);
        uint32_t seq = rd32le(hdr + 18);
        uint32_t crc_stored = rd32le(hdr + 22);
        int nseg = hdr[26];

        uint8_t segtab[255];
        if (nseg > 0 && !io_read(io, segtab, (size_t)nseg)) return 0;

        size_t body_len = 0;
        int i;
        for (i = 0; i < nseg; ++i) body_len += segtab[i];

        /* тимчасовий буфер тіла сторінки (перевикористовується) */
        if (!io_ensure_buf(io, body_len)) return FO_OOM;
        if (body_len > 0 && !io_read(io, io->buf, body_len)) return 0;

        /* CRC-перевірка по всій сторінці (поле CRC вважається нульовим) */
        {
            uint8_t crc_hdr[27];
            memcpy(crc_hdr, hdr, 27);
            memset(crc_hdr + 22, 0, 4);
            uint32_t crc = ogg_crc_update(0, crc_hdr, 27);
            crc = ogg_crc_update(crc, segtab, (size_t)nseg);
            crc = ogg_crc_update(crc, io->buf, body_len);
            if (crc != crc_stored) {
                d->resync = 1;
                d->page_active = 0;
                d->pkt_len = 0; /* частковий пакет цієї сторінки недостовірний */
                continue;
            }
        }

        /* Чужий серійник — ігноруємо сторінку цілком. */
        if (d->started && serial != d->serial) continue;
        /* Пропуск сторінки в послідовності: пакет, що збирався, втрачено. */
        if (d->started && seq != d->seq && seq != d->seq + 1) d->pkt_len = 0;
        d->started = 1;
        d->serial = serial;
        d->seq = seq + 1;
        d->granule = (uint64_t)page_granule;

        int is_continuation = (type & 0x01) != 0;
        if (!is_continuation) d->pkt_len = 0; /* пакет не продовжується */
        d->pkt_continued = is_continuation;

        /* Зберегти сторінку як активну: пакети видаються по одному з
           наступних викликів через крок 0 вище, тіло вже в io->buf. */
        memcpy(d->segtab, segtab, (size_t)nseg);
        d->seg_n = nseg;
        d->seg_index = 0;
        d->seg_off = 0;
        d->page_granule = page_granule;
        d->page_active = (nseg > 0);
        /* і одразу обслужити цю ж сторінку (той самий код, що й крок 0) */
        {
            const uint8_t *body = io->buf;
            while (d->page_active && d->seg_index < d->seg_n) {
                uint8_t slen = d->segtab[d->seg_index];
                size_t off = d->seg_off;
                if (slen < 255) {
                    fo_status st = pkt_append(d, body + off, slen);
                    if (st != FO_OK) return st;
                    d->seg_index++;
                    d->seg_off += slen;
                    if (d->seg_index >= d->seg_n) d->page_active = 0;
                    if (d->pkt_len == 0) continue;
                    *out_packet = d->pkt;
                    d->last_granule = (uint64_t)page_granule;
                    d->last_granule_valid = 1;
                    if (out_granule)
                        *out_granule = (d->seg_index >= d->seg_n) ? page_granule : -1;
                    int64_t plen = (int64_t)d->pkt_len;
                    d->pkt_len = 0;
                    return plen;
                }
                fo_status st = pkt_append(d, body + off, 255);
                if (st != FO_OK) return st;
                d->seg_index++;
                d->seg_off += 255;
                if (d->seg_index >= d->seg_n) d->page_active = 0;
            }
        }
        /* усі сегменти по 255 — пакет продовжиться наступною сторінкою */
    }
}

double fo_demux_scan_duration(fo_bytes_io *io,
                              int64_t *out_bytepos, double seek_seconds)
{
    if (!io) return -1.0;
    int64_t saved_pos = (int64_t)io->pos;
    /* Сканування ВСЕГДА стартує з початку джерела: поточна позиція io
       після попереднього відтворення/EOF може бути в кінці, і тоді скан
       не знаходить жодної сторінки. Для no-seek callback-джерел скан
       недоступний — одразу -1 без руху позиції. */
    int seekable = !io->use_src || (io->src.seek != NULL);
    if (!seekable) {
        if (out_bytepos) *out_bytepos = -1;
        return -1.0;
    }
    if (!io_seek(io, 0)) {
        if (out_bytepos) *out_bytepos = -1;
        return -1.0;
    }
    int64_t target_granule = (seek_seconds > 0)
                                 ? (int64_t)(seek_seconds * 48000.0)
                                 : -1;
    int64_t found_pos = -1;
    int64_t last_granule = -1;
    uint8_t hdr[27];

    for (;;) {
        int64_t page_start = (int64_t)io->pos;
        if (!find_capture(io)) break;
        if (!io_seek(io, (int64_t)io->pos - 4)) break;
        page_start = (int64_t)io->pos;
        if (!io_read(io, hdr, 27)) break;
        if (memcmp(hdr, "OggS", 4) != 0 || hdr[4] != 0) {
            /* Відкотитися, щоб не пропустити OggS всередині цих 27 байтів */
            if (!io_seek(io, (int64_t)io->pos - 27)) break;
            continue;
        }
        int nseg = hdr[26];
        uint8_t segtab[255];
        if (nseg > 0 && !io_read(io, segtab, (size_t)nseg)) break;
        size_t body_len = 0;
        int i;
        for (i = 0; i < nseg; ++i) body_len += segtab[i];
        if (!io_ensure_buf(io, body_len)) break;
        if (body_len > 0 && !io_read(io, io->buf, body_len)) break;

        uint32_t crc_stored = rd32le(hdr + 22);
        uint8_t crc_hdr[27];
        memcpy(crc_hdr, hdr, 27);
        memset(crc_hdr + 22, 0, 4);
        uint32_t crc = ogg_crc_update(0, crc_hdr, 27);
        crc = ogg_crc_update(crc, segtab, (size_t)nseg);
        crc = ogg_crc_update(crc, io->buf, body_len);
        if (crc != crc_stored) continue;

        int64_t granule = (int64_t)rd64le(hdr + 6);
        if (granule >= 0) last_granule = granule;
        /* target_granule == -1 (seek на 0 / duration-скан): перша валідна
           сторінка одразу задовольняє granule >= -1 — позиція початку. */
        if (found_pos < 0 && granule >= target_granule)
            found_pos = page_start;
    }

    /* джерело повертаємо туди, де було до сканування */
    (void)io_seek(io, saved_pos);
    if (out_bytepos) *out_bytepos = found_pos;
    if (last_granule < 0) return -1.0;
    return (double)last_granule / 48000.0;
}
