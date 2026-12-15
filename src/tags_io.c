/*
 * tags_io.c — запис/читання OpusTags у Ogg-Opus файлі.
 *
 * Запис: читає заголовкові сторінки (OpusHead, потім OpusTags або перша
 * аудіо-сторінка). Якщо OpusTags є — замінює його сторінку новою
 * (успадковує serial/granule, seq лишається). Якщо немає — вставляє
 * нову сторінку після OpusHead із seq = наступним поточним seq, і всі
 * наступні сторінки отримують seq+1 (інакше демюксер бачив би пропуск
 * послідовності й скидав пакет, що збирається). CRC кожної нової/
 * переписаної сторінки перераховується; решта файлу копіюється байт-у-байт.
 *
 * Читання: той самий заголовковий скан без декодування.
 */
#include "fast_opus.h"
#include "ogg_demux.h"
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
/* fopen-хелпер: MSVC — fopen_s без deprecated-попереджень; POSIX — fopen.
   Окрема змінна fp тут не потрібна (інакше f = fo_fopen(..., f) — UB
   за sequence-point, що GCC -Werror справедливо ловив). */
static FILE *fo_fopen(const char *path, const char *mode) {
#ifdef _MSC_VER
    FILE *fp = NULL;
    return fopen_s(&fp, path, mode) == 0 ? fp : NULL;
#else
    return fopen(path, mode);
#endif
}

static uint32_t rd32le(const uint8_t *p) {
    return ((uint32_t)p[0]) | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint64_t rd64le(const uint8_t *p) {
    return ((uint64_t)rd32le(p)) | ((uint64_t)rd32le(p + 4) << 32);
}
static void wr32le(uint8_t *p, uint32_t v) {
    p[0]=(uint8_t)v; p[1]=(uint8_t)(v>>8); p[2]=(uint8_t)(v>>16); p[3]=(uint8_t)(v>>24);
}
static void wr64le(uint8_t *p, uint64_t v) { wr32le(p,(uint32_t)v); wr32le(p+4,(uint32_t)(v>>32)); }

static uint32_t ogg_crc_update(uint32_t crc, const uint8_t *data, size_t len) {
    const uint32_t poly = 0x04c11db7u;
    size_t i;
    for (i = 0; i < len; ++i) {
        crc ^= ((uint32_t)data[i]) << 24;
        int j;
        for (j = 0; j < 8; ++j)
            crc = (crc & 0x80000000u) ? ((crc << 1) ^ poly) : (crc << 1);
    }
    return crc;
}

/* Побудувати сторінку Ogg із одним пакетом; alloc через malloc (викликач free). */
static uint8_t *build_page(uint8_t type, int64_t granule, uint32_t serial, uint32_t seq,
                           const uint8_t *pkt, size_t pkt_len, size_t *out_len) {
    size_t nseg = 0, rem = pkt_len, total;
    uint8_t *out;
    uint32_t crc;
    while (rem >= 255) { nseg++; rem -= 255; }
    nseg++; /* останній сегмент (можливо 0) */
    total = 27 + nseg + pkt_len;
    out = (uint8_t *)malloc(total);
    if (!out) return NULL;
    out[0]='O'; out[1]='g'; out[2]='g'; out[3]='S'; out[4]=0; out[5]=type;
    wr64le(out+6, (uint64_t)granule);
    wr32le(out+14, serial);
    wr32le(out+18, seq);
    out[22]=out[23]=out[24]=out[25]=0;
    out[26]=(uint8_t)nseg;
    {
        size_t k = 0, r = pkt_len;
        while (r >= 255) { out[27+k++] = 255; r -= 255; }
        out[27+k] = (uint8_t)r;
    }
    memcpy(out + 27 + nseg, pkt, pkt_len);
    crc = ogg_crc_update(0, out, 27);
    crc = ogg_crc_update(crc, out + 27, nseg + pkt_len);
    wr32le(out+22, crc);
    *out_len = total;
    return out;
}

static int read_file_bytes(const char *path, uint8_t **out, size_t *out_len) {
    FILE *f = fo_fopen(path, "rb");
    long sz;
    if (!f) return 0;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return 0; }
    sz = ftell(f);
    if (sz < 0 || fseek(f, 0, SEEK_SET) != 0) { fclose(f); return 0; }
    *out = (uint8_t *)malloc(sz > 0 ? (size_t)sz : 1);
    if (!*out) { fclose(f); return 0; }
    if (sz > 0 && fread(*out, 1, (size_t)sz, f) != (size_t)sz) {
        free(*out); *out = NULL; fclose(f); return 0;
    }
    fclose(f);
    *out_len = (size_t)sz;
    return 1;
}

/* Знайти заголовкові сторінки: повертає позиції/поля або FO_NOT_OPEN.
   out_head_end — кінець першої сторінки (OpusHead, може бути BOS+tags разом);
   out_tags_start/len — сторінка OpusTags якщо є; out_first_audio_start — перша не-head/tags сторінка. */
typedef struct {
    size_t head_page_start, head_page_end;
    size_t tags_start, tags_end;   /* 0 якщо немає */
    size_t first_audio_start;      /* 0 якщо файл порожній після заголовків */
    uint32_t serial;
    uint32_t head_seq;
} header_scan_t;

static fo_status scan_header(const uint8_t *buf, size_t len, header_scan_t *hs) {
    size_t pos = 0;
    int seen_head = 0, seen_tags = 0;
    memset(hs, 0, sizeof(*hs));
    while (pos + 27 <= len) {
        /* знайти OggS у майбутньому (resync як у демюксері) */
        size_t i;
        int found = 0;
        for (i = pos; i + 4 <= len; ++i) {
            if (memcmp(buf + i, "OggS", 4) == 0) { found = 1; pos = i; break; }
        }
        if (!found || pos + 27 > len) break;
        {
            uint8_t type = buf[pos+5];
            int nseg = buf[pos+26];
            size_t body = 0, page_end;
            int j;
            for (j = 0; j < nseg; ++j) body += buf[pos+27+j];
            page_end = pos + 27 + (size_t)nseg + body;
            if (page_end > len) break;
            /* перший пакет сторінки: щоб класифікувати head/tags */
            {
                const uint8_t *body_ptr = buf + pos + 27 + nseg;
                size_t first_len = 0;
                int k;
                for (k = 0; k < nseg; ++k) {
                    first_len += buf[pos+27+k];
                    if (buf[pos+27+k] < 255) break;
                }
                if (!seen_head && first_len >= 8 && memcmp(body_ptr, "OpusHead", 8) == 0) {
                    hs->head_page_start = pos;
                    hs->head_page_end = page_end;
                    hs->serial = rd32le(buf + pos + 14);
                    hs->head_seq = rd32le(buf + pos + 18);
                    seen_head = 1;
                } else if (seen_head && !seen_tags && !(type & 0x01) &&
                           first_len >= 8 && memcmp(body_ptr, "OpusTags", 8) == 0) {
                    hs->tags_start = pos;
                    hs->tags_end = page_end;
                    seen_tags = 1;
                } else if (seen_head) {
                    hs->first_audio_start = pos;
                    break;
                }
            }
            pos = page_end;
            if (seen_head && seen_tags) break;
        }
    }
    if (!seen_head) return FO_NOT_OPEN;
    if (!hs->first_audio_start) hs->first_audio_start = len;
    return FO_OK;
}

/* Пакет першої сторінки (для читання тегів): склеїти сегменти цієї сторінки. */
static fo_status read_first_packet_of_page(const uint8_t *buf, size_t len, size_t page_start,
                                           uint8_t **out_pkt, size_t *out_len) {
    int nseg;
    size_t body_len = 0, pos;
    int done = 0;
    if (page_start + 27 > len) return FO_BAD_PACKET;
    nseg = buf[page_start+26];
    {
        int i;
        for (i = 0; i < nseg; ++i) { body_len += buf[page_start+27+i]; if (buf[page_start+27+i] < 255) { done=1; break; } }
    }
    (void)done;
    if (page_start + 27 + (size_t)nseg + body_len > len) return FO_BAD_PACKET;
    /* перший пакет може продовжуватися на наступних сторінках — для заголовкових
       OpusTags на практиці одна сторінка; якщо ні, склеїмо всі сегменти сторінки */
    *out_pkt = (uint8_t *)malloc(body_len > 0 ? body_len : 1);
    if (!*out_pkt) return FO_OOM;
    memcpy(*out_pkt, buf + page_start + 27 + nseg, body_len);
    /* обрізати до першого завершеного пакета */
    {
        size_t acc = 0; int i;
        for (i = 0; i < nseg; ++i) {
            acc += buf[page_start+27+i];
            if (buf[page_start+27+i] < 255) break;
        }
        body_len = acc;
        pos = page_start + 27 + nseg;
        (void)pos;
    }
    *out_len = body_len;
    return FO_OK;
}

fo_status fo_tags_read_file(const char *path, fo_tags *out) {
    uint8_t *buf = NULL;
    size_t len = 0;
    header_scan_t hs;
    uint8_t *pkt = NULL;
    size_t pkt_len = 0;
    fo_status st;
    if (!path || !out) return FO_INVALID_ARG;
    if (!read_file_bytes(path, &buf, &len)) return FO_NOT_OPEN;
    st = scan_header(buf, len, &hs);
    if (st == FO_OK && hs.tags_start) {
        /* OpusTags пакет може бути multi-page — для читання склеюємо через демюксер-логіку:
           спрощено: перша сторінка містить увесь пакет у типових енкодерів */
        st = read_first_packet_of_page(buf, len, hs.tags_start, &pkt, &pkt_len);
        if (st == FO_OK) {
            st = fo_opus_tags_parse(pkt, pkt_len, out);
            free(pkt);
        }
    } else if (st == FO_OK) st = FO_NOT_OPEN; /* тегів немає */
    free(buf);
    return st;
}

/* Запис тегів із ПЕРЕДАНИМ ПАКЕТОМ напряму (для LYRICS, що не влазить
   у value[256]): та сама заголовкова логіка, що й fo_tags_write_file,
   але пакет будує викликувач. */
fo_status fo_tags_write_packet_file(const char *path, const uint8_t *pkt, size_t pkt_len) {
    uint8_t *buf = NULL;
    size_t len = 0;
    header_scan_t hs;
    fo_status st;
    uint8_t *new_page = NULL;
    size_t new_page_len = 0;
    FILE *f;
    if (!path || !pkt || pkt_len == 0) return FO_INVALID_ARG;
    if (!read_file_bytes(path, &buf, &len)) return FO_NOT_OPEN;
    st = scan_header(buf, len, &hs);
    if (st != FO_OK) { free(buf); return st; }
    if (hs.tags_start) {
        uint32_t tseq = rd32le(buf + hs.tags_start + 18);
        int64_t tgran = (int64_t)rd64le(buf + hs.tags_start + 6);
        new_page = build_page(0x00, tgran, hs.serial, tseq, pkt, pkt_len, &new_page_len);
        if (!new_page) { free(buf); return FO_OOM; }
        f = fo_fopen(path, "wb");
        if (!f) { free(buf); free(new_page); return FO_NOT_OPEN; }
        if (hs.tags_start > 0) fwrite(buf, 1, hs.tags_start, f);
        fwrite(new_page, 1, new_page_len, f);
        if (hs.tags_end < len) fwrite(buf + hs.tags_end, 1, len - hs.tags_end, f);
        fclose(f);
        free(new_page);
    } else {
        new_page = build_page(0x00, 0, hs.serial, hs.head_seq + 1, pkt, pkt_len, &new_page_len);
        if (!new_page) { free(buf); return FO_OOM; }
        f = fo_fopen(path, "wb");
        if (!f) { free(buf); free(new_page); return FO_NOT_OPEN; }
        fwrite(buf, 1, hs.head_page_end, f);
        fwrite(new_page, 1, new_page_len, f);
        {
            size_t pos = hs.head_page_end;
            while (pos + 27 <= len) {
                size_t page_start = pos;
                int nseg = buf[pos+26];
                size_t body = 0, page_end;
                int j;
                for (j = 0; j < nseg; ++j) body += buf[pos+27+j];
                page_end = pos + 27 + (size_t)nseg + body;
                if (page_end > len) { fwrite(buf + pos, 1, len - pos, f); break; }
                {
                    size_t plen = page_end - page_start;
                    uint8_t *tmp = (uint8_t *)malloc(plen);
                    uint32_t crc;
                    if (!tmp) { fclose(f); free(buf); free(new_page); return FO_OOM; }
                    memcpy(tmp, buf + page_start, plen);
                    wr32le(tmp + 18, rd32le(tmp + 18) + 1);
                    tmp[22]=tmp[23]=tmp[24]=tmp[25]=0;
                    crc = ogg_crc_update(0, tmp, 27);
                    crc = ogg_crc_update(crc, tmp + 27, plen - 27);
                    wr32le(tmp+22, crc);
                    fwrite(tmp, 1, plen, f);
                    free(tmp);
                }
                pos = page_end;
            }
        }
        fclose(f);
        free(new_page);
    }
    free(buf);
    return FO_OK;
}

fo_status fo_tags_write_file(const char *path, const fo_tags *tags) {
    uint8_t *buf = NULL, *tags_pkt = NULL;
    size_t len = 0, tags_len = 0;
    header_scan_t hs;
    fo_status st;
    uint8_t *new_page = NULL;
    size_t new_page_len = 0;
    FILE *f;
    if (!path || !tags) return FO_INVALID_ARG;
    st = fo_opus_tags_build(tags, &tags_pkt, &tags_len, NULL);
    if (st != FO_OK) return st;
    if (!read_file_bytes(path, &buf, &len)) { free(tags_pkt); return FO_NOT_OPEN; }
    st = scan_header(buf, len, &hs);
    if (st != FO_OK) { free(buf); free(tags_pkt); return st; }

    if (hs.tags_start) {
        /* Заміна: нова сторінка успадковує serial/seq/granule старої */
        uint32_t tseq = rd32le(buf + hs.tags_start + 18);
        int64_t tgran = (int64_t)rd64le(buf + hs.tags_start + 6);
        new_page = build_page(0x00, tgran, hs.serial, tseq,
                              tags_pkt, tags_len, &new_page_len);
        if (!new_page) { free(buf); free(tags_pkt); return FO_OOM; }
        f = fo_fopen(path, "wb");
        if (!f) { free(buf); free(tags_pkt); free(new_page); return FO_NOT_OPEN; }
        if (hs.tags_start > 0) fwrite(buf, 1, hs.tags_start, f);
        fwrite(new_page, 1, new_page_len, f);
        if (hs.tags_end < len) fwrite(buf + hs.tags_end, 1, len - hs.tags_end, f);
        fclose(f);
        free(new_page);
    } else {
        /* Вставка після OpusHead: seq = head_seq+1, усі наступні seq +=1 */
        new_page = build_page(0x00, 0, hs.serial, hs.head_seq + 1,
                              tags_pkt, tags_len, &new_page_len);
        if (!new_page) { free(buf); free(tags_pkt); return FO_OOM; }
        f = fo_fopen(path, "wb");
        if (!f) { free(buf); free(tags_pkt); free(new_page); return FO_NOT_OPEN; }
        fwrite(buf, 1, hs.head_page_end, f);
        fwrite(new_page, 1, new_page_len, f);
        /* решта файлу із seq+1: переписуємо лише seq-поля і CRC кожної сторінки */
        {
            size_t pos = hs.head_page_end;
            while (pos + 27 <= len) {
                size_t page_start = pos;
                int nseg = buf[pos+26];
                size_t body = 0, page_end;
                int j;
                for (j = 0; j < nseg; ++j) body += buf[pos+27+j];
                page_end = pos + 27 + (size_t)nseg + body;
                if (page_end > len) { fwrite(buf + pos, 1, len - pos, f); break; }
                {
                    /* копія сторінки в буфер, правимо seq і CRC */
                    size_t plen = page_end - page_start;
                    uint8_t *tmp = (uint8_t *)malloc(plen);
                    uint32_t crc;
                    if (!tmp) { fclose(f); free(buf); free(tags_pkt); free(new_page); return FO_OOM; }
                    memcpy(tmp, buf + page_start, plen);
                    wr32le(tmp + 18, rd32le(tmp + 18) + 1);
                    tmp[22]=tmp[23]=tmp[24]=tmp[25]=0;
                    crc = ogg_crc_update(0, tmp, 27);
                    crc = ogg_crc_update(crc, tmp + 27, plen - 27);
                    wr32le(tmp+22, crc);
                    fwrite(tmp, 1, plen, f);
                    free(tmp);
                }
                pos = page_end;
            }
            if (pos < len && hs.first_audio_start == pos) {
                /* хвіст уже записано у циклі; нічого */
            }
        }
        fclose(f);
        free(new_page);
    }
    free(buf);
    free(tags_pkt);
    return FO_OK;
}
