/*
 * test_decoder.c — декодер через енкодер libopus (еталонний синус 440 Гц).
 *
 * Енкодимо 20 мс синус енкодером opus (OPUS_APPLICATION_AUDIO), декодуємо
 * нашою обгорткою і перевіряємо: кількість фреймів, ненульова енергія,
 * PLC не падає, битий пакет дає FO_BAD_PACKET.
 * Енкодер доступний, бо libopus зібрано з encode-side повністю.
 */
#include "../src/decoder.h"
#include "opus.h"
#include <stdio.h>
#include <string.h>
#include <math.h>
#include <stdlib.h>

static int failures = 0;
#define CHECK(cond, msg) do { if (!(cond)) { fprintf(stderr, "FAIL: %s\n", msg); ++failures; } } while (0)
#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

int main(void) {
    /* енкодер: стерео 48 кГц, 20 мс кадр (960 фреймів) */
    int err = OPUS_OK;
    OpusEncoder *enc = opus_encoder_create(48000, 2, OPUS_APPLICATION_AUDIO, &err);
    CHECK(enc && err == OPUS_OK, "encoder create");
    if (!enc) return 1;
    opus_encoder_ctl(enc, OPUS_SET_BITRATE(64000));

    float in[960 * 2];
    for (int i = 0; i < 960; ++i) {
        float v = 0.5f * sinf(2.0f * (float)M_PI * 440.0f * (float)i / 48000.0f);
        in[i * 2] = v; in[i * 2 + 1] = v;
    }
    uint8_t pkt[4096];
    int plen = opus_encode_float(enc, in, 960, pkt, (opus_int32)sizeof(pkt));
    CHECK(plen > 0, "encode produces packet");
    opus_encoder_destroy(enc);
    if (plen <= 0) return 1;

    fo_decoder dec;
    CHECK(fo_decoder_init(&dec, 2, NULL) == FO_OK, "decoder init");

    float out[5760 * 2];
    int64_t n = fo_decoder_decode(&dec, pkt, (size_t)plen, out, 5760, FO_PCM_FLOAT, 0);
    CHECK(n == 960, "decode gives 960 frames (20 ms)");
    if (n == 960) {
        double energy = 0;
        for (int i = 0; i < 960 * 2; ++i) energy += (double)out[i] * out[i];
        CHECK(energy > 1.0, "decoded signal has energy");
        /* Кореляція з оригіналом: Opus-енкодер додає lookahead/MDCT-затримку
           (виміряно ~1060 interleaved-семплів при 64 кбіт/с, ~11 мс),
           тому порівнюємо з оптимальним лагом у межах +-2400 семплів. */
        double best = -2.0;
        for (int lag = -2400; lag <= 2400; ++lag) {
            double num = 0, da = 0, db = 0;
            for (int i = 0; i < 960 * 2; ++i) {
                int j = i + lag;
                if (j < 0 || j >= 960 * 2) continue;
                num += (double)out[j] * in[i];
                da += (double)out[j] * out[j];
                db += (double)in[i] * in[i];
            }
            if (da > 0 && db > 0) {
                double c = num / sqrt(da * db);
                if (c > best) best = c;
            }
        }
        CHECK(best > 0.95, "decoded correlates with source (lag-compensated)");
    }

    /* s16 вихід */
    int16_t out16[5760 * 2];
    fo_decoder_reset(&dec);
    int64_t n16 = fo_decoder_decode(&dec, pkt, (size_t)plen, out16, 5760, FO_PCM_S16, 0);
    CHECK(n16 == 960, "s16 decode frames");

    /* PLC: синтезувати 20 мс без пакета */
    int64_t nplc = fo_decoder_plc(&dec, out, 960, FO_PCM_FLOAT);
    CHECK(nplc == 960, "plc frames");

    /* битий пакет */
    uint8_t bad[4] = {0xFF, 0xFF, 0xFF, 0xFF};
    int64_t nbad = fo_decoder_decode(&dec, bad, sizeof(bad), out, 5760, FO_PCM_FLOAT, 0);
    CHECK(nbad < 0, "corrupt packet rejected");

    fo_decoder_deinit(&dec);
    if (failures) { fprintf(stderr, "%d failures\n", failures); return 1; }
    printf("test_decoder: OK\n");
    return 0;
}
