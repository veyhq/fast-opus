/*
 * test_tags.c — OpusTags round-trip: запис власних тегів у файл і читання назад.
 *
 * Будує мінімальний Ogg-Opus файл у памʼяті (OpusHead + 2 аудіо-сторінки
 * з енкодер-пакетами), пише теги через fo_tags_write_file на тимчасовий
 * файл, читає fo_tags_read_file і fo_get_tags через движок, перевіряє:
 *   - відомі поля (title/artist/album/date/replaygain),
 *   - довільні custom KEY=VALUE,
 *   - що аудіо після запису декодується з тим самим checksum,
 *   - повторний запис замінює, а не дублює сторінку тегів.
 */
#include "fast_opus.h"
#include "opus.h"
#include <stdio.h>
#include <string.h>
#include <math.h>
#include <stdlib.h>

static int failures = 0;
#define CHECK(cond, msg) do { if (!(cond)) { fprintf(stderr, "FAIL: %s (%s:%d)\n", msg, __FILE__, __LINE__); ++failures; } } while (0)
#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

static uint32_t ogg_crc_update(uint32_t crc, const uint8_t *data, size_t len) {
    const uint32_t poly = 0x04c11db7u;
    for (size_t i = 0; i < len; ++i) {
        crc ^= ((uint32_t)data[i]) << 24;
        for (int j = 0; j < 8; ++j) crc = (crc & 0x80000000u) ? ((crc << 1) ^ poly) : (crc << 1);
    }
    return crc;
}
static void wr32le(uint8_t *p, uint32_t v) { p[0]=(uint8_t)v; p[1]=(uint8_t)(v>>8); p[2]=(uint8_t)(v>>16); p[3]=(uint8_t)(v>>24); }
static void wr64le(uint8_t *p, uint64_t v) { wr32le(p,(uint32_t)v); wr32le(p+4,(uint32_t)(v>>32)); }

static size_t build_page(uint8_t *out, uint8_t type, int64_t granule, uint32_t serial, uint32_t seq,
                         const uint8_t *pkt, size_t pkt_len) {
    out[0]='O'; out[1]='g'; out[2]='g'; out[3]='S'; out[4]=0; out[5]=type;
    wr64le(out+6,(uint64_t)granule); wr32le(out+14,serial); wr32le(out+18,seq);
    out[22]=out[23]=out[24]=out[25]=0;
    size_t nseg = 0, rem = pkt_len;
    uint8_t segtab[255];
    while (rem >= 255) { segtab[nseg++] = 255; rem -= 255; }
    segtab[nseg++] = (uint8_t)rem;
    out[26] = (uint8_t)nseg;
    memcpy(out+27, segtab, nseg);
    memcpy(out+27+nseg, pkt, pkt_len);
    uint32_t crc = ogg_crc_update(0, out, 27);
    crc = ogg_crc_update(crc, out+27, nseg+pkt_len);
    wr32le(out+22, crc);
    return 27+nseg+pkt_len;
}

static uint64_t decode_checksum(const char *path, long *frames_out) {
    fo_config cfg; memset(&cfg,0,sizeof(cfg));
    cfg.channels = 2; cfg.format = FO_PCM_S16; cfg.target_sample_rate = 48000;
    void *eng = NULL;
    uint64_t h = 1469598103934665603ULL;
    long total = 0;
    if (fo_create(&eng, &cfg) != FO_OK) return 0;
    if (fo_open_file(eng, path) != FO_OK) { fo_destroy(eng); return 0; }
    short buf[5760*2];
    for (;;) {
        int64_t n = fo_read_pcm(eng, buf, 5760);
        if (n <= 0) break;
        const uint8_t *b = (const uint8_t *)buf;
        for (int i = 0; i < n*2*(int)sizeof(short); ++i) { h ^= b[i]; h *= 1099511628211ULL; }
        total += n;
    }
    fo_destroy(eng);
    if (frames_out) *frames_out = total;
    return h;
}

int main(void) {
    /* --- зібрати мінімальний файл: OpusHead + 3 стерео-пакети по 20 мс --- */
    int err = OPUS_OK;
    OpusEncoder *enc = opus_encoder_create(48000, 2, OPUS_APPLICATION_AUDIO, &err);
    CHECK(enc != NULL, "encoder");
    opus_encoder_ctl(enc, OPUS_SET_BITRATE(64000));
    float frame[960*2];
    for (int i = 0; i < 960; ++i) {
        float v = 0.3f * sinf(2.0f*(float)M_PI*440.0f*(float)i/48000.0f);
        frame[i*2]=v; frame[i*2+1]=v;
    }
    static uint8_t stream[16384];
    size_t off = 0;
    uint8_t head[19]; memset(head,0,sizeof(head));
    memcpy(head,"OpusHead",8); head[8]=1; head[9]=2; wr32le(head+12,48000); head[10]=312; /* pre_skip */
    off += build_page(stream+off, 0x02, 0, 0x4242, 0, head, 19);
    for (int p = 0; p < 3; ++p) {
        uint8_t pkt[4096];
        int plen = opus_encode_float(enc, frame, 960, pkt, 4096);
        CHECK(plen > 0, "encode");
        if (plen <= 0) break;
        off += build_page(stream+off, 0x00, (int64_t)(p+1)*960, 0x4242, (uint32_t)(1+p), pkt, (size_t)plen);
    }
    opus_encoder_destroy(enc);

    const char *path = "test_tags_tmp.opus";
    FILE *f = fopen(path, "wb");
    CHECK(f != NULL, "tmp file create");
    if (f) { fwrite(stream, 1, off, f); fclose(f); }

    /* еталонний checksum аудіо ДО запису тегів */
    long fr0 = 0;
    uint64_t h0 = decode_checksum(path, &fr0);
    CHECK(fr0 > 0 && h0 != 1469598103934665603ULL, "audio decodes before tagging");

    /* --- записати власні теги --- */
    {
        fo_tags t; memset(&t, 0, sizeof(t));
        strcpy(t.vendor, "fast-opus-test/1.0");
        strcpy(t.title, "My Song 2026");
        strcpy(t.artist, "The Tester");
        strcpy(t.album, "Roundtrip");
        strcpy(t.date, "2026-12-15");
        t.replay_gain_db = -6.5;
        strcpy(t.custom[0].key, "comment");
        strcpy(t.custom[0].value, "written by test_tags");
        strcpy(t.custom[1].key, "ISRC");
        strcpy(t.custom[1].value, "XX-000-26-00001");
        t.custom_count = 2;
        CHECK(fo_tags_write_file(path, &t) == FO_OK, "write tags");
    }

    /* --- прочитати напряму --- */
    {
        fo_tags t;
        CHECK(fo_tags_read_file(path, &t) == FO_OK, "read tags back");
        CHECK(strcmp(t.title, "My Song 2026") == 0, "title roundtrip");
        CHECK(strcmp(t.artist, "The Tester") == 0, "artist roundtrip");
        CHECK(strcmp(t.album, "Roundtrip") == 0, "album roundtrip");
        CHECK(strcmp(t.date, "2026-12-15") == 0, "date roundtrip");
        CHECK(strcmp(t.vendor, "fast-opus-test/1.0") == 0, "vendor roundtrip");
        CHECK(fabs(t.replay_gain_db - (-6.5)) < 0.01, "replaygain roundtrip");
        CHECK(t.custom_count >= 2, "custom count");
        int found_comment = 0, found_isrc = 0;
        for (uint32_t i = 0; i < t.custom_count && i < FO_MAX_CUSTOM_TAGS; ++i) {
            if (strcmp(t.custom[i].key, "COMMENT") == 0 &&
                strcmp(t.custom[i].value, "written by test_tags") == 0) found_comment = 1;
            if (strcmp(t.custom[i].key, "ISRC") == 0 &&
                strcmp(t.custom[i].value, "XX-000-26-00001") == 0) found_isrc = 1;
        }
        CHECK(found_comment, "custom COMMENT roundtrip (upper-cased key)");
        CHECK(found_isrc, "custom ISRC roundtrip");
    }

    /* --- прочитати через движок (fo_get_tags після першого pull) --- */
    {
        fo_config cfg; memset(&cfg,0,sizeof(cfg));
        cfg.channels = 2; cfg.format = FO_PCM_S16; cfg.target_sample_rate = 48000;
        void *eng = NULL;
        CHECK(fo_create(&eng, &cfg) == FO_OK, "engine create for tags");
        CHECK(fo_open_file(eng, path) == FO_OK, "engine open tagged file");
        short buf[1920*2];
        (void)fo_read_pcm(eng, buf, 1920); /* pull запускає парсинг тегів */
        fo_tags t;
        CHECK(fo_get_tags(eng, &t) == FO_OK, "fo_get_tags after pull");
        CHECK(strcmp(t.title, "My Song 2026") == 0, "engine title");
        fo_destroy(eng);
    }

    /* --- аудіо після запису не постраждало --- */
    {
        long fr1 = 0;
        uint64_t h1 = decode_checksum(path, &fr1);
        CHECK(h1 == h0, "audio checksum unchanged after tagging");
        CHECK(fr1 == fr0, "frame count unchanged after tagging");
    }

    /* --- повторний запис замінює (не дублює) теги --- */
    {
        fo_tags t; memset(&t, 0, sizeof(t));
        strcpy(t.title, "Second Title");
        CHECK(fo_tags_write_file(path, &t) == FO_OK, "rewrite tags");
        fo_tags r;
        CHECK(fo_tags_read_file(path, &r) == FO_OK, "read rewritten tags");
        CHECK(strcmp(r.title, "Second Title") == 0, "title replaced");
        CHECK(r.artist[0] == '\0', "old artist gone after replace");
    }

    /* --- неіснуючий файл --- */
    {
        fo_tags t;
        CHECK(fo_tags_read_file("definitely_missing_12345.opus", &t) == FO_NOT_OPEN, "missing file -> NOT_OPEN");
        CHECK(fo_tags_write_file("definitely_missing_12345.opus", &t) == FO_NOT_OPEN, "write missing -> NOT_OPEN");
    }

    remove(path);
    if (failures) { fprintf(stderr, "%d failures\n", failures); return 1; }
    printf("test_tags: OK\n");
    return 0;
}
