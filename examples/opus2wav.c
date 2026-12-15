/*
 * opus2wav.c — CLI: .opus (Ogg) -> .wav (PCM s16, 48 кГц на виході).
 *
 * Використання: opus2wav <input.opus> <output.wav>
 * Це еталонний шлях движка без аудіопристрою — для перевірки декодера
 * і порівняння з libopus `opusdec` (побітова сума WAV).
 */
#include "fast_opus.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

static void put_u32le(FILE *f, uint32_t v) {
    uint8_t b[4] = {(uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16), (uint8_t)(v >> 24)};
    fwrite(b, 1, 4, f);
}
static void put_u16le(FILE *f, uint16_t v) {
    uint8_t b[2] = {(uint8_t)v, (uint8_t)(v >> 8)};
    fwrite(b, 1, 2, f);
}
static void write_wav_header(FILE *f, uint32_t channels, uint32_t rate, uint32_t data_bytes) {
    fwrite("RIFF", 1, 4, f);
    put_u32le(f, 36 + data_bytes);
    fwrite("WAVE", 1, 4, f);
    fwrite("fmt ", 1, 4, f);
    put_u32le(f, 16);
    put_u16le(f, 1);                 /* PCM */
    put_u16le(f, (uint16_t)channels);
    put_u32le(f, rate);
    put_u32le(f, rate * channels * 2);   /* byte rate */
    put_u16le(f, (uint16_t)(channels * 2)); /* block align */
    put_u16le(f, 16);                /* bits per sample */
    fwrite("data", 1, 4, f);
    put_u32le(f, data_bytes);
}

static uint8_t *read_all(const char *path, size_t *out_len) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz < 0) { fclose(f); return NULL; }
    uint8_t *buf = (uint8_t *)malloc((size_t)sz ? (size_t)sz : 1);
    if (!buf) { fclose(f); return NULL; }
    if (sz > 0 && fread(buf, 1, (size_t)sz, f) != (size_t)sz) {
        free(buf); fclose(f); return NULL;
    }
    fclose(f);
    *out_len = (size_t)sz;
    return buf;
}

int main(int argc, char **argv) {
    if (argc != 3) {
        fprintf(stderr, "usage: %s <input.opus> <output.wav>\n", argv[0]);
        return 2;
    }
    size_t len = 0;
    uint8_t *data = read_all(argv[1], &len);
    if (!data) { fprintf(stderr, "cannot read %s\n", argv[1]); return 1; }

    fo_config cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.channels = 2;
    cfg.format = FO_PCM_S16;
    cfg.target_sample_rate = 48000;
    cfg.quality = FO_RESAMPLE_HQ;

    void *eng = NULL;
    fo_status st = fo_create(&eng, &cfg);
    if (st != FO_OK) { fprintf(stderr, "fo_create failed %d\n", st); free(data); return 1; }
    st = fo_open_memory(eng, data, len);
    if (st != FO_OK) { fprintf(stderr, "fo_open_memory failed %d\n", st); fo_destroy(eng); free(data); return 1; }

    FILE *out = fopen(argv[2], "wb");
    if (!out) { fprintf(stderr, "cannot write %s\n", argv[2]); fo_destroy(eng); free(data); return 1; }

    /* заголовок WAV запишемо в кінці з реальним розміром (простіше: placeholder + seek) */
    write_wav_header(out, 2, 48000, 0xFFFFFFFFu);

    int16_t pcm[4800 * 2];
    uint64_t total_frames = 0;
    uint64_t total_bytes = 0;
    for (;;) {
        int64_t n = fo_read_pcm(eng, pcm, 4800);
        if (n == FO_UNDERFLOW) break;
        if (n < 0) break;
        fwrite(pcm, sizeof(int16_t) * 2, (size_t)n, out);
        total_frames += (uint64_t)n;
        total_bytes += (uint64_t)n * 2 * 2;
    }

    fo_stats stats;
    fo_get_stats(eng, &stats);
    double dur = fo_get_duration_seconds(eng);
    fprintf(stderr, "opus2wav: frames=%llu bytes=%llu decoded=%llu dropped=%llu duration=%.3f\n",
            (unsigned long long)total_frames,
            (unsigned long long)total_bytes,
            (unsigned long long)stats.packets_decoded,
            (unsigned long long)stats.packets_dropped,
            dur);

    /* переписати заголовок з реальним розміром */
    fseek(out, 0, SEEK_SET);
    write_wav_header(out, 2, 48000, (uint32_t)total_bytes);
    fclose(out);
    fo_destroy(eng);
    free(data);
    return 0;
}
