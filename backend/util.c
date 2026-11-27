/*
 * util.c — see util.h.
 */
#include "util.h"

#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define KM_PER_DEG 111.32
#define DEG2RAD    (3.14159265358979323846 / 180.0)

long days_from_civil(int y, int m, int d) {
    long era;
    unsigned yoe, doy, doe;
    y -= m <= 2;
    era = (y >= 0 ? y : y - 399) / 400;
    yoe = (unsigned)(y - era * 400);
    doy = (unsigned)((153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1);
    doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097L + (long)doe - 719468L;
}

long parse_rfc822(const char *s) {
    static const char *const mon[12] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                        "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
    int day = 0, year = 0, hh = 0, mm = 0, ss = 0, month = -1, i;
    char mname[4] = {0}, zone[8] = {0};
    const char *p = strchr(s, ',');
    long off = 0;
    p = p ? p + 1 : s;
    if (sscanf(p, " %d %3s %d %d:%d:%d %7s", &day, mname, &year, &hh, &mm, &ss, zone) < 6) return 0;
    for (i = 0; i < 12; ++i) if (!strncmp(mname, mon[i], 3)) { month = i + 1; break; }
    /* Bounded so a garbage Date header cannot overflow the 32-bit long on QNX. */
    if (month < 1 || day < 1 || day > 31 || year < 1970 || year > 2037 ||
        hh < 0 || hh > 23 || mm < 0 || mm > 59 || ss < 0 || ss > 60) return 0;
    if (zone[0] == '+' || zone[0] == '-') {
        long z = atol(zone + 1);
        off = (z / 100) * 3600 + (z % 100) * 60;
        if (zone[0] == '-') off = -off;
    } else if (!strcmp(zone, "CET")) {
        off = 3600;
    } else if (!strcmp(zone, "CEST")) {
        off = 7200;
    }
    return days_from_civil(year, month, day) * 86400L + hh * 3600L + mm * 60L + ss - off;
}

long mono_s(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (long)t.tv_sec;
}

static time_t mono_base;
static pthread_once_t mono_once = PTHREAD_ONCE_INIT;

static void mono_init(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    mono_base = t.tv_sec;
}

long mono_ms(void) {
    struct timespec t;
    pthread_once(&mono_once, mono_init);
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (long)(t.tv_sec - mono_base) * 1000L + t.tv_nsec / 1000000L;
}

static const char B64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
static const char B64URL[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";

size_t b64_encode(const unsigned char *in, size_t n, char *out, size_t cap, int url) {
    const char *tbl = url ? B64URL : B64;
    size_t i, o = 0, need = url ? (n * 4 + 2) / 3 : (n + 2) / 3 * 4;
    if (need + 1 > cap) return 0;
    for (i = 0; i + 2 < n; i += 3) {
        unsigned v = ((unsigned)in[i] << 16) | ((unsigned)in[i + 1] << 8) | in[i + 2];
        out[o++] = tbl[v >> 18];
        out[o++] = tbl[(v >> 12) & 63];
        out[o++] = tbl[(v >> 6) & 63];
        out[o++] = tbl[v & 63];
    }
    if (i < n) {
        unsigned v = (unsigned)in[i] << 16;
        if (i + 1 < n) v |= (unsigned)in[i + 1] << 8;
        out[o++] = tbl[v >> 18];
        out[o++] = tbl[(v >> 12) & 63];
        if (i + 1 < n) out[o++] = tbl[(v >> 6) & 63];
        else if (!url) out[o++] = '=';
        if (!url) out[o++] = '=';
    }
    out[o] = '\0';
    return o;
}

static int b64_val(int c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+' || c == '-') return 62;
    if (c == '/' || c == '_') return 63;
    return -1;
}

int b64_decode(const char *s, unsigned char *out, int outmax) {
    int acc = 0, nbits = 0, olen = 0;
    for (; *s; ++s) {
        int v = b64_val((unsigned char)*s);
        if (v < 0) continue;
        acc = ((acc << 6) | v) & 0xFFFFFF;
        nbits += 6;
        if (nbits >= 8) {
            nbits -= 8;
            if (olen >= outmax) return -1;
            out[olen++] = (unsigned char)((acc >> nbits) & 0xFF);
        }
    }
    return olen;
}

unsigned int fnv1a32(unsigned int h, const void *p, size_t n) {
    const unsigned char *b = (const unsigned char *)p;
    size_t i;
    for (i = 0; i < n; i++) { h ^= b[i]; h *= 16777619u; }
    return h;
}

unsigned long long fnv1a64(unsigned long long h, const void *p, size_t n) {
    const unsigned char *b = (const unsigned char *)p;
    size_t i;
    for (i = 0; i < n; i++) { h ^= b[i]; h *= 1099511628211ULL; }
    return h;
}

double geo_dist_km(double lat1, double lon1, double lat2, double lon2) {
    double kx = KM_PER_DEG * cos((lat1 + lat2) * 0.5 * DEG2RAD);
    double dx = (lon2 - lon1) * kx, dy = (lat2 - lat1) * KM_PER_DEG;
    return sqrt(dx * dx + dy * dy);
}

double geo_bearing_deg(double lat1, double lon1, double lat2, double lon2) {
    double dx = (lon2 - lon1) * cos(lat1 * DEG2RAD), dy = lat2 - lat1;
    double b = atan2(dx, dy) / DEG2RAD;
    return b < 0.0 ? b + 360.0 : b;
}

double geo_polyline_km(const double *lat, const double *lon, int n) {
    double km = 0.0;
    int i;
    for (i = 1; i < n; i++) km += geo_dist_km(lat[i - 1], lon[i - 1], lat[i], lon[i]);
    return km;
}
