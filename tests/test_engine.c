/*
 * test_engine.c — інтеграція без пристрою: push/pull API та open_memory
 * на синтетичному Ogg-стрімі (OpusHead + енкодені пакети синус 20 мс).
 *
 * Перевіряє: створення, push OpusHead через pull-шлях (memory), pull PCM,
 * статистика, duration із скана, seek не падає, битий ввід — коди помилок.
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

/* Ogg CRC + page builder (копія з test_ogg) */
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

/* обліковий алокатор: рахує живі алокації движка */
static long g_alloc_live = 0;
static void *acct_alloc(size_t n, void *u) {
    void *p = malloc(n ? n : 1);
    if (p) { long *c = (long *)u; *c += 1; }
    (void)u;
    return p;
}
static void acct_free(void *p, void *u) {
    if (!p) return;
    { long *c = (long *)u; *c -= 1; }
    free(p);
}

int main(void) {
    /* --- зібрати стрім: OpusHead, OpusTags, 10 пакетів по 20 мс --- */
    int err = OPUS_OK;
    OpusEncoder *enc = opus_encoder_create(48000, 2, OPUS_APPLICATION_AUDIO, &err);
    CHECK(enc != NULL, "encoder");
    opus_encoder_ctl(enc, OPUS_SET_BITRATE(64000));
    float frame[960*2];
    for (int i = 0; i < 960; ++i) {
        float v = 0.4f * sinf(2.0f*(float)M_PI*440.0f*(float)i/48000.0f);
        frame[i*2]=v; frame[i*2+1]=v;
    }
    uint8_t stream[65536];
    size_t off = 0;
    uint8_t head[19]; memset(head,0,sizeof(head));
    memcpy(head,"OpusHead",8); head[8]=1; head[9]=2; wr32le(head+12,48000);
    off += build_page(stream+off, 0x02, 0, 0x42, 0, head, 19);
    const char *tags = "OpusTags";
    /* мінімальний OpusTags: "OpusTags" + vendor_len(0) + count(0) */
    uint8_t tagpkt[16]; memset(tagpkt,0,sizeof(tagpkt));
    memcpy(tagpkt, tags, 8);
    off += build_page(stream+off, 0x00, 0, 0x42, 1, tagpkt, 16);
    for (int p = 0; p < 10; ++p) {
        uint8_t pkt[4096];
        int plen = opus_encode_float(enc, frame, 960, pkt, (opus_int32)sizeof(pkt));
        CHECK(plen > 0, "encode frame");
        if (plen <= 0) break;
        off += build_page(stream+off, 0x00, (int64_t)(p+1)*960, 0x42, (uint32_t)(2+p), pkt, (size_t)plen);
    }
    opus_encoder_destroy(enc);

    /* --- engine pull через memory --- */
    {
        fo_config cfg; memset(&cfg,0,sizeof(cfg));
        cfg.channels = 2; cfg.format = FO_PCM_S16; cfg.target_sample_rate = 48000;
        void *eng = NULL;
        CHECK(fo_create(&eng, &cfg) == FO_OK && eng, "fo_create");
        CHECK(fo_open_memory(eng, stream, off) == FO_OK, "open_memory");
        double dur = fo_get_duration_seconds(eng);
        CHECK(dur > 0.15 && dur < 0.30, "duration from scan ~0.2s");
        int16_t pcm[5760*2];
        uint64_t total = 0;
        for (;;) {
            int64_t n = fo_read_pcm(eng, pcm, 5760);
            if (n == FO_UNDERFLOW) break;
            if (n < 0) break;
            total += (uint64_t)n;
        }
        CHECK(total >= 9000, "decoded ~10 frames worth of PCM");
        fo_stats st; CHECK(fo_get_stats(eng, &st) == FO_OK, "stats");
        CHECK(st.packets_decoded >= 8, "packets_decoded counted");
        /* seek на 0.1 с не повинен падати і позиція оновлюється */
        CHECK(fo_seek_seconds(eng, 0.1) == FO_OK, "seek ok");
        double pos = fo_get_position_seconds(eng);
        CHECK(pos > 0.05 && pos < 0.15, "position after seek");
        fo_destroy(eng);
    }

    /* --- push/pull без джерела: push OpusHead, PLC, read --- */
    {
        fo_config cfg; memset(&cfg,0,sizeof(cfg));
        cfg.channels = 2; cfg.format = FO_PCM_FLOAT; cfg.target_sample_rate = 48000;
        void *eng = NULL;
        CHECK(fo_create(&eng, &cfg) == FO_OK, "create push-mode");
        uint8_t head2[19]; memset(head2,0,sizeof(head2));
        memcpy(head2,"OpusHead",8); head2[8]=1; head2[9]=2; wr32le(head2+12,48000);
        CHECK(fo_push_opus_packet(eng, head2, 19) == FO_OK, "push OpusHead");
        CHECK(fo_decode_plc(eng, 960) == FO_OK, "plc push");
        float buf[960*2];
        int64_t n = fo_read_pcm(eng, buf, 960);
        CHECK(n == 960, "read plc'd pcm");
        /* битий пакет у push */
        uint8_t bad[3] = {0xFF, 0xFF, 0xFF};
        CHECK(fo_push_opus_packet(eng, bad, 3) == FO_BAD_PACKET, "bad packet code");
        fo_destroy(eng);
    }

    /* --- кастомний алокатор: власні буфери движка балансуються до нуля --- */
    {
        long live0 = g_alloc_live;
        fo_config cfg; memset(&cfg,0,sizeof(cfg));
        cfg.channels = 2; cfg.format = FO_PCM_FLOAT; cfg.target_sample_rate = 44100;
        cfg.allocator.alloc = acct_alloc;
        cfg.allocator.free = acct_free;
        cfg.allocator.user = &g_alloc_live;
        void *eng = NULL;
        CHECK(fo_create(&eng, &cfg) == FO_OK && eng, "create with counting allocator");
        CHECK(fo_open_memory(eng, stream, off) == FO_OK, "open with counting allocator");
        (void)fo_read_pcm(eng, NULL, 0);
        /* push OpusHead щоб ініціалізувати decoder/resampler через алокатор */
        {
            uint8_t h2[19]; memset(h2,0,sizeof(h2));
            memcpy(h2,"OpusHead",8); h2[8]=1; h2[9]=2; wr32le(h2+12,48000);
            (void)fo_push_opus_packet(eng, h2, 19);
        }
        fo_destroy(eng);
        /* libopus власні алокації malloc'ом не входять у рахунок; усі
           власні буфери движка (ring, resample, decoder scratched, demux,
           io.buf) мусять звільнитись через алокатор — баланс повертається. */
        CHECK(g_alloc_live == live0, "allocator balance returns to baseline after destroy");
    }

    /* --- double open: друге відкриття на тому самому движку не висить --- */
    {
        fo_config cfg; memset(&cfg,0,sizeof(cfg));
        cfg.channels = 2; cfg.format = FO_PCM_S16; cfg.target_sample_rate = 48000;
        void *eng = NULL;
        CHECK(fo_create(&eng, &cfg) == FO_OK, "create double-open");
        CHECK(fo_open_memory(eng, stream, off) == FO_OK, "open #1");
        CHECK(fo_open_memory(eng, stream, off) == FO_OK, "open #2 replaces source");
        float dummy[4]; (void)dummy;
        int16_t pcm[1920 * 2]; /* стерео: 1920 фреймів = 3840 семплів (ASan ловив переповнення) */
        int64_t n = fo_read_pcm(eng, pcm, 1920);
        CHECK(n > 0, "pcm after double open");
        fo_destroy(eng);
    }

    /* --- mono-потік на стерео-пристрій: upmix дублює канал (L==R) --- */
    {
        /* енкодимо mono 440 Гц, open у stereo движок, читаємо stereo PCM
           і перевіряємо L==R на кожному фреймі (або близько, у межах dither
           при s16-конверсії; тут float — має бути точно рівним). */
        int e2 = OPUS_OK;
        OpusEncoder *menc = opus_encoder_create(48000, 1, OPUS_APPLICATION_AUDIO, &e2);
        CHECK(menc != NULL, "mono encoder");
        if (menc) {
            opus_encoder_ctl(menc, OPUS_SET_BITRATE(32000));
            float mframe[960];
            for (int i = 0; i < 960; ++i)
                mframe[i] = 0.4f * sinf(2.0f*(float)M_PI*440.0f*(float)i/48000.0f);
            uint8_t mstream[16384]; size_t moff = 0;
            uint8_t mhead[19]; memset(mhead,0,sizeof(mhead));
            memcpy(mhead,"OpusHead",8); mhead[8]=1; mhead[9]=1; wr32le(mhead+12,48000);
            moff += build_page(mstream+moff, 0x02, 0, 0x77, 0, mhead, 19);
            for (int p = 0; p < 5; ++p) {
                uint8_t pkt[4096];
                int plen = opus_encode_float(menc, mframe, 960, pkt, (opus_int32)sizeof(pkt));
                CHECK(plen > 0, "mono encode");
                if (plen <= 0) break;
                moff += build_page(mstream+moff, 0x00, (int64_t)(p+1)*960, 0x77, (uint32_t)(1+p), pkt, (size_t)plen);
            }
            opus_encoder_destroy(menc);

            fo_config cfg; memset(&cfg,0,sizeof(cfg));
            cfg.channels = 2; cfg.format = FO_PCM_FLOAT; cfg.target_sample_rate = 48000;
            void *eng = NULL;
            CHECK(fo_create(&eng, &cfg) == FO_OK, "mono->stereo create");
            CHECK(fo_open_memory(eng, mstream, moff) == FO_OK, "mono open");
            float buf[960*2];
            int64_t got = fo_read_pcm(eng, buf, 960);
            CHECK(got == 960, "mono->stereo full frame");
            if (got == 960) {
                int equal = 1;
                double energy = 0;
                for (int i = 0; i < 960; ++i) {
                    if (buf[2*i] != buf[2*i+1]) { equal = 0; break; }
                    energy += (double)buf[2*i]*(double)buf[2*i];
                }
                CHECK(equal, "mono upmix L==R exactly");
                CHECK(energy > 1.0, "mono upmix signal present");
            }
            fo_destroy(eng);
        }
    }

    /* --- безпечність на NULL --- */
    CHECK(fo_create(NULL, NULL) == FO_INVALID_ARG, "null handle rejected");
    fo_destroy(NULL); /* не повинно падати */
    CHECK(fo_read_pcm(NULL, NULL, 0) < 0, "null read safe");
    CHECK(fo_get_duration_seconds(NULL) == -1.0, "null duration safe");

    if (failures) { fprintf(stderr, "%d failures\n", failures); return 1; }
    printf("test_engine: OK\n");
    return 0;
}
