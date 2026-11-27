/*
 * json_util.h — jsmn-based JSON access shared by the backend's parsers (HERE
 * traffic, Google Places / Speech-to-Text / OAuth, Open-Meteo). Pure C99 with
 * a small C++ wrapper (JsonDoc) at the end.
 *
 * Tokens are navigated by index: json_get / json_at return the index of a
 * member / element token, or -1, and every accessor accepts -1 (yielding the
 * empty/default value), so lookups chain without checks:
 *     json_num(js, t, json_get(js, t, json_at(t, items, 0), "lat"), 0.0)
 */
#ifndef JSON_UTIL_H
#define JSON_UTIL_H

/* Parent links make jsmn linear on large documents (multi-MB HERE flow). Every
 * user of jsmntok_t must see the same definition, so include jsmn via here. */
#ifndef JSMN_PARENT_LINKS
#define JSMN_PARENT_LINKS
#endif
#define JSMN_HEADER
#include "jsmn.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Tokenise a whole document in one pass (the token array grows on demand).
 * Returns the malloc'd tokens (caller frees) and their count in *ntok, or
 * NULL on malformed input. */
jsmntok_t *json_parse(const char *js, size_t len, int *ntok);

/* Index of the token after the whole subtree rooted at i. */
int    json_skip(const jsmntok_t *t, int i);
/* Is token i a string equal to s? */
int    json_eq(const char *js, const jsmntok_t *t, int i, const char *s);
/* Value token of member `key` of object token obj, or -1. */
int    json_get(const char *js, const jsmntok_t *t, int obj, const char *key);
/* Element i of array token arr, or -1. */
int    json_at(const jsmntok_t *t, int arr, int i);
/* Number of members/elements of token i (0 if i < 0). */
int    json_size(const jsmntok_t *t, int i);

/* Token i as text into buf: strings unescaped (\uXXXX incl. surrogates ->
 * UTF-8), primitives verbatim. Truncates on a UTF-8 boundary; "" for -1 or
 * containers. */
void   json_str(const char *js, const jsmntok_t *t, int i, char *buf, size_t cap);
/* Token i as a number / boolean (dflt / 0 when absent or not a primitive). */
double json_num(const char *js, const jsmntok_t *t, int i, double dflt);
/* Token i truncated to an int: dflt when absent, NaN or outside int's range
 * (a plain (int) cast of such a value is undefined behaviour). */
int    json_int(const char *js, const jsmntok_t *t, int i, int dflt);
int    json_bool(const char *js, const jsmntok_t *t, int i);
/* Member `key` of object obj as text / number / int. */
void   json_get_str(const char *js, const jsmntok_t *t, int obj, const char *key,
                    char *buf, size_t cap);
double json_get_num(const char *js, const jsmntok_t *t, int obj, const char *key, double dflt);
int    json_get_int(const char *js, const jsmntok_t *t, int obj, const char *key, int dflt);

#ifdef __cplusplus
}

#include <cstdlib>
#include <cstring>
#include <string>

/* Owns a copy of the document and its tokens. */
struct JsonDoc {
    std::string js;
    jsmntok_t* t;
    int n;
    JsonDoc() : t(0), n(0) {}
    ~JsonDoc() { free(t); }
    /* True if s parses and its root is an object. */
    bool parse(const std::string& s) {
        free(t);
        js = s;
        t = json_parse(js.data(), js.size(), &n);
        return t && n > 0 && t[0].type == JSMN_OBJECT;
    }
    int get(int obj, const char* key) const { return t ? json_get(js.data(), t, obj, key) : -1; }
    int at(int arr, int i) const { return t ? json_at(t, arr, i) : -1; }
    int size(int i) const { return t ? json_size(t, i) : 0; }
    std::string str(int i) const {
        if (!t || i < 0) return std::string();
        std::string out((size_t) (t[i].end - t[i].start) + 1, '\0');
        json_str(js.data(), t, i, &out[0], out.size());
        out.resize(strlen(out.c_str()));
        return out;
    }
    double num(int i, double dflt = 0) const { return t ? json_num(js.data(), t, i, dflt) : dflt; }
    int integer(int i, int dflt = 0) const { return t ? json_int(js.data(), t, i, dflt) : dflt; }
private:
    JsonDoc(const JsonDoc&);
    JsonDoc& operator=(const JsonDoc&);
};
#endif

#endif /* JSON_UTIL_H */
