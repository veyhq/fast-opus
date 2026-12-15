/*
 * test_ttml.c — TTML для текстів: парсинг різноманітних форм, генерація,
 * ембед у OpusTags файлу та round-trip читання.
 *
 * Примітка: fo_lyrics має 4096 рядків (~2 МБ) — структури тримаємо на
 * статиці/heap, не на стеку (під CTest стек менший за дефолтний запуск).
 */
#include "fast_opus.h"
#include "opus.h"
#include <stdio.h>
#include <string.h>
#include <math.h>
#include <stdlib.h>

static int failures = 0;
#define CHECK(cond, msg) do { if (!(cond)) { fprintf(stderr, "FAIL: %s (%s:%d)\n", msg, __FILE__, __LINE__); ++failures; } } while (0)

static int near(double a, double b) { double d = a - b; if (d < 0) d = -d; return d < 0.01; }

static void *xalloc(size_t n) {
    void *p = calloc(1, n);
    if (!p) { fprintf(stderr, "OOM\n"); exit(2); }
    return p;
}

static const char *kSampleTtml =
    "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
    "<tt xmlns=\"http://www.w3.org/ns/ttml\" xml:lang=\"uk\">\n"
    "<head><metadata><ttm:title xmlns:ttm=\"http://www.w3.org/ns/ttml#metadata\">Test Song</ttm:title></metadata></head>\n"
    "<body><div>\n"
    "<p begin=\"00:00:01.500\" end=\"00:00:04.000\">Hello &amp; welcome</p>\n"
    "<p begin=\"00:00:04.500\" end=\"00:00:07.250\">Second <span>line</span> here</p>\n"
    "<p begin=\"00:00:07.500\" role=\"x-bg\">(background echo)</p>\n"
    "<p begin=\"00:00:10.000\">Multi<br/>break line</p>\n"
    "</div></body>\n</tt>\n";

int main(void) {
    fo_lyrics *ly = (fo_lyrics *)xalloc(sizeof(fo_lyrics));
    fo_lyrics *back = (fo_lyrics *)xalloc(sizeof(fo_lyrics));

    /* --- парсинг --- */
    CHECK(fo_ttml_parse(kSampleTtml, ly) == FO_OK, "parse sample");
    CHECK(ly->count == 4, "4 lyric lines");
    if (ly->count == 4) {
        CHECK(near(ly->lines[0].begin_s, 1.5) && near(ly->lines[0].end_s, 4.0), "line0 times");
        CHECK(strcmp(ly->lines[0].text, "Hello & welcome") == 0, "line0 entity decode");
        CHECK(strcmp(ly->lines[1].text, "Second line here") == 0, "span stripped");
        CHECK(near(ly->lines[1].begin_s, 4.5) && near(ly->lines[1].end_s, 7.25), "line1 times");
        CHECK(ly->lines[2].is_background == 1, "bg role");
        CHECK(strcmp(ly->lines[3].text, "Multi break line") == 0, "br -> space");
    }
    CHECK(strcmp(ly->lang, "uk") == 0, "xml:lang captured");
    CHECK(strcmp(ly->title, "Test Song") == 0, "title captured");

    /* --- генерація має перепарсюватися в те саме --- */
    {
        char *xml = NULL;
        CHECK(fo_ttml_build(ly, &xml, NULL) == FO_OK && xml != NULL, "build ttml");
        if (xml) {
            CHECK(strstr(xml, "xml:lang=\"uk\"") != NULL, "build keeps lang");
            CHECK(strstr(xml, "Hello &amp; welcome") != NULL, "build escapes ampersand");
            CHECK(fo_ttml_parse(xml, back) == FO_OK, "reparse built");
            CHECK(back->count == ly->count, "roundtrip count");
            if (back->count == ly->count && ly->count > 0) {
                CHECK(strcmp(back->lines[0].text, ly->lines[0].text) == 0, "roundtrip line0 text");
                CHECK(near(back->lines[0].begin_s, ly->lines[0].begin_s), "roundtrip begin");
                CHECK(back->lines[2].is_background == 1, "roundtrip bg role");
            }
            free(xml);
        }
    }

    /* --- sidecar файл --- */
    {
        const char *path = "test_ttml_tmp.ttml";
        memset(back, 0, sizeof(*back));
        CHECK(fo_ttml_write_file(path, ly) == FO_OK, "write sidecar");
        CHECK(fo_ttml_read_file(path, back) == FO_OK, "read sidecar");
        CHECK(back->count == 4, "sidecar roundtrip count");
        remove(path);
    }

    /* --- ембед у відсутній файл відхиляється чемно --- */
    {
        CHECK(fo_lyrics_write_file("definitely_missing_999.opus", ly) == FO_NOT_OPEN,
              "embed into missing file rejected");
        memset(back, 0, sizeof(*back));
        CHECK(fo_lyrics_read_file("definitely_missing_999.opus", back) == FO_NOT_OPEN,
              "read lyrics from missing file rejected");
    }

    /* --- битий XML не падає --- */
    {
        CHECK(fo_ttml_parse("<tt><body><p begin=\"xx\">unclosed", back) == FO_OK, "broken xml tolerated");
        CHECK(fo_ttml_parse(NULL, back) == FO_INVALID_ARG, "null xml rejected");
        CHECK(fo_ttml_parse("", back) == FO_OK && back->count == 0, "empty xml ok");
    }

    free(back);
    free(ly);
    if (failures) { fprintf(stderr, "%d failures\n", failures); return 1; }
    printf("test_ttml: OK\n");
    return 0;
}
