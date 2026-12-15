/*
 * resampler.c — windowed-sinc ресемплер (див. resampler.h).
 *
 * Дві стадії чисто математично:
 *   1) поліфазний FIR: для кожного вихідного фрейму беремо фазу,
 *      звужуємо sinc-вікно (Kaiser), сумуємо за каналами;
 *   2) якщо вихід s16 — конвертуємо з TPDF-dither (незалежний шум).
 * Грецький HY: коли out_rate == in_rate — прямий пас-наскріз (memcpy),
 * жодної фільтрації: нуль втрат і нуль CPU на типовому пристрої 48 кГц.
 */
#include "resampler.h"
#include <math.h>
#include <string.h>
#include <stdlib.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

static void *res_alloc(const fo_allocator *a, size_t n) {
    if (a && a->alloc) return a->alloc(n, a->user);
    return malloc(n);
}
static void res_free(const fo_allocator *a, void *p) {
    if (!p) return;
    if (a && a->alloc && a->free) a->free(p, a->user);
    else free(p);
}

static float bessel_i0(float x) {
    /* Апроксимація I0 для вікон Kaiser (точність достатня для аудіо). */
    float y = x * x / 4.0f;
    float t = 1.0f, sum = 1.0f;
    int k;
    for (k = 1; k < 20; ++k) {
        t *= y / ((float)k * (float)k);
        sum += t;
        if (t < 1e-8f) break;
    }
    return sum;
}

/* xorshift32 для dither — детермінований, без дергання глобального rand. */
typedef struct { uint32_t s; } dither_rng;
static float rng_bipolar(dither_rng *r) {
    r->s ^= r->s << 13;
    r->s ^= r->s >> 17;
    r->s ^= r->s << 5;
    return ((float)(r->s & 0xFFFFu) / 32768.0f - 1.0f);
}

fo_status fo_resampler_init(fo_resampler *r, uint32_t in_rate, uint32_t out_rate,
                            uint32_t channels, fo_resample_quality q,
                            const fo_allocator *alloc)
{
    if (!r || in_rate == 0 || out_rate == 0 || (channels != 1 && channels != 2))
        return FO_INVALID_ARG;
    memset(r, 0, sizeof(*r));
    if (alloc) r->alloc = *alloc;
    r->in_rate = in_rate;
    r->out_rate = out_rate;
    r->channels = channels;
    r->quality = q;

    if (in_rate == out_rate) {
        /* паспортне копіювання, ядро/історія не потрібні */
        r->kernel = NULL;
        r->hist_frames = 64;
        r->history = (float *)res_alloc(&r->alloc,
                                         (size_t)r->hist_frames * channels * sizeof(float));
        if (!r->history) return FO_OOM;
        memset(r->history, 0, (size_t)r->hist_frames * channels * sizeof(float));
        return FO_OK;
    }

    r->phases = (q == FO_RESAMPLE_HQ) ? 32u : 8u;
    r->taps   = (q == FO_RESAMPLE_HQ) ? 96u : 32u;
    /* історія тримає taps/2 попередніх + 1 наступний фрейм запасу */
    r->hist_frames = (r->taps / 2) + 8;

    r->kernel = (float *)res_alloc(&r->alloc, (size_t)r->phases * r->taps * sizeof(float));
    r->history = (float *)res_alloc(&r->alloc,
                                     (size_t)r->hist_frames * channels * sizeof(float));
    if (!r->kernel || !r->history) {
        fo_resampler_deinit(r);
        return FO_OOM;
    }
    memset(r->history, 0, (size_t)r->hist_frames * channels * sizeof(float));

    /* Розрахунок поліфазного windowed-sinc */
    const float beta = 8.0f; /* Kaiser beta: ~85 дБ послаблення образу */
    float scale = (in_rate < out_rate) ? 1.0f : (float)in_rate / (float)out_rate;
    float cutoff = (float)M_PI * (scale > 1.0f ? (1.0f / scale) : 1.0f);
    if (cutoff > (float)M_PI) cutoff = (float)M_PI;
    float i0b = bessel_i0(beta);
    uint32_t p, k;
    for (p = 0; p < r->phases; ++p) {
        float phase = (float)p / (float)r->phases; /* 0..1 зсув */
        float sum_w = 0.0f;
        for (k = 0; k < r->taps; ++k) {
            float t = (float)k - (float)(r->taps / 2 - 1) - phase;
            float sinc = (fabsf(t) < 1e-9f) ? (float)(cutoff / (float)M_PI)
                                            : (float)(sinf(cutoff * t) / ((float)M_PI * t));
            float w = bessel_i0(beta * sqrtf(1.0f - ((2.0f * (float)k / (float)(r->taps - 1)) - 1.0f) *
                                  ((2.0f * (float)k / (float)(r->taps - 1)) - 1.0f))) / i0b;
            float v = sinc * w;
            r->kernel[(size_t)p * r->taps + k] = v;
            sum_w += v;
        }
        /* нормалізація суми одиниці — плоский КЧХ на НЧ */
        if (fabsf(sum_w) > 1e-9f) {
            float inv = 1.0f / sum_w;
            for (k = 0; k < r->taps; ++k) r->kernel[(size_t)p * r->taps + k] *= inv;
        }
    }
    return FO_OK;
}

void fo_resampler_deinit(fo_resampler *r) {
    fo_allocator a;
    if (!r) return;
    memset(&a, 0, sizeof(a));
    a = r->alloc;
    res_free(&a, r->kernel);
    res_free(&a, r->history);
    memset(r, 0, sizeof(*r));
}

void fo_resampler_reset(fo_resampler *r) {
    if (r && r->history)
        memset(r->history, 0, (size_t)r->hist_frames * r->channels * sizeof(float));
    if (r) r->hist_write = 0;
}

int64_t fo_resampler_process(fo_resampler *r,
                             const void *in, size_t in_frames, fo_pcm_format in_fmt,
                             void *out, size_t out_cap_frames, fo_pcm_format out_fmt)
{
    if (!r || !in || !out || out_cap_frames == 0) return FO_INVALID_ARG;
    uint32_t ch = r->channels;
    dither_rng rng = {0x2545F491u};

    /* --- Паспортний режим: та сама частота, лише конвертація формату --- */
    if (r->in_rate == r->out_rate) {
        size_t n = in_frames < out_cap_frames ? in_frames : out_cap_frames;
        if (in_fmt == out_fmt) {
            size_t es = (out_fmt == FO_PCM_FLOAT) ? sizeof(float) : sizeof(int16_t);
            memcpy(out, in, n * ch * es);
        } else if (in_fmt == FO_PCM_FLOAT && out_fmt == FO_PCM_S16) {
            const float *s = (const float *)in;
            int16_t *d = (int16_t *)out;
            size_t i, total = n * ch;
            for (i = 0; i < total; ++i) {
                float v = s[i] + (rng_bipolar(&rng) + rng_bipolar(&rng)) * (0.5f / 32768.0f);
                if (v > 1.0f) v = 1.0f;
                if (v < -1.0f) v = -1.0f;
                d[i] = (int16_t)lrintf(v * 32767.0f);
            }
        } else {
            const int16_t *s = (const int16_t *)in;
            float *d = (float *)out;
            size_t i, total = n * ch;
            for (i = 0; i < total; ++i) d[i] = (float)s[i] / 32768.0f;
        }
        /* pass-through не торкається історії/фази; hist_write тут не рухаємо,
           бо цю гілку ніколи не чергують із поліфазним шляхом (in==out rate
           назавжди для життю стану). */
        return (int64_t)n;
    }

    /* --- Повний поліфазний шлях --- */
    uint64_t step_num = r->in_rate;   /* крок позиції: in_rate/out_rate */
    uint64_t step_den = r->out_rate;

    /* Запишемо вхід у кільцеву історію (float32) */
    float *hist = r->history;
    uint32_t hist_cap = r->hist_frames;
    if (in_fmt == FO_PCM_FLOAT) {
        const float *s = (const float *)in;
        size_t i;
        for (i = 0; i < in_frames; ++i) {
            uint32_t idx = (uint32_t)((r->hist_write + i) % hist_cap);
            memcpy(&hist[(size_t)idx * ch], &s[i * ch], ch * sizeof(float));
        }
    } else {
        const int16_t *s = (const int16_t *)in;
        size_t i;
        uint32_t c;
        for (i = 0; i < in_frames; ++i) {
            uint32_t idx = (uint32_t)((r->hist_write + i) % hist_cap);
            for (c = 0; c < ch; ++c)
                hist[(size_t)idx * ch + c] = (float)s[i * ch + c] / 32768.0f;
        }
    }
    uint64_t hist_end = r->hist_write + in_frames; /* перший вільний фрейм */

    uint64_t pos_num = 0; /* позиція у вхідних фреймах * step_den */
    int64_t produced = 0;
    uint32_t half = r->taps / 2;

    while (produced < (int64_t)out_cap_frames) {
        uint64_t base_frame = pos_num / step_den;             /* цілий фрейм */
        uint32_t frac_num = (uint32_t)(pos_num % step_den);   /* дробова частина */
        /* перетворити дробову частину в індекс фази 0..phases-1 */
        uint32_t phase = (uint32_t)(((uint64_t)frac_num * r->phases) / step_den);
        if (phase >= r->phases) phase = r->phases - 1;

        /* центр ядра: останні half фреймів історії вважаються «минулим» */
        int64_t center = (int64_t)base_frame; /* відносна координата */
        const float *kern = &r->kernel[(size_t)phase * r->taps];

        /* акумулятори по каналах */
        float acc[2] = {0.0f, 0.0f};
        uint32_t c;
        for (c = 0; c < ch; ++c) acc[c] = 0.0f;

        uint32_t k;
        for (k = 0; k < r->taps; ++k) {
            int64_t frame_idx = center - (int64_t)half + (int64_t)k;
            if (frame_idx < 0) continue;
            uint64_t abs_idx = r->hist_write + (uint64_t)frame_idx;
            if (abs_idx >= hist_end) break;
            uint32_t hidx = (uint32_t)(abs_idx % hist_cap);
            const float *fr = &hist[(size_t)hidx * ch];
            float w = kern[k];
            for (c = 0; c < ch; ++c) acc[c] += fr[c] * w;
        }

        /* записати вихід */
        if (out_fmt == FO_PCM_FLOAT) {
            float *d = (float *)out;
            d[(size_t)produced * ch + 0] = acc[0];
            if (ch == 2) d[(size_t)produced * ch + 1] = acc[1];
        } else {
            int16_t *d = (int16_t *)out;
            uint32_t cc;
            for (cc = 0; cc < ch; ++cc) {
                float v = acc[cc] + (rng_bipolar(&rng) + rng_bipolar(&rng)) * (0.5f / 32768.0f);
                if (v > 1.0f) v = 1.0f;
                if (v < -1.0f) v = -1.0f;
                d[(size_t)produced * ch + cc] = (int16_t)lrintf(v * 32767.0f);
            }
        }
        ++produced;

        /* наступний вихідний фрейм: pos += in_rate */
        pos_num += step_num;
        /* якщо центр за межами доступної історії — стоп (решта при наступному блоці) */
        if ((uint64_t)(pos_num / step_den) >= in_frames) break;
        (void)in_frames;
    }

    r->hist_write = hist_end;
    return produced;
}
