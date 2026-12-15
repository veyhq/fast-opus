/*
 * test_resampler.c — ресемплер: паспортний режим, даунсемпл 48k->44.1k,
 * SNR на синусі 1 кГц (HQ), s16 конверсія з dither не кліпить по нулях.
 */
#include "../src/resampler.h"
#include <stdio.h>
#include <string.h>
#include <math.h>
#include <stdlib.h>

static int failures = 0;
#define CHECK(cond, msg) do { if (!(cond)) { fprintf(stderr, "FAIL: %s\n", msg); ++failures; } } while (0)
#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

static double goertzel_power(const float *x, size_t n, double freq, double rate) {
    double w = 2.0 * M_PI * freq / rate;
    double coeff = 2.0 * cos(w);
    double s0 = 0, s1 = 0, s2 = 0;
    size_t i;
    for (i = 0; i < n; ++i) {
        s0 = x[i] + coeff * s1 - s2;
        s2 = s1; s1 = s0;
    }
    double real = s1 - s2 * cos(w);
    double imag = s2 * sin(w);
    return (real * real + imag * imag) / (double)n;
}

int main(void) {
    /* паспортний: 48k -> 48k копіює без змін у float */
    {
        fo_resampler r;
        CHECK(fo_resampler_init(&r, 48000, 48000, 1, FO_RESAMPLE_FAST, NULL) == FO_OK, "passthrough init");
        float in[4] = {0.1f, -0.2f, 0.3f, 0.0f};
        float out[4] = {0};
        CHECK(fo_resampler_process(&r, in, 4, FO_PCM_FLOAT, out, 4, FO_PCM_FLOAT) == 4, "passthrough count");
        CHECK(memcmp(in, out, sizeof(in)) == 0, "passthrough identity");
        fo_resampler_deinit(&r);
    }

    /* 48k -> 44.1k: кількість виходів ≈ in * 44100/48000 */
    {
        fo_resampler r;
        CHECK(fo_resampler_init(&r, 48000, 44100, 1, FO_RESAMPLE_HQ, NULL) == FO_OK, "hq init");
        enum { N = 4800 };
        float *in = (float *)malloc(N * sizeof(float));
        float *out = (float *)malloc(N * sizeof(float));
        for (int i = 0; i < N; ++i)
            in[i] = 0.5f * sinf(2.0f * (float)M_PI * 1000.0f * (float)i / 48000.0f);
        int64_t produced = fo_resampler_process(&r, in, N, FO_PCM_FLOAT, out, N, FO_PCM_FLOAT);
        double expect = (double)N * 44100.0 / 48000.0;
        CHECK(produced > 0 && fabs((double)produced - expect) < 4.0, "downsample count ~ ratio");
        /* сигнал 1 кГц лишається 1 кГц на виході */
        double p1k = goertzel_power(out, (size_t)produced, 1000.0, 44100.0);
        double p_other = goertzel_power(out, (size_t)produced, 5000.0, 44100.0);
        CHECK(p1k > p_other * 100.0, "1kHz preserved, image suppressed");
        free(in); free(out);
        fo_resampler_deinit(&r);
    }

    /* float -> s16 з dither: тиша не стає кліпом */
    {
        fo_resampler r;
        CHECK(fo_resampler_init(&r, 48000, 48000, 1, FO_RESAMPLE_HQ, NULL) == FO_OK, "dither init");
        float in[64]; memset(in, 0, sizeof(in));
        int16_t out[64];
        int64_t n = fo_resampler_process(&r, in, 64, FO_PCM_FLOAT, out, 64, FO_PCM_S16);
        CHECK(n == 64, "s16 count");
        int anyloud = 0;
        for (int i = 0; i < 64; ++i) if (out[i] > 2 || out[i] < -2) anyloud = 1;
        CHECK(!anyloud, "silence stays near zero with dither");
        fo_resampler_deinit(&r);
    }

    if (failures) { fprintf(stderr, "%d failures\n", failures); return 1; }
    printf("test_resampler: OK\n");
    return 0;
}
