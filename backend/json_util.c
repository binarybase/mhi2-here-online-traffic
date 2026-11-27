/*
 * json_util.c — see json_util.h. Holds the backend's single copy of jsmn.
 */
#define JSMN_PARENT_LINKS
#include "jsmn.h"
#include "json_util.h"

#include <stdlib.h>
#include <string.h>

/* The walk json_skip does over the subtree at i, stopping at ntok: an object
 * holds 2 * size tokens (key, value), an array size. Iterative, so deep
 * nesting cannot exhaust the stack. */
static int skip_bounded(const jsmntok_t *t, int i, int ntok) {
    long pending = 1;
    while (pending > 0) {
        if (i >= ntok) return -1;
        pending--;
        if (t[i].type == JSMN_OBJECT) pending += 2L * t[i].size;
        else if (t[i].type == JSMN_ARRAY) pending += t[i].size;
        i++;
    }
    return i;
}

jsmntok_t *json_parse(const char *js, size_t len, int *ntok) {
    /* One pass: guess the token count from the size (HERE payloads are long
     * base64 strings, ~len/8 tokens) and grow only on JSMN_ERROR_NOMEM. */
    jsmntok_t *toks = NULL;
    size_t cap = len / 8 + 64;
    int attempt;
    for (attempt = 0; attempt < 8; attempt++) {
        jsmn_parser p;
        jsmntok_t *grown = (jsmntok_t *)realloc(toks, cap * sizeof(jsmntok_t));
        int r;
        if (!grown) break;
        toks = grown;
        jsmn_init(&p);
        r = jsmn_parse(&p, js, len, toks, (unsigned int)cap);
        /* Non-strict jsmn accepts shapes such as {"a"} whose sizes promise
         * more tokens than exist; the accessors trust the sizes, so accept
         * only one document whose walk ends exactly at the last token. */
        if (r > 0 && skip_bounded(toks, 0, r) == r) { if (ntok) *ntok = r; return toks; }
        if (r != JSMN_ERROR_NOMEM) break;
        cap *= 2;
    }
    free(toks);
    return NULL;
}

int json_skip(const jsmntok_t *t, int i) {
    return skip_bounded(t, i, 0x7fffffff);
}

int json_eq(const char *js, const jsmntok_t *t, int i, const char *s) {
    size_t n;
    if (i < 0 || t[i].type != JSMN_STRING) return 0;
    n = (size_t)(t[i].end - t[i].start);
    return strlen(s) == n && strncmp(js + t[i].start, s, n) == 0;
}

int json_get(const char *js, const jsmntok_t *t, int obj, const char *key) {
    int j, k;
    if (obj < 0 || t[obj].type != JSMN_OBJECT) return -1;
    for (j = obj + 1, k = 0; k < t[obj].size; k++) {
        if (json_eq(js, t, j, key)) return j + 1;
        j = json_skip(t, j + 1);
    }
    return -1;
}

int json_at(const jsmntok_t *t, int arr, int i) {
    int j, k;
    if (arr < 0 || t[arr].type != JSMN_ARRAY || i < 0 || i >= t[arr].size) return -1;
    for (j = arr + 1, k = 0; k < i; k++) j = json_skip(t, j);
    return j;
}

int json_size(const jsmntok_t *t, int i) {
    return i < 0 ? 0 : t[i].size;
}

static int hexval(int c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static unsigned read_u4(const char *s) {
    unsigned v = 0;
    int i;
    for (i = 0; i < 4; i++) {
        int h = hexval((unsigned char)s[i]);
        if (h < 0) return 0xFFFD;
        v = (v << 4) | (unsigned)h;
    }
    return v;
}

/* Append code point cp as UTF-8 if it fits (never splits a sequence). */
static size_t put_utf8(char *buf, size_t o, size_t cap, unsigned cp) {
    unsigned char e[4];
    size_t n, i;
    if (cp < 0x80)         { e[0] = (unsigned char)cp; n = 1; }
    else if (cp < 0x800)   { e[0] = (unsigned char)(0xC0 | (cp >> 6));
                             e[1] = (unsigned char)(0x80 | (cp & 0x3F)); n = 2; }
    else if (cp < 0x10000) { e[0] = (unsigned char)(0xE0 | (cp >> 12));
                             e[1] = (unsigned char)(0x80 | ((cp >> 6) & 0x3F));
                             e[2] = (unsigned char)(0x80 | (cp & 0x3F)); n = 3; }
    else                   { e[0] = (unsigned char)(0xF0 | (cp >> 18));
                             e[1] = (unsigned char)(0x80 | ((cp >> 12) & 0x3F));
                             e[2] = (unsigned char)(0x80 | ((cp >> 6) & 0x3F));
                             e[3] = (unsigned char)(0x80 | (cp & 0x3F)); n = 4; }
    if (o + n >= cap) return o;
    for (i = 0; i < n; i++) buf[o + i] = (char)e[i];
    return o + n;
}

void json_str(const char *js, const jsmntok_t *t, int i, char *buf, size_t cap) {
    const char *s, *end;
    size_t o = 0;
    if (cap == 0) return;
    buf[0] = '\0';
    if (i < 0 || (t[i].type != JSMN_STRING && t[i].type != JSMN_PRIMITIVE)) return;
    s = js + t[i].start;
    end = js + t[i].end;
    while (s < end) {
        unsigned char c = (unsigned char)*s;
        if (c != '\\' || t[i].type != JSMN_STRING) {
            /* Raw UTF-8: copy the whole sequence or stop. */
            size_t n = c < 0x80 ? 1 : c < 0xE0 ? 2 : c < 0xF0 ? 3 : 4;
            if (s + n > end || o + n >= cap) break;
            memcpy(buf + o, s, n);
            o += n;
            s += n;
            continue;
        }
        if (s + 1 >= end) break;
        c = (unsigned char)s[1];
        s += 2;
        if (c == 'u' && s + 4 <= end) {
            unsigned cp = read_u4(s);
            s += 4;
            if (cp >= 0xD800 && cp < 0xDC00 && s + 6 <= end && s[0] == '\\' && s[1] == 'u') {
                unsigned lo = read_u4(s + 2);
                if (lo >= 0xDC00 && lo < 0xE000) {
                    cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                    s += 6;
                }
            }
            o = put_utf8(buf, o, cap, cp);
            continue;
        }
        switch (c) {
        case 'n': c = '\n'; break;
        case 'r': c = '\r'; break;
        case 't': c = '\t'; break;
        case 'b': c = '\b'; break;
        case 'f': c = '\f'; break;
        default: break;                   /* \" \\ \/ -> literal */
        }
        if (o + 1 >= cap) break;
        buf[o++] = (char)c;
    }
    buf[o] = '\0';
}

double json_num(const char *js, const jsmntok_t *t, int i, double dflt) {
    char tmp[40];
    size_t n;
    if (i < 0 || t[i].type != JSMN_PRIMITIVE || js[t[i].start] == 'n') return dflt;
    n = (size_t)(t[i].end - t[i].start);
    if (n >= sizeof tmp) n = sizeof tmp - 1;
    memcpy(tmp, js + t[i].start, n);
    tmp[n] = '\0';
    return atof(tmp);
}

int json_int(const char *js, const jsmntok_t *t, int i, int dflt) {
    double v = json_num(js, t, i, dflt);
    return (v > -2147483648.0 && v < 2147483648.0) ? (int)v : dflt;
}

int json_bool(const char *js, const jsmntok_t *t, int i) {
    return i >= 0 && t[i].type == JSMN_PRIMITIVE && js[t[i].start] == 't';
}

void json_get_str(const char *js, const jsmntok_t *t, int obj, const char *key,
                  char *buf, size_t cap) {
    json_str(js, t, json_get(js, t, obj, key), buf, cap);
}

double json_get_num(const char *js, const jsmntok_t *t, int obj, const char *key, double dflt) {
    return json_num(js, t, json_get(js, t, obj, key), dflt);
}

int json_get_int(const char *js, const jsmntok_t *t, int obj, const char *key, int dflt) {
    return json_int(js, t, json_get(js, t, obj, key), dflt);
}
