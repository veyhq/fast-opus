/*
 * play.c — CLI-плеєр: файл .opus -> аудіопристрій (WASAPI/CoreAudio/ALSA).
 *
 * Використання: play <input.opus> [--decode-thread]
 * Чесно відтворює через високорівневий плеєр бібліотеки; клавіші не читає.
 * Працюватиме на машинах із пристроєм виводу; на headless CI — ні.
 */
#include "fast_opus.h"
#include <stdio.h>
#include <string.h>

static void on_event(void *user, fo_event ev, const fo_stats *stats) {
    (void)user; (void)stats;
    if (ev == FO_EVENT_EOF) fprintf(stderr, "[eof]\n");
    else if (ev == FO_EVENT_UNDERRUN) fprintf(stderr, "[underrun]\n");
}

int main(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr, "usage: %s <input.opus> [--decode-thread]\n", argv[0]);
        return 2;
    }
    int decode_thread = 0;
    if (argc > 3 || (argc == 3 && strcmp(argv[2], "--decode-thread") == 0))
        decode_thread = 1;

    fo_config cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.channels = 2;
    cfg.format = FO_PCM_S16;
    cfg.target_sample_rate = 48000;
    cfg.quality = FO_RESAMPLE_HQ;
    cfg.flags = decode_thread ? FO_FLAG_DECODE_THREAD : FO_FLAG_NONE;

    void *eng = NULL;
    fo_status st = fo_create(&eng, &cfg);
    if (st != FO_OK) { fprintf(stderr, "fo_create failed: %d\n", st); return 1; }
    fo_set_event_callback(eng, on_event, NULL);

    st = fo_open_file(eng, argv[1]);
    if (st != FO_OK) { fprintf(stderr, "fo_open_file failed: %d\n", st); fo_destroy(eng); return 1; }

    fprintf(stderr, "duration: %.3f s\n", fo_get_duration_seconds(eng));
    st = fo_play(eng);
    if (st != FO_OK) {
        fprintf(stderr, "fo_play failed: %d (немає пристрою?)\n", st);
        fo_destroy(eng);
        return 1;
    }
    fprintf(stderr, "playing... (Ctrl+C to stop)\n");
    /* примітивний очікування кінця через pull-позицію */
    for (;;) {
        double pos = fo_get_position_seconds(eng);
        double dur = fo_get_duration_seconds(eng);
        fo_stats s;
        fo_get_stats(eng, &s);
        fprintf(stderr, "\rpos %.2f / %.2f  decoded=%llu underrun=%llu   ",
                pos, dur,
                (unsigned long long)s.packets_decoded,
                (unsigned long long)s.underrun_events);
        fflush(stderr);
        if (dur > 0 && pos >= dur) break;
        /* sleep через busy-length: використовуємо fo_read_pcm як heartbeat */
        {
            int16_t tmp[480];
            (void)fo_read_pcm(eng, tmp, 480);
        }
        if (fo_get_state(eng) == FO_STATE_ENDED) break;
    }
    fo_stop(eng);
    fo_destroy(eng);
    return 0;
}
