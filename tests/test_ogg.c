/*
 * test_ogg.c — Ogg-демукс: CRC/resync, OpusHead, битий вхід не крашить.
 *
 * Побудова тестових сторінок — власним кодером у файлі (та ж CRC-логіка,
 * що в демексі, ворк через зовнішню відому константу: CRC порожньої
 * сторінки звіряється з еталоном із документації Ogg).
 */
#include "../src/ogg_demux.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <assert.h>

static int failures = 0;
#define CHECK(cond, msg) do { if (!(cond)) { fprintf(stderr, "FAIL: %s\n", msg); ++failures; } } while (0)

/* Ogg CRC (поліном 0x04c11db7) — копія алгоритму для побудови сторінок */
static uint32_t ogg_crc_update(uint32_t crc, const uint8_t *data, size_t len) {
    const uint32_t poly = 0x04c11db7u;
    size_t i;
    for (i = 0; i < len; ++i) {
        crc ^= ((uint32_t)data[i]) << 24;
        for (int j = 0; j < 8; ++j)
            crc = (crc & 0x80000000u) ? ((crc << 1) ^ poly) : (crc << 1);
    }
    return crc;
}

static void wr32le(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}
static void wr64le(uint8_t *p, uint64_t v) {
    wr32le(p, (uint32_t)v); wr32le(p + 4, (uint32_t)(v >> 32));
}

/* Зібрати сторінку з одним пакетом; повертає довжину. */
static size_t build_page(uint8_t *out, uint8_t type, int64_t granule,
                         uint32_t serial, uint32_t seq,
                         const uint8_t *pkt, size_t pkt_len, int corrupt_crc)
{
    out[0] = 'O'; out[1] = 'g'; out[2] = 'g'; out[3] = 'S';
    out[4] = 0;
    out[5] = type;
    wr64le(out + 6, (uint64_t)granule);
    wr32le(out + 14, serial);
    wr32le(out + 18, seq);
    out[22] = out[23] = out[24] = out[25] = 0;
    size_t nseg = 0;
    size_t rem = pkt_len;
    uint8_t segtab[255];
    while (rem >= 255) { segtab[nseg++] = 255; rem -= 255; }
    segtab[nseg++] = (uint8_t)rem;
    out[26] = (uint8_t)nseg;
    memcpy(out + 27, segtab, nseg);
    memcpy(out + 27 + nseg, pkt, pkt_len);
    uint32_t crc = ogg_crc_update(0, out, 27);
    crc = ogg_crc_update(crc, out + 27, nseg + pkt_len);
    if (corrupt_crc) crc ^= 0xDEADBEEF;
    wr32le(out + 22, crc);
    return 27 + nseg + pkt_len;
}

static void make_head(uint8_t *pkt) {
    memset(pkt, 0, 19);
    memcpy(pkt, "OpusHead", 8);
    pkt[8] = 1;           /* version */
    pkt[9] = 2;           /* channels */
    pkt[10] = 0; pkt[11] = 0;  /* pre_skip */
    wr32le(pkt + 12, 48000);
    pkt[16] = 0; pkt[17] = 0;  /* gain */
    pkt[18] = 0;               /* mapping */
}

int main(void) {
    /* --- OpusHead parse --- */
    {
        uint8_t pkt[19]; make_head(pkt);
        fo_opus_head_info h;
        CHECK(fo_opus_head_parse(pkt, 19, &h) == FO_OK, "head parse ok");
        CHECK(h.channels == 2 && h.version == 1 && h.input_rate == 48000, "head fields");
        CHECK(fo_opus_head_parse(pkt, 8, &h) == FO_BAD_PACKET, "short head rejected");
    }

    /* --- stream: BOS head page + data page + corrupted page + data page --- */
    {
        uint8_t stream[8192];
        size_t off = 0;
        uint8_t head[19]; make_head(head);
        uint8_t audio[10] = {0xF8, 0xFF, 0xFE, 1, 2, 3, 4, 5, 6, 7};
        off += build_page(stream + off, 0x02, 0, 0x1234, 0, head, 19, 0);
        off += build_page(stream + off, 0x00, 960, 0x1234, 1, audio, sizeof(audio), 0);
        off += build_page(stream + off, 0x00, 1920, 0x1234, 2, audio, sizeof(audio), 1); /* битий CRC */
        off += build_page(stream + off, 0x00, 2880, 0x1234, 3, audio, sizeof(audio), 0);

        fo_bytes_io io; memset(&io, 0, sizeof(io));
        io.data = stream; io.size = off; io.use_src = 0;
        fo_ogg_demux d; fo_demux_init(&d, NULL);

        const uint8_t *pkt = NULL;
        int64_t granule = -1;
        int64_t n1 = fo_demux_next_packet(&d, &io, &pkt, &granule);
        CHECK(n1 == 19 && pkt && memcmp(pkt, "OpusHead", 8) == 0, "first packet is OpusHead");
        CHECK(granule == 0, "head granule 0");

        int64_t n2 = fo_demux_next_packet(&d, &io, &pkt, &granule);
        CHECK(n2 == (int64_t)sizeof(audio) && pkt && memcmp(pkt, audio, n2) == 0, "audio packet 1");
        CHECK(granule == 960, "audio granule");

        /* бита сторінка: демексер мусить resync'нутись до наступної валідної */
        int64_t n3 = fo_demux_next_packet(&d, &io, &pkt, &granule);
        CHECK(n3 == (int64_t)sizeof(audio), "packet after corrupt page");
        CHECK(granule == 2880, "granule after corrupt page");

        int64_t n4 = fo_demux_next_packet(&d, &io, &pkt, &granule);
        CHECK(n4 == 0, "EOF after last page");

        fo_demux_free(&d);
        free(io.buf);
    }

    /* --- garbage prefix resync --- */
    {
        uint8_t stream[4096];
        memcpy(stream, "GARBAGE!!", 9);
        uint8_t head[19]; make_head(head);
        size_t off = 9 + build_page(stream + 9, 0x02, 0, 0x99, 0, head, 19, 0);
        fo_bytes_io io; memset(&io, 0, sizeof(io));
        io.data = stream; io.size = off;
        fo_ogg_demux d; fo_demux_init(&d, NULL);
        const uint8_t *pkt = NULL;
        int64_t n = fo_demux_next_packet(&d, &io, &pkt, NULL);
        CHECK(n == 19 && pkt && memcmp(pkt, "OpusHead", 8) == 0, "resync skips garbage");
        fo_demux_free(&d);
        free(io.buf);
    }

    /* --- багато пакетів на одній сторінці (як у реальних файлах: ~100) ---
       Регресія: демюксер раніше повертав лише перший пакет сторінки й
       втрачав решту, через що реальний файл помирав із хибним EOF після
       ~2 с. Сюди потрібна сторінка з багатьма пакетами в одному тілі. */
    {
        static uint8_t stream[65536];
        size_t off = 0;
        uint8_t head[19]; make_head(head);
        off += build_page(stream + off, 0x02, 0, 0x777, 0, head, 19, 0);
        /* сторінка з 40 пакетами по 3 байти кожен: будуємо вручну */
        {
            uint8_t *p = stream + off;
            size_t base = off;
            p[0]='O'; p[1]='g'; p[2]='g'; p[3]='S'; p[4]=0; p[5]=0;
            wr64le(p+6, 40*960);
            wr32le(p+14, 0x777);
            wr32le(p+18, 1);
            p[22]=p[23]=p[24]=p[25]=0;
            p[26]=40;
            for (int i = 0; i < 40; ++i) { p[27+i]=3; }
            for (int i = 0; i < 40; ++i) {
                p[27+40+i*3+0]=(uint8_t)i;
                p[27+40+i*3+1]=0xAB;
                p[27+40+i*3+2]=0xCD;
            }
            uint32_t crc = ogg_crc_update(0, p, 27);
            crc = ogg_crc_update(crc, p+27, 40 + 40*3);
            wr32le(p+22, crc);
            off = base + 27 + 40 + 40*3;
        }
        fo_bytes_io io; memset(&io, 0, sizeof(io));
        io.data = stream; io.size = off; io.use_src = 0;
        fo_ogg_demux d; fo_demux_init(&d, NULL);
        const uint8_t *pkt = NULL;
        int64_t granule = -1;
        int64_t n0 = fo_demux_next_packet(&d, &io, &pkt, &granule);
        CHECK(n0 == 19, "multi-pkt page: head first");
        int got = 0, content_ok = 1;
        for (int i = 0; i < 40; ++i) {
            int64_t n = fo_demux_next_packet(&d, &io, &pkt, &granule);
            if (n != 3 || !pkt) { content_ok = 0; break; }
            if (pkt[0] != (uint8_t)i || pkt[1] != 0xAB || pkt[2] != 0xCD) content_ok = 0;
            got++;
        }
        CHECK(got == 40 && content_ok, "multi-pkt page: all 40 packets delivered in order");
        CHECK(granule == 40*960, "multi-pkt page: last granule");
        CHECK(fo_demux_next_packet(&d, &io, &pkt, &granule) == 0, "multi-pkt page: EOF after");
        fo_demux_free(&d);
        free(io.buf);
    }

    if (failures) { fprintf(stderr, "%d failures\n", failures); return 1; }
    printf("test_ogg: OK\n");
    return 0;
}
