/*
 * ttml.c — TTML (Timed Text Markup Language) для текстів пісень.
 *
 * Мінімальний самодостатній парсер/генератор без залежностей:
 *   - читає <p begin=".." end="..">text</p> усередині <body><div>;
 *   - підтримує таймкоди повної (HH:MM:SS.mmm) і короткої (MM:SS.mmm, SS.mmm) форм;
 *   - внутрішня розмітка рядків (<span>, <br/>) зводиться в чистий текст;
 *   - xml:lang кореня і <metadata><ttm:title> (присутні — беруться);
 *   - рядки з role=bgi / ttm:role="x-bg" позначаються background;
 *   - генератор екранує &, <, >, ", ' і пише стандартний TTML-документ.
 *
 * Це не повний XML-парсер за специфікацією: достаточній для текстів
 * пісень у TTML від стрімінгових провайдерів (Apple Music / YouTube
 * Music timedtexts / Musixmatch TTML-експорти).
 */
#include "fast_opus.h"
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <stdarg.h>
#include <ctype.h>
#include <math.h>

static void *t_alloc(const fo_allocator *a, size_t n) {
    if (a && a->alloc) return a->alloc(n, a->user);
    return malloc(n);
}
static void t_alloc_free(const fo_allocator *a, void *p) {
    if (!p) return;
    if (a && a->free) a->free(p, a->user);
    else free(p);
}

static double parse_timecode(const char *s) {
    /* Формати: HH:MM:SS.mmm | MM:SS.mmm | SS.mmm. Раціональний розбір:
       збираємо частини чисел, дріб — тільки в останній (секунди). */
    double parts[3];
    int npart = 0;
    const char *p = s;
    while (*p && npart < 3) {
        double val = 0;
        while (isdigit((unsigned char)*p)) { val = val * 10.0 + (*p - '0'); p++; }
        if (*p == '.') {
            double frac = 0, div = 1.0;
            p++;
            while (isdigit((unsigned char)*p)) { frac = frac * 10.0 + (*p - '0'); div *= 10.0; p++; }
            val += frac / div;
        }
        parts[npart++] = val;
        if (*p == ':') { p++; continue; }
        break;
    }
    if (npart == 0) return 0.0;
    if (npart == 1) return parts[0];                     /* SS.mmm */
    if (npart == 2) return parts[0] * 60.0 + parts[1];    /* MM:SS.mmm */
    return parts[0] * 3600.0 + parts[1] * 60.0 + parts[2]; /* HH:MM:SS.mmm */
}

static int ci_starts_with(const char *s, const char *prefix) {
    size_t i;
    for (i = 0; prefix[i]; ++i) {
        if (tolower((unsigned char)s[i]) != tolower((unsigned char)prefix[i])) return 0;
    }
    return 1;
}

/* Знайти атрибут name="value" у тезі; записати value; повернути 1 якщо є. */
static int attr_value(const char *tag, size_t tag_len, const char *name,
                      char *dst, size_t cap) {
    size_t pos = 0, nlen = strlen(name);
    while (pos < tag_len) {
        while (pos < tag_len && (isspace((unsigned char)tag[pos]) || tag[pos] == '/'))
            pos++;
        {
            size_t start = pos;
            size_t k = 0;
            int match = 1;
            while (pos < tag_len && (isalnum((unsigned char)tag[pos]) || tag[pos] == ':' ||
                                     tag[pos] == '-' || tag[pos] == '_' || tag[pos] == '.'))
                pos++;
            /* Гарантія прогресу: порожнє імʼя (пробіл/'>' після пропусків)
               не повинно крутити цикл вічно. */
            if (pos == start) { pos++; continue; }
            if (pos < tag_len && tag[pos] == '=' && (pos - start) == nlen) {
                for (k = 0; k < nlen; ++k)
                    if (tolower((unsigned char)tag[start + k]) != tolower((unsigned char)name[k]))
                        match = 0;
                if (match) {
                    char quote;
                    size_t vlen = 0;
                    pos++; /* '=' */
                    while (pos < tag_len && isspace((unsigned char)tag[pos])) pos++;
                    if (pos >= tag_len) return 0;
                    quote = tag[pos++];
                    while (pos < tag_len && tag[pos] != quote) {
                        if (vlen < cap - 1) dst[vlen] = tag[pos];
                        vlen++;
                        pos++;
                    }
                    if (vlen >= cap) vlen = cap - 1;
                    dst[vlen] = '\0';
                    return 1;
                }
            }
        }
    }
    return 0;
}

static void append_text(char *dst, size_t cap, size_t *used, const char *src, size_t n) {
    size_t i;
    for (i = 0; i < n && *used < cap - 1; ++i) {
        /* XML-сутності в текстах: &amp; &lt; &gt; &quot; &apos; &#NN; спрощено пропускаємо '&' до ';' */
        if (src[i] == '&') {
            const char *ent = src + i;
            size_t el = 0;
            /* знайти ';' у межах n-i (до 10 символів) */
            while (i + el < n && el < 12 && src[i + el] != ';') el++;
            if (i + el < n && src[i + el] == ';') {
                if (el == 3 && memcmp(ent, "&lt", 3) == 0) dst[(*used)++] = '<';
                else if (el == 3 && memcmp(ent, "&gt", 3) == 0) dst[(*used)++] = '>';
                else if (el == 4 && memcmp(ent, "&amp", 4) == 0) dst[(*used)++] = '&';
                else if (el == 5 && memcmp(ent, "&quot", 5) == 0) dst[(*used)++] = '"';
                else if (el == 5 && memcmp(ent, "&apos", 5) == 0) dst[(*used)++] = '\'';
                /* числові сутності пропускаємо (рідкісні в текстах) */
                i += el;
                continue;
            }
        }
        dst[(*used)++] = src[i];
    }
    dst[*used] = '\0';
}

static void trim_ws(char *s) {
    /* обрізати пробіли з обох боків і звести внутрішні переноси */
    char *r = s, *w = s;
    int last_space = 0;
    while (*r == ' ' || *r == '\t' || *r == '\n' || *r == '\r') r++;
    while (*r) {
        if (*r == '\n' || *r == '\r' || *r == '\t') *r = ' ';
        if (*r == ' ') {
            if (last_space) { r++; continue; }
            last_space = 1;
        } else last_space = 0;
        *w++ = *r++;
    }
    while (w > s && w[-1] == ' ') w--;
    *w = '\0';
}

fo_status fo_ttml_parse(const char *xml, fo_lyrics *out) {
    const char *p;
    if (!xml || !out) return FO_INVALID_ARG;
    memset(out, 0, sizeof(*out));
    p = xml;

    /* lang кореня + title (евристично: перший xml:lang і перший title-тег) */
    {
        const char *lang = strstr(p, "xml:lang");
        if (lang) {
            const char *q = lang + 8;
            char tmp[32];
            if (attr_value(q - 8, (size_t)(strchr(q, '>') ? strchr(q, '>') - (q - 8) : 0),
                           "xml:lang", tmp, sizeof(tmp)))
                memcpy(out->lang, tmp, sizeof(out->lang) - 1);
        }
    }

    while (*p && out->count < FO_MAX_LYRIC_LINES) {
        const char *tag = strstr(p, "<p");
        const char *tag_end;
        const char *close_tag;
        size_t tlen;
        char begin_buf[32], end_buf[32], role_buf[64];
        fo_lyric_line *ln;
        size_t used = 0;

        if (!tag) break;
        /* межа імені тега: далі пробіл, '>', '/' або кінець */
        if (!(tag[2] == ' ' || tag[2] == '\t' || tag[2] == '\n' || tag[2] == '\r' ||
              tag[2] == '>' || tag[2] == '/' || tag[2] == '\0'))
            { p = tag + 2; continue; }

        tag_end = strchr(tag, '>');
        if (!tag_end) break;
        tlen = (size_t)(tag_end - tag + 1);

        ln = &out->lines[out->count];
        memset(ln, 0, sizeof(*ln));
        ln->begin_s = 0; ln->end_s = 0;

        if (attr_value(tag, tlen, "begin", begin_buf, sizeof(begin_buf)))
            ln->begin_s = parse_timecode(begin_buf);
        if (attr_value(tag, tlen, "end", end_buf, sizeof(end_buf)))
            ln->end_s = parse_timecode(end_buf);
        ln->is_background = 0;
        if (attr_value(tag, tlen, "role", role_buf, sizeof(role_buf)) ||
            attr_value(tag, tlen, "ttm:role", role_buf, sizeof(role_buf))) {
            if (strstr(role_buf, "bg") || strstr(role_buf, "chorus") ||
                strstr(role_buf, "background"))
                ln->is_background = 1;
        }

        /* самозакривний <p .../>: порожній рядок без тексту — пропускаємо */
        if (tag_end > tag && tag_end[-1] == '/') { p = tag_end + 1; continue; }

        close_tag = strstr(tag_end, "</p>");
        if (!close_tag) close_tag = strstr(tag_end, "</P>");
        if (!close_tag) { p = tag_end + 1; continue; }

        /* текст до </p>: теги всередині скидаємо, <br> -> пробіл */
        {
            const char *q = tag_end + 1;
            while (q < close_tag) {
                if (*q == '<') {
                    const char *gt = strchr(q, '>');
                    if (!gt || gt > close_tag) break;
                    if (ci_starts_with(q + 1, "br ") || ci_starts_with(q + 1, "br/") ||
                        ci_starts_with(q + 1, "br>"))
                        append_text(ln->text, sizeof(ln->text), &used, " ", 1);
                    q = gt + 1;
                } else {
                    const char *lt = strchr(q, '<');
                    size_t chunk = lt && lt < close_tag ? (size_t)(lt - q) : (size_t)(close_tag - q);
                    append_text(ln->text, sizeof(ln->text), &used, q, chunk);
                    q += chunk;
                }
            }
        }
        trim_ws(ln->text);
        if (ln->text[0]) out->count++;
        p = close_tag + 4; /* "</p>" */
    }

    /* title із <title>...</title> або <ttm:title>...</ttm:title> */
    {
        const char *t = strstr(xml, "<title");
        if (!t) t = strstr(xml, ":title");
        if (t && !out->title[0]) {
            const char *gt = strchr(t, '>');
            const char *ct;
            if (gt && ((ct = strstr(gt, "</title>")) != NULL || (ct = strstr(gt, "</ttm:title>")) != NULL)) {
                size_t u = 0;
                append_text(out->title, sizeof(out->title), &u, gt + 1, (size_t)(ct - (gt + 1)));
                trim_ws(out->title);
            }
        }
    }
    return FO_OK;
}

static int xml_escape_append(char *dst, size_t cap, size_t *used, const char *src) {
    size_t i;
    for (i = 0; src[i]; ++i) {
        const char *rep = NULL;
        char single[2] = { src[i], '\0' };
        switch (src[i]) {
            case '&': rep = "&amp;"; break;
            case '<': rep = "&lt;"; break;
            case '>': rep = "&gt;"; break;
            case '"': rep = "&quot;"; break;
            case '\'': rep = "&apos;"; break;
            default: rep = single; break;
        }
        {
            size_t rl = strlen(rep);
            if (*used + rl >= cap) return 0;
            memcpy(dst + *used, rep, rl);
            *used += rl;
        }
    }
    dst[*used] = '\0';
    return 1;
}

static int appendf(char *dst, size_t cap, size_t *used, const char *fmt, ...) {
    /* мінімальний форматтер без stdarg-складності: один varargs-виклик */
    va_list ap; int n;
    va_start(ap, fmt);
    n = vsnprintf(dst + *used, cap - *used, fmt, ap);
    va_end(ap);
    if (n < 0 || (size_t)n >= cap - *used) return 0;
    *used += (size_t)n;
    return 1;
}

static void fmt_timecode(double sec, char *buf, size_t cap) {
    long total_ms = (long)lrint(sec * 1000.0);
    long h = total_ms / 3600000; total_ms %= 3600000;
    long m = total_ms / 60000; total_ms %= 60000;
    long s = total_ms / 1000; total_ms %= 1000;
    snprintf(buf, cap, "%02ld:%02ld:%02ld.%03ld", h, m, s, total_ms);
}

fo_status fo_ttml_build(const fo_lyrics *in, char **out_xml,
                        const fo_allocator *alloc) {
    size_t cap = 64 * 1024, used = 0;
    char *xml;
    uint32_t i;
    if (!in || !out_xml) return FO_INVALID_ARG;
    xml = (char *)t_alloc(alloc, cap);
    if (!xml) return FO_OOM;
    xml[0] = '\0';

    if (!appendf(xml, cap, &used,
                 "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
                 "<tt xmlns=\"http://www.w3.org/ns/ttml\" "
                 "xmlns:tts=\"http://www.w3.org/ns/ttml#styling\"")) return FO_OOM;
    if (in->lang[0]) {
        char esc[64]; size_t eu = 0;
        if (!xml_escape_append(esc, sizeof(esc), &eu, in->lang)) { t_alloc_free(alloc, xml); return FO_INVALID_ARG; }
        if (!appendf(xml, cap, &used, " xml:lang=\"%s\"", esc)) { t_alloc_free(alloc, xml); return FO_OOM; }
    }
    if (!appendf(xml, cap, &used, ">\n<head></head>\n<body><div>")) { t_alloc_free(alloc, xml); return FO_OOM; }

    for (i = 0; i < in->count; ++i) {
        const fo_lyric_line *ln = &in->lines[i];
        char b[24], e[24];
        fmt_timecode(ln->begin_s > 0 ? ln->begin_s : 0, b, sizeof(b));
        if (!appendf(xml, cap, &used, "\n<p begin=\"%s\"", b)) { t_alloc_free(alloc, xml); return FO_OOM; }
        if (ln->end_s > ln->begin_s) {
            fmt_timecode(ln->end_s, e, sizeof(e));
            if (!appendf(xml, cap, &used, " end=\"%s\"", e)) { t_alloc_free(alloc, xml); return FO_OOM; }
        }
        if (ln->is_background) {
            if (!appendf(xml, cap, &used, " role=\"x-bg\"")) { t_alloc_free(alloc, xml); return FO_OOM; }
        }
        if (!appendf(xml, cap, &used, ">")) { t_alloc_free(alloc, xml); return FO_OOM; }
        if (!xml_escape_append(xml, cap, &used, ln->text)) { t_alloc_free(alloc, xml); return FO_OOM; }
        if (!appendf(xml, cap, &used, "</p>")) { t_alloc_free(alloc, xml); return FO_OOM; }
    }
    if (!appendf(xml, cap, &used, "\n</div></body>\n</tt>\n")) { t_alloc_free(alloc, xml); return FO_OOM; }
    *out_xml = xml;
    return FO_OK;
}

static int read_whole_file(const char *path, char **out) {
    FILE *f;
    long sz;
    *out = NULL;
#ifdef _MSC_VER
    if (fopen_s(&f, path, "rb") != 0) return 0;
#else
    f = fopen(path, "rb");
    if (!f) return 0;
#endif
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return 0; }
    sz = ftell(f);
    if (sz < 0 || fseek(f, 0, SEEK_SET) != 0) { fclose(f); return 0; }
    *out = (char *)malloc((size_t)sz + 1);
    if (!*out) { fclose(f); return 0; }
    if (sz > 0 && fread(*out, 1, (size_t)sz, f) != (size_t)sz) { free(*out); *out = NULL; fclose(f); return 0; }
    fclose(f);
    (*out)[sz] = '\0';
    return 1;
}

fo_status fo_ttml_read_file(const char *path, fo_lyrics *out) {
    char *xml = NULL;
    fo_status st;
    if (!path || !out) return FO_INVALID_ARG;
    if (!read_whole_file(path, &xml)) return FO_NOT_OPEN;
    st = fo_ttml_parse(xml, out);
    free(xml);
    return st;
}

fo_status fo_ttml_write_file(const char *path, const fo_lyrics *in) {
    char *xml = NULL;
    fo_status st;
    FILE *f;
    size_t len;
    if (!path || !in) return FO_INVALID_ARG;
    st = fo_ttml_build(in, &xml, NULL);
    if (st != FO_OK) return st;
#ifdef _MSC_VER
    if (fopen_s(&f, path, "wb") != 0) { free(xml); return FO_NOT_OPEN; }
#else
    f = fopen(path, "wb");
    if (!f) { free(xml); return FO_NOT_OPEN; }
#endif
    len = strlen(xml);
    if (len && fwrite(xml, 1, len, f) != len) { fclose(f); free(xml); return FO_NOT_OPEN; }
    fclose(f);
    free(xml);
    return FO_OK;
}
