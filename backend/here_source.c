/*
 * here_source.c — HERE Traffic API v7 flow + incidents JSON parser (jsmn-based).
 * See here_source.h. Pure C99; builds with QNX ntoarmv7-gcc and host clang/gcc.
 */
#include "here_source.h"

#include <stdlib.h>
#include <string.h>

#include "json_util.h"
#include "util.h"

/* A token holding a hex digit string (HERE ebuCountryCode: "2", "A"). */
static int json_hex(const char *js, const jsmntok_t *t, int i) {
    char tmp[16];
    json_str(js, t, i, tmp, sizeof tmp);
    return (int)strtol(tmp, NULL, 16);
}

/* First absolute coordinate of a HERE OLR base64 reference: a 7-byte header,
 * then lon = int24_BE_signed(bytes 7..9), lat = int24_BE_signed(10..12),
 * degrees = value * 360 / 2^24 (all 2752/2752 live segments decode to
 * plausible Czech lat/lon). Returns 1 on success. */
static int olr_first_coord(const char *b64, double *lat, double *lon) {
    unsigned char b[HERE_OLR_MAX];
    long v;
    if (b64_decode(b64, b, (int)sizeof b) < 13) return 0;
    v = ((long)b[7] << 16) | ((long)b[8] << 8) | b[9];
    if (v & 0x800000) v -= 0x1000000;
    *lon = (double)v * 360.0 / 16777216.0;
    v = ((long)b[10] << 16) | ((long)b[11] << 8) | b[12];
    if (v & 0x800000) v -= 0x1000000;
    *lat = (double)v * 360.0 / 16777216.0;
    return 1;
}

/* location.tmc of a HERE result into the TMC fields of a flow/incident.
 * HERE's queuingDirection is INVERTED vs the car's TMC table direction bit:
 * byte-level diffs against native TomTom show HERE "+" resolves as the car's
 * negative direction and vice versa (13/13 single-direction failures were the
 * opposite of native's rendered direction), so "+" -> 1, "-" -> 0. A usable
 * reference needs a location table + code. Returns has_tmc. */
static int parse_tmc(const char *js, const jsmntok_t *t, int loc, int *cc, int *ltn,
                     int *code, int *dir, int *extent) {
    int tmc = json_get(js, t, loc, "tmc"), v;
    if (tmc < 0 || t[tmc].type != JSMN_OBJECT) return 0;
    *cc = json_hex(js, t, json_get(js, t, tmc, "ebuCountryCode"));
    *ltn = json_get_int(js, t, tmc, "tableId", 0);
    *code = json_get_int(js, t, tmc, "locationId", 0);
    *extent = json_get_int(js, t, tmc, "extent", 0);
    if ((v = json_get(js, t, tmc, "queuingDirection")) >= 0)
        *dir = (js[t[v].start] == '-') ? 0 : 1;
    return *ltn > 0 && *code > 0;
}

/* location.olr into olr/has_olr and its first coordinate into lat/lon/has_coord. */
static void parse_olr(const char *js, const jsmntok_t *t, int loc, char *olr, size_t cap,
                      int *has_olr, double *lat, double *lon, int *has_coord) {
    int v = json_get(js, t, loc, "olr");
    if (v < 0) return;
    json_str(js, t, v, olr, cap);
    *has_olr = 1;
    *has_coord = olr_first_coord(olr, lat, lon);
}

int here_parse_flow(const char *json, size_t len,
                    here_flow_t *out, int max, int *count) {
    int ntok = 0, results, n, j, k;
    jsmntok_t *t;

    if (count) *count = 0;
    t = json_parse(json, len, &ntok);
    if (!t) return -1;
    if (t[0].type != JSMN_OBJECT) { free(t); return -2; }

    results = json_get(json, t, 0, "results");
    if (results < 0 || t[results].type != JSMN_ARRAY) { free(t); return 0; }

    n = t[results].size;
    j = results + 1;
    for (k = 0; k < n; k++, j = json_skip(t, j)) {
        int loc = json_get(json, t, j, "location");
        int cf  = json_get(json, t, j, "currentFlow");
        int stored = (count ? *count : 0);

        if (stored < max) {
            here_flow_t *f = &out[stored];
            memset(f, 0, sizeof *f);
            parse_olr(json, t, loc, f->olr, sizeof f->olr, &f->has_olr, &f->lat, &f->lon,
                      &f->has_coord);
            f->length = json_get_num(json, t, loc, "length", 0.0);
            /* TMC location reference — the only flow the head unit can render
             * (it resolves TMC natively, not OpenLR). */
            f->has_tmc = parse_tmc(json, t, loc, &f->tmc_cc, &f->tmc_ltn, &f->tmc_loc,
                                   &f->tmc_dir, &f->tmc_extent);
            if (cf >= 0) {
                f->jam_factor = json_get_num(json, t, cf, "jamFactor", 0.0);
                f->speed      = json_get_num(json, t, cf, "speed", 0.0);
                f->free_flow  = json_get_num(json, t, cf, "freeFlow", 0.0);
            }
        }
        if (count) (*count)++;
    }

    free(t);
    return 0;
}

int here_parse_incidents(const char *json, size_t len,
                         here_incident_t *out, int max, int *count) {
    int ntok = 0, results, n, j, k;
    jsmntok_t *t;

    if (count) *count = 0;
    t = json_parse(json, len, &ntok);
    if (!t) return -1;
    if (t[0].type != JSMN_OBJECT) { free(t); return -2; }

    results = json_get(json, t, 0, "results");
    if (results < 0 || t[results].type != JSMN_ARRAY) { free(t); return 0; }

    n = t[results].size;
    j = results + 1;
    for (k = 0; k < n; k++, j = json_skip(t, j)) {
        int loc = json_get(json, t, j, "location");
        int det = json_get(json, t, j, "incidentDetails");
        int stored = (count ? *count : 0);

        if (stored < max) {
            here_incident_t *inc = &out[stored];
            int desc;
            memset(inc, 0, sizeof *inc);
            parse_olr(json, t, loc, inc->olr, sizeof inc->olr, &inc->has_olr, &inc->lat,
                      &inc->lon, &inc->has_coord);
            /* TMC reference: resolvable natively on the head unit (on-device
             * TMC table) — the reliable display path. */
            inc->has_tmc = parse_tmc(json, t, loc, &inc->tmc_cc, &inc->tmc_ltn, &inc->tmc_loc,
                                     &inc->tmc_dir, &inc->tmc_extent);
            if (det >= 0) {
                json_get_str(json, t, det, "type",        inc->type,        sizeof inc->type);
                json_get_str(json, t, det, "criticality", inc->criticality, sizeof inc->criticality);
                json_get_str(json, t, det, "startTime",   inc->start_time,  sizeof inc->start_time);
                json_get_str(json, t, det, "endTime",     inc->end_time,    sizeof inc->end_time);
                inc->road_closed = json_bool(json, t, json_get(json, t, det, "roadClosed"));
                /* codes[]: AlertC/TMC event codes (ISO 14819-2), primary first.
                 * The head unit maps our TEC cause -> TMC event -> list label,
                 * so the primary AlertC code lets us pick the closest TEC cause. */
                inc->alertc_code = json_int(json, t, json_at(t, json_get(json, t, det, "codes"), 0), 0);
                /* description is a nested object {"value":"..","language":".."} */
                desc = json_get(json, t, det, "description");
                if (desc >= 0 && t[desc].type == JSMN_OBJECT)
                    json_get_str(json, t, desc, "value", inc->description, sizeof inc->description);
                else
                    json_str(json, t, desc, inc->description, sizeof inc->description);
            }
        }
        if (count) (*count)++;
    }

    free(t);
    return 0;
}
