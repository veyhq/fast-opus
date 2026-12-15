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
        /* Паспортне копіювання: ядро й історія не потрібні взагалі
           (раніше виділялось/занулялось 64 кадри історії, що ніколи
           не читалась у цій гілці process()). */
        r->kernel = NULL;
        r->history = NULL;
        r->hist_frames = 0;
        r->hist_write = 0;
        return FO_OK;
    }

    r->phases = (q == FO_RESAMPLE_HQ) ? 32u : 8u;
    r->taps   = (q == FO_RESAMPLE_HQ) ? 96u : 32u;
    /* Історія тримає повне вікно taps + запас: стримінгові центри ядер
       можуть лежати майже на межі блоку, і half-вікна taps/2 не вистачає. */
    r->hist_frames = r->taps + 64;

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
    if (r && r->history && r->hist_frames > 0)
        memset(r->history, 0, (size_t)r->hist_frames * r->channels * sizeof(float));
    if (r) { r->hist_write = 0; r->phase_num = 0; r->consumed_in = 0; }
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

    /* По-кадровий запис у кільцеву історію + генерація виходів на ходу:
       писати весь блок перед генерацією не можна — блок більший за кільце
       витісняв би власні ранні кадри до того, як ядра їх прочитають. */
    float *hist = r->history;
    uint32_t hist_cap = r->hist_frames;
    uint64_t hist_end = r->hist_write + in_frames; /* перший вільний фрейм */

    /* Стримінгова фаза: r->phase_num — абсолютна позиція наступного виходу
       у вхідних фреймах * out_rate; r->consumed_in — скільки входу вже
       спожито (для межі доступності). Координати ядер абсолютні, тому
       вікно не обрізається на межах блоків. */
    uint64_t pos_num = r->phase_num;
    int64_t produced = 0;
    uint32_t half = r->taps / 2;
    size_t in_i = 0;

    while (produced < (int64_t)out_cap_frames) {
        /* Дозаписати вхід до кадру, що покриває центр наступного виходу */
        while (in_i < in_frames && (pos_num / step_den) >= r->hist_write + in_i) {
            uint64_t wpos = r->hist_write + in_i;
            uint32_t idx = (uint32_t)(wpos % hist_cap);
            if (in_fmt == FO_PCM_FLOAT) {
                const float *s = (const float *)in;
                memcpy(&hist[(size_t)idx * ch], &s[in_i * ch], ch * sizeof(float));
            } else {
                const int16_t *s = (const int16_t *)in;
                uint32_t c;
                for (c = 0; c < ch; ++c)
                    hist[(size_t)idx * ch + c] = (float)s[in_i * ch + c] / 32768.0f;
            }
            in_i++;
        }
        uint64_t base_frame = pos_num / step_den;             /* цілий фрейм (абсолютний) */
        uint32_t frac_num = (uint32_t)(pos_num % step_den);   /* дробова частина */
        uint32_t phase = (uint32_t)(((uint64_t)frac_num * r->phases) / step_den);
        if (phase >= r->phases) phase = r->phases - 1;

        /* Вихід доступний, коли центр ядра вже в межах записаного входу.
           Майбутні тапи за hist_end просто пропускаються (вікно звужується
           на межі потоку) — як у старій логіці, але фаза лишається
           стримінговою, тож наступний блок не повторює цю роботу. */
        if (base_frame >= hist_end) break;

        int64_t center = (int64_t)base_frame; /* абсолютна координата */
        const float *kern = &r->kernel[(size_t)phase * r->taps];

        float acc[2] = {0.0f, 0.0f};
        uint32_t c;
        for (c = 0; c < ch; ++c) acc[c] = 0.0f;

        uint32_t k;
        for (k = 0; k < r->taps; ++k) {
            int64_t frame_idx = center - (int64_t)half + (int64_t)k;
            if (frame_idx < 0) continue;
            uint64_t abs_idx = (uint64_t)frame_idx;
            if (abs_idx >= r->hist_write + in_i) break; /* ще не записано */
            if (abs_idx + hist_cap <= r->hist_write) continue; /* вже витіснено кільцем */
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

        /* наступний вихідний фрейм: абсолютна фаза += in_rate */
        pos_num += step_num;
    }

    /* Невидані кадри входу лишаємо на наступний виклик: записуємо лише
       фактично оброблені, щоб абсолютні координати не розсинхронилися.
       (За звичайного виклику out_cap достатньо, і in_i доходить до кінця.) */
    for (; in_i < in_frames; ++in_i) {
        uint64_t wpos = r->hist_write + in_i;
        uint32_t idx = (uint32_t)(wpos % hist_cap);
        if (in_fmt == FO_PCM_FLOAT) {
            const float *s = (const float *)in;
            memcpy(&hist[(size_t)idx * ch], &s[in_i * ch], ch * sizeof(float));
        } else {
            const int16_t *s = (const int16_t *)in;
            uint32_t c;
            for (c = 0; c < ch; ++c)
                hist[(size_t)idx * ch + c] = (float)s[in_i * ch + c] / 32768.0f;
        }
    }
    (void)hist_end;
    r->phase_num = pos_num;
    r->consumed_in = pos_num / step_den;
    r->hist_write = hist_end;
    return produced;
}
