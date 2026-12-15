/*
 * decoder.c — див. decoder.h. Тонка обгортка над libopus.
 */
#include "decoder.h"
#include "opus.h"
#include <string.h>
#include <stdlib.h>

#define FO_MAX_FRAME_48K 5760 /* 120 ms при 48 кГц */

static void *dec_alloc(const fo_allocator *a, size_t n) {
    if (a && a->alloc) return a->alloc(n, a->user);
    return malloc(n);
}

fo_status fo_decoder_init(fo_decoder *d, uint32_t channels,
                          const fo_allocator *alloc) {
    if (!d || (channels != 1 && channels != 2)) return FO_INVALID_ARG;
    memset(d, 0, sizeof(*d));
    if (alloc) d->alloc = *alloc;
    d->channels = channels;
    int err = OPUS_OK;
    d->dec = opus_decoder_create(48000, (int)channels, &err);
    if (!d->dec || err != OPUS_OK) return FO_UNSUPPORTED;
    /* Staging-буфери не потрібні: decode_common пише прямо в буфер
       викликувача (workflow-підтверджено біт-точно). Економія ~69 КБ
       heap на декодер і одна memcpy на пакет. */
    return FO_OK;
}

void fo_decoder_deinit(fo_decoder *d) {
    if (!d) return;
    if (d->dec) opus_decoder_destroy(d->dec);
    memset(d, 0, sizeof(*d));
}

fo_status fo_decoder_set_gain_db(fo_decoder *d, float db) {
    if (!d || !d->dec) return FO_INVALID_ARG;
    /* Q7.8: dB * 256, насичуємо до int16 */
    float q = db * 256.0f;
    if (q > 32767.0f) q = 32767.0f;
    if (q < -32768.0f) q = -32768.0f;
    int16_t q78 = (int16_t)q;
    int rc = opus_decoder_ctl(d->dec, OPUS_SET_GAIN(q78));
    if (rc != OPUS_OK) return FO_UNSUPPORTED;
    d->gain_q78 = q78;
    return FO_OK;
}

fo_status fo_decoder_set_gain_q78(fo_decoder *d, int16_t q78) {
    if (!d || !d->dec) return FO_INVALID_ARG;
    int rc = opus_decoder_ctl(d->dec, OPUS_SET_GAIN(q78));
    if (rc != OPUS_OK) return FO_UNSUPPORTED;
    d->gain_q78 = q78;
    return FO_OK;
}

static int64_t decode_common(fo_decoder *d, const uint8_t *pkt, size_t len,
                             void *out, size_t max_frames,
                             fo_pcm_format out_format, int fec, int plc)
{
    if (!d || !d->dec || !out || max_frames == 0) return FO_INVALID_ARG;
    if (!plc && (!pkt || len == 0)) return FO_INVALID_ARG;
    if (max_frames > FO_MAX_FRAME_48K) max_frames = FO_MAX_FRAME_48K;

    /* Zero-copy: opus_decode* пише прямо в буфер викликувача.
       Контракт: out має вміщувати max_frames*channels семплів формату
       out_format із природним вирівнюванням float/int16. */
    int samples = -1;
    if (out_format == FO_PCM_FLOAT) {
        samples = opus_decode_float(d->dec, plc ? NULL : pkt,
                                    plc ? 0 : (opus_int32)len, (float *)out,
                                    (int)max_frames, fec);
    } else {
        samples = opus_decode(d->dec, plc ? NULL : pkt,
                              plc ? 0 : (opus_int32)len, (opus_int16 *)out,
                              (int)max_frames, fec);
    }
    if (samples < 0) return FO_BAD_PACKET;
    return samples;
}

int64_t fo_decoder_decode(fo_decoder *d,
                          const uint8_t *pkt, size_t len,
                          void *out, size_t max_frames,
                          fo_pcm_format out_format,
                          int fec)
{
    return decode_common(d, pkt, len, out, max_frames, out_format, fec, 0);
}

int64_t fo_decoder_plc(fo_decoder *d, void *out, size_t frame_size,
                       fo_pcm_format out_format)
{
    if (frame_size == 0 || frame_size > FO_MAX_FRAME_48K) return FO_INVALID_ARG;
    return decode_common(d, NULL, 0, out, frame_size, out_format, 0, 1);
}

void fo_decoder_reset(fo_decoder *d) {
    /* libopus 1.5.2 не має opus_decoder_reset() — скидання стану
       виконується CTL OPUS_RESET_STATE (opus_defines.h:693).
       RESET_STATE також скидає gain до 0, тому відновлюємо збережений. */
    if (!d || !d->dec) return;
    opus_decoder_ctl(d->dec, OPUS_RESET_STATE);
    if (d->gain_q78 != 0) opus_decoder_ctl(d->dec, OPUS_SET_GAIN(d->gain_q78));
}
