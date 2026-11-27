/*
 * poi_search.c — Google Places / Speech-to-Text JSON -> service.dsi.poi XML.
 * See poi_search.h. Pure C99; builds with QNX gcc and host clang/gcc.
 */
#include "poi_search.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "json_util.h"
#include "util.h"

/* addressComponents[] entry whose types[] contains `type`: its longText. */
static void component(const char *js, const jsmntok_t *t, int comps, const char *type,
                      char *buf, size_t cap) {
    int c, k, ty, m;
    if (cap) buf[0] = '\0';
    for (k = 0; (c = json_at(t, comps, k)) >= 0; k++) {
        int types = json_get(js, t, c, "types");
        for (m = 0; (ty = json_at(t, types, m)) >= 0; m++) {
            if (json_eq(js, t, ty, type)) {
                json_get_str(js, t, c, "longText", buf, cap);
                return;
            }
        }
    }
}

/* Street + house number from formattedAddress ("Nádražní 418/7, 602 00
 * Brno-střed, Česko"): the first segment with letters, unless the postcode +
 * town segment comes first (stations, squares: "602 00 Brno-střed, Česko").
 * Bare numbers before it (floors/units: "12, Korunní 440, ...") are skipped.
 * Google's route/premise/street_number components are unreliable for Czech
 * addresses (číslo popisné/orientační split or missing, untyped fragments). */
static void street_from_formatted(const char *addr, const char *postal, char *buf, size_t cap) {
    const char *p = addr;
    if (cap) buf[0] = '\0';
    while (*p) {
        size_t n, k;
        int letters = 0;
        while (*p == ' ') p++;
        n = strcspn(p, ",");
        if (!p[n]) return;                                   /* last segment: country */
        if (postal[0] && strncmp(p, postal, strlen(postal)) == 0) return;
        for (k = 0; k < n; k++)
            if ((p[k] | 0x20) >= 'a' && (p[k] | 0x20) <= 'z') letters = 1;
            else if ((unsigned char)p[k] >= 0x80) letters = 1;
        if (letters) {
            if (n >= cap) n = cap - 1;
            memcpy(buf, p, n);
            buf[n] = '\0';
            return;
        }
        p += n + 1;
    }
}

/* Error message of a Google error reply ({"error":{"message":..}}) into err;
 * returns 1 if it is one. */
static int google_error(const char *json, const jsmntok_t *t, char *err, size_t errsz) {
    int e = json_get(json, t, 0, "error");
    if (e < 0) return 0;
    json_get_str(json, t, e, "message", err, errsz);
    return 1;
}

int poi_parse_google_places(const char *json, size_t len, double clat, double clon,
                            poi_place_t *out, int max, char *err, size_t errsz) {
    jsmntok_t *t;
    int places, n, j, k, stored = 0;

    if (errsz) err[0] = '\0';
    t = json_parse(json, len, NULL);
    if (!t || t[0].type != JSMN_OBJECT) { free(t); return -1; }
    if (google_error(json, t, err, errsz)) { free(t); return -2; }
    places = json_get(json, t, 0, "places");                 /* absent = no hits */
    n = json_size(t, places);
    for (k = 0, j = places + 1; k < n && stored < max; k++, j = json_skip(t, j)) {
        poi_place_t *pl = &out[stored];
        int loc = json_get(json, t, j, "location");
        int comps = json_get(json, t, j, "addressComponents");
        char status[32], addr[2 * POI_TEXT_MAX];

        if (t[j].type != JSMN_OBJECT || loc < 0) continue;
        /* Closed places are what made HERE's results unreliable: skip them. */
        json_get_str(json, t, j, "businessStatus", status, sizeof status);
        if (strncmp(status, "CLOSED", 6) == 0) continue;
        memset(pl, 0, sizeof *pl);

        json_get_str(json, t, json_get(json, t, j, "displayName"), "text", pl->title, sizeof pl->title);
        json_get_str(json, t, json_get(json, t, j, "primaryTypeDisplayName"), "text",
                     pl->category, sizeof pl->category);
        pl->lat = json_get_num(json, t, loc, "latitude", 0.0);
        pl->lon = json_get_num(json, t, loc, "longitude", 0.0);
        double dist_m = geo_dist_km(clat, clon, pl->lat, pl->lon) * 1000.0;
        pl->distance_m = dist_m < 2e9 ? (int)dist_m : 2000000000;   /* NaN too */

        component(json, t, comps, "postal_code", pl->postal, sizeof pl->postal);
        json_get_str(json, t, j, "formattedAddress", addr, sizeof addr);
        street_from_formatted(addr, pl->postal, pl->street, sizeof pl->street);
        /* Prague and Brno addresses carry no locality, only the district. */
        component(json, t, comps, "locality", pl->city, sizeof pl->city);
        if (!pl->city[0]) component(json, t, comps, "sublocality_level_1", pl->city, sizeof pl->city);
        if (!pl->city[0]) component(json, t, comps, "postal_town", pl->city, sizeof pl->city);
        if (!pl->city[0])
            component(json, t, comps, "administrative_area_level_2", pl->city, sizeof pl->city);
        component(json, t, comps, "administrative_area_level_1", pl->region, sizeof pl->region);
        component(json, t, comps, "country", pl->country, sizeof pl->country);

        json_get_str(json, t, j, "nationalPhoneNumber", pl->phone, sizeof pl->phone);
        json_get_str(json, t, j, "websiteUri", pl->www, sizeof pl->www);
        stored++;
    }
    free(t);
    return stored;
}

int poi_parse_google_area(const char *json, size_t len, char *out, size_t cap) {
    /* Small towns come as postal_town ("Tábor"), not locality. */
    static const char *const levels[4] = { "neighborhood", "sublocality_level_1", "locality",
                                           "postal_town" };
    char names[8][POI_SHORT_MAX];
    jsmntok_t *t;
    int places, lv, found = 0;

    if (cap) out[0] = '\0';
    t = json_parse(json, len, NULL);
    if (!t || t[0].type != JSMN_OBJECT) { free(t); return 0; }
    places = json_get(json, t, 0, "places");
    for (lv = 0; lv < 4 && !found; lv++) {
        int j = places + 1, k, n = 0, best = -1, best_votes = 0, a, b;
        for (k = 0; k < json_size(t, places) && n < 8; k++, j = json_skip(t, j)) {
            component(json, t, json_get(json, t, j, "addressComponents"), levels[lv],
                      names[n], sizeof names[n]);
            if (names[n][0]) n++;
        }
        /* Most common value, nearest first on a tie (a few places carry junk). */
        for (a = 0; a < n; a++) {
            int votes = 0;
            for (b = 0; b < n; b++) votes += strcmp(names[a], names[b]) == 0;
            if (votes > best_votes) { best_votes = votes; best = a; }
        }
        if (best >= 0) {
            snprintf(out, cap, "%s", names[best]);
            found = 1;
        }
    }
    free(t);
    return found;
}

/* Strip leading/trailing spaces in place (Google pads continuation results). */
static void trim_spaces(char *s) {
    size_t n = strlen(s), b = 0;
    while (n && s[n - 1] == ' ') s[--n] = '\0';
    while (s[b] == ' ') b++;
    if (b) memmove(s, s + b, n - b + 1);
}

int poi_parse_google_stt(const char *json, size_t len, poi_voice_alt_t *out, int max,
                         char *err, size_t errsz) {
    jsmntok_t *t;
    int results, r, k, a, m, stored = 0;

    if (errsz) err[0] = '\0';
    t = json_parse(json, len, NULL);
    if (!t || t[0].type != JSMN_OBJECT) { free(t); return -1; }
    if (google_error(json, t, err, errsz)) { free(t); return -2; }

    /* Absent "results" = nothing recognised (silence/noise). The first result
     * with a transcript supplies the alternatives; later results continue the
     * utterance after a pause, so their top transcript is appended to the
     * best alternative. */
    results = json_get(json, t, 0, "results");
    for (k = 0, r = results + 1; k < json_size(t, results); k++, r = json_skip(t, r)) {
        int alts = json_get(json, t, r, "alternatives"), had = stored;
        for (m = 0, a = alts + 1; m < json_size(t, alts); m++, a = json_skip(t, a)) {
            char text[POI_TEXT_MAX];
            json_get_str(json, t, a, "transcript", text, sizeof text);
            trim_spaces(text);
            if (!text[0]) continue;
            if (had == 0) {
                if (stored < max) {
                    strcpy(out[stored].text, text);
                    out[stored].confidence = json_get_num(json, t, a, "confidence", 0.0);
                    stored++;
                }
            } else {
                if (strlen(out[0].text) + 1 + strlen(text) < sizeof out[0].text) {
                    strcat(out[0].text, " ");
                    strcat(out[0].text, text);
                }
                break;
            }
        }
    }
    free(t);
    return stored;
}

/* ---- Ogg Speex -> byte-header frames ------------------------------------ */

size_t poi_ogg_to_speex_byte(const unsigned char *in, size_t len, unsigned char *out) {
    size_t p = 0, o = 0, pkt_len = 0;
    unsigned char pkt[255];
    int pkt_no = 0, oversize = 0;

    if (len < 27 || memcmp(in, "OggS", 4) != 0) return 0;
    while (p + 27 <= len && memcmp(in + p, "OggS", 4) == 0) {
        int nsegs = in[p + 26], s;
        size_t data = p + 27 + (size_t)nsegs;
        if (data > len) break;
        for (s = 0; s < nsegs; s++) {
            size_t seg = in[p + 27 + s];
            if (data + seg > len) return o;
            /* Packets are runs of 255-byte segments ending in one < 255. */
            if (!oversize && pkt_len + seg <= sizeof pkt) {
                memcpy(pkt + pkt_len, in + data, seg);
                pkt_len += seg;
            } else {
                oversize = 1;            /* > 255 bytes: no length byte fits */
            }
            data += seg;
            if (seg < 255) {
                /* Packets 0/1 are the Speex header and the comment. */
                if (pkt_no >= 2 && !oversize && pkt_len > 0) {
                    out[o++] = (unsigned char)pkt_len;
                    memcpy(out + o, pkt, pkt_len);
                    o += pkt_len;
                }
                pkt_no++;
                pkt_len = 0;
                oversize = 0;
            }
        }
        p = data;
    }
    return o;
}

/* ---- XML rendering ------------------------------------------------------ */

typedef struct { char *p; size_t len, cap; int oom; } xbuf_t;

static void xb_raw(xbuf_t *b, const char *s, size_t n) {
    if (b->oom) return;
    if (b->len + n + 1 > b->cap) {
        size_t ncap = b->cap ? b->cap : 4096;
        char *np;
        while (b->len + n + 1 > ncap) ncap *= 2;
        np = (char *)realloc(b->p, ncap);
        if (!np) { b->oom = 1; return; }
        b->p = np;
        b->cap = ncap;
    }
    memcpy(b->p + b->len, s, n);
    b->len += n;
    b->p[b->len] = '\0';
}

static void xb_str(xbuf_t *b, const char *s) { xb_raw(b, s, strlen(s)); }

/* XML-escape text (NanoXML decodes the five predefined entities). Control
 * characters other than tab are dropped. */
static void xb_esc(xbuf_t *b, const char *s) {
    for (; *s; s++) {
        unsigned char c = (unsigned char)*s;
        switch (c) {
        case '&':  xb_str(b, "&amp;");  break;
        case '<':  xb_str(b, "&lt;");   break;
        case '>':  xb_str(b, "&gt;");   break;
        case '"':  xb_str(b, "&quot;"); break;
        case '\'': xb_str(b, "&apos;"); break;
        default:
            if (c >= 0x20 || c == '\t') xb_raw(b, (const char *)&c, 1);
        }
    }
}

/* <tag>escaped</tag>, skipped when value is empty (parser keeps its default). */
static void xb_elem(xbuf_t *b, const char *tag, const char *val) {
    if (!val || !val[0]) return;
    xb_str(b, "<"); xb_str(b, tag); xb_str(b, ">");
    xb_esc(b, val);
    xb_str(b, "</"); xb_str(b, tag); xb_str(b, ">");
}

char *poi_render_xml(const poi_reply_t *r, const poi_place_t *places, int n,
                     int index, int num, size_t *out_len) {
    xbuf_t b;
    char tmp[64];
    int i, last;

    memset(&b, 0, sizeof b);
    xb_str(&b, "<?xml version=\"1.0\" encoding=\"UTF-8\"?><POIOnlineSearchResult><Query>");
    xb_elem(&b, "searchKey", r->search_key);
    snprintf(tmp, sizeof tmp, "%d", r->sort_key);
    xb_elem(&b, "sortKey", tmp);
    /* The parser logs "proxy does not conform" when voiceId/voiceName are
     * absent, so they are always sent (the recognizer, or the POI source). */
    xb_str(&b, "<UsedServices><UsedService id=\"");
    xb_esc(&b, r->source_id);
    xb_str(&b, "\" name=\"");
    xb_esc(&b, r->source_name);
    xb_str(&b, "\" voiceId=\"");
    xb_esc(&b, r->voice_id ? r->voice_id : r->source_id);
    xb_str(&b, "\" voiceName=\"");
    xb_esc(&b, r->voice_name ? r->voice_name : r->source_name);
    xb_str(&b, "\"/></UsedServices></Query>");

    if (r->n_alts > 0) {
        xb_str(&b, "<VoiceRecognitionResults>");
        for (i = 0; i < r->n_alts; i++) {
            snprintf(tmp, sizeof tmp, "<VoiceRecognitionResult conf=\"%.3f\">",
                     r->alts[i].confidence);
            xb_str(&b, tmp);
            xb_esc(&b, r->alts[i].text);
            xb_str(&b, "</VoiceRecognitionResult>");
        }
        xb_str(&b, "</VoiceRecognitionResults>");
    }

    if (r->error_code != 0) {
        xb_str(&b, "<ErrorStatus>");
        snprintf(tmp, sizeof tmp, "%d", r->error_code);
        xb_elem(&b, "errorCode", tmp);
        xb_elem(&b, "errorDescription", r->error_desc);
        xb_str(&b, "</ErrorStatus>");
    } else {
        if (index < 0) index = 0;
        last = index + (num > 0 ? num : 0);
        if (last > n) last = n;
        snprintf(tmp, sizeof tmp, "<PoiResults totalCount=\"%d\">", n);
        xb_str(&b, tmp);
        for (i = index; i < last; i++) {
            const poi_place_t *pl = &places[i];
            xb_str(&b, "<PoiResult>");
            xb_elem(&b, "name", pl->title);
            xb_elem(&b, "description", pl->category);
            snprintf(tmp, sizeof tmp, "<Position><lat>%.6f</lat><lon>%.6f</lon></Position>",
                     pl->lat, pl->lon);
            xb_str(&b, tmp);
            xb_str(&b, "<Address>");
            xb_elem(&b, "street", pl->street);
            xb_elem(&b, "zip", pl->postal);
            xb_elem(&b, "city", pl->city);
            xb_elem(&b, "region", pl->region);
            xb_elem(&b, "country", pl->country);
            xb_elem(&b, "phone", pl->phone);
            xb_elem(&b, "url", pl->www);
            xb_str(&b, "</Address></PoiResult>");
        }
        xb_str(&b, "</PoiResults>");
    }
    xb_str(&b, "</POIOnlineSearchResult>");

    if (b.oom) { free(b.p); return NULL; }
    if (out_len) *out_len = b.len;
    return b.p;
}
