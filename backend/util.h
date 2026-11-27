/*
 * util.h — small helpers shared by every part of the backend (C and C++):
 * time, base64, hashing and distances. Pure C99; QNX 6.5 / gcc 4.x.
 */
#ifndef UTIL_H
#define UTIL_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- time ------------------------------------------------------------------ */

/* Days since 1970-01-01 for a proleptic-Gregorian y/m/d (Howard Hinnant's
 * algorithm; timegm() is unreliable/absent on this QNX). */
long days_from_civil(int y, int m, int d);

/* RFC 822 / RFC 1123 date ("Mon, 02 Nov 2026 10:12:00 +0100", "... GMT",
 * "... CET") -> Unix epoch, 0 on failure. */
long parse_rfc822(const char *s);

/* Monotonic clock in seconds / in milliseconds since the first mono_ms() call
 * (relative, so a 32-bit long lasts weeks). */
long mono_s(void);
long mono_ms(void);

/* ---- base64 ---------------------------------------------------------------- */

/* Encode n bytes into out (NUL-terminated). url = 1: base64url without
 * padding (JWT), else the standard alphabet with '=' padding. Returns the
 * length, or 0 if out (cap bytes) is too small. */
size_t b64_encode(const unsigned char *in, size_t n, char *out, size_t cap, int url);

/* Decode either alphabet, skipping padding, whitespace and other non-base64
 * characters. Returns the number of bytes written, or -1 if they do not fit
 * in outmax. */
int b64_decode(const char *s, unsigned char *out, int outmax);

/* ---- hashing --------------------------------------------------------------- */

#define FNV32_INIT 2166136261u
#define FNV64_INIT 1469598103934665603ULL

/* FNV-1a over n bytes, continuing from h (start with FNV32_INIT/FNV64_INIT). */
unsigned int fnv1a32(unsigned int h, const void *p, size_t n);
unsigned long long fnv1a64(unsigned long long h, const void *p, size_t n);

/* ---- geometry (equirectangular; good to <1% at the distances used) -------- */

double geo_dist_km(double lat1, double lon1, double lat2, double lon2);
/* Bearing (deg clockwise from north) from point 1 to point 2. */
double geo_bearing_deg(double lat1, double lon1, double lat2, double lon2);
/* Length of the polyline lat/lon[0..n). */
double geo_polyline_km(const double *lat, const double *lon, int n);

#ifdef __cplusplus
}
#endif

#endif /* UTIL_H */
