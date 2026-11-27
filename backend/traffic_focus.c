/*
 * traffic_focus.c — car position / heading / route from the getMessages
 * request, and the geometry used to aim and rank the HERE data. See
 * traffic_focus.h.
 */
#include "traffic_focus.h"
#include "util.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define KM_PER_DEG 111.32
#define DEG2RAD    (3.14159265358979323846 / 180.0)
#define FAR_KM     1e9

/* Below this FCD displacement the heading is noise (parked, queueing). */
#define HEADING_MIN_MOVE_KM 0.03
/* A loc this close to the previous route point adds nothing. */
#define LOC_MERGE_KM        0.05
/* The car has "not reached" locs[0] yet only if further than this from it. */
#define LOC_REACHED_KM      0.15
/* Within this of the route polyline a point counts as on the route. Chords
 * between the bundle's sparse locs stray km from the road, so they get more. */
#define ON_ROUTE_ROAD_KM    0.5
#define ON_ROUTE_CHORD_KM   2.5
/* Cost per km along the route. The head unit counts on-route messages for
 * guidance (TTI_FILTEROPT_ONROUTESTATE_ONROUTE), so the route's traffic beats
 * side streets: 120 km ahead costs like 14 km off route. The chord band is
 * wide and catches unrelated roads, so it gets less. */
#define ON_ROUTE_ROAD_W     0.1
#define ON_ROUTE_CHORD_W    0.25

/* Distance from p to segment a-b in a plane around p (kx = km per degree of
 * longitude there); *t gets the projection parameter in [0, 1]. */
static double seg_dist(double kx, double plat, double plon, double alat, double alon,
                       double blat, double blon, double *t) {
    double ax = (alon - plon) * kx, ay = (alat - plat) * KM_PER_DEG;
    double bx = (blon - plon) * kx, by = (blat - plat) * KM_PER_DEG;
    double dx = bx - ax, dy = by - ay, l2 = dx * dx + dy * dy, u = 0.0;
    if (l2 > 0.0) {
        u = -(ax * dx + ay * dy) / l2;
        if (u < 0.0) u = 0.0;
        if (u > 1.0) u = 1.0;
    }
    if (t) *t = u;
    dx = ax + u * dx;
    dy = ay + u * dy;
    return sqrt(dx * dx + dy * dy);
}

double focus_polyline_dist_km(const double *lat, const double *lon, int n,
                              double plat, double plon, double *along_km) {
    double kx = KM_PER_DEG * cos(plat * DEG2RAD), best = FAR_KM, best_along = 0.0, cum = 0.0;
    int i;
    if (n < 1) { if (along_km) *along_km = 0.0; return FAR_KM; }
    if (n == 1) {
        if (along_km) *along_km = 0.0;
        return geo_dist_km(plat, plon, lat[0], lon[0]);
    }
    for (i = 0; i + 1 < n; i++) {
        double t, seg = geo_dist_km(lat[i], lon[i], lat[i + 1], lon[i + 1]);
        double d = seg_dist(kx, plat, plon, lat[i], lon[i], lat[i + 1], lon[i + 1], &t);
        if (d < best) { best = d; best_along = cum + t * seg; }
        cum += seg;
    }
    if (along_km) *along_km = best_along;
    return best;
}

/* ---- route storage + simplification ------------------------------------- */

/* Douglas-Peucker: marks the points to keep, returns their count. */
static int dp_mark(const double *lat, const double *lon, int n, double tol_km,
                   unsigned char *keep) {
    int *stack, sp = 0, kept = 2, i;
    if (n <= 2) { for (i = 0; i < n; i++) keep[i] = 1; return n; }
    memset(keep, 0, (size_t)n);
    keep[0] = keep[n - 1] = 1;
    stack = (int *)malloc(sizeof(int) * 2 * (size_t)n);
    if (!stack) { for (i = 0; i < n; i++) keep[i] = 1; return n; }
    stack[sp++] = 0;
    stack[sp++] = n - 1;
    while (sp > 0) {
        int b = stack[--sp], a = stack[--sp], idx = -1;
        double worst = tol_km;
        for (i = a + 1; i < b; i++) {
            double kx = KM_PER_DEG * cos(lat[i] * DEG2RAD);
            double d = seg_dist(kx, lat[i], lon[i], lat[a], lon[a], lat[b], lon[b], NULL);
            if (d > worst) { worst = d; idx = i; }
        }
        if (idx > 0) {
            keep[idx] = 1;
            kept++;
            stack[sp++] = a;   stack[sp++] = idx;
            stack[sp++] = idx; stack[sp++] = b;
        }
    }
    free(stack);
    return kept;
}

/* Simplify in[] into out[] (<= max points), raising the tolerance from tol_km
 * until it fits. Returns the count. */
static int simplify(const double *lat, const double *lon, int n, double tol_km,
                    double *olat, double *olon, int max) {
    unsigned char *keep;
    int i, m = 0;
    if (n <= max && tol_km <= 0.0) {
        memmove(olat, lat, sizeof(double) * (size_t)n);
        memmove(olon, lon, sizeof(double) * (size_t)n);
        return n;
    }
    keep = (unsigned char *)malloc((size_t)n);
    if (!keep) return 0;
    if (tol_km <= 0.0) tol_km = 0.01;
    while (dp_mark(lat, lon, n, tol_km, keep) > max) tol_km *= 2.0;
    for (i = 0; i < n; i++) {
        if (!keep[i]) continue;
        olat[m] = lat[i];
        olon[m] = lon[i];
        m++;
    }
    free(keep);
    return m;
}

static void route_bbox(traffic_focus_t *f) {
    int i;
    f->route_bbox[0] = f->route_bbox[1] = f->n_route ? f->route_lat[0] : 0.0;
    f->route_bbox[2] = f->route_bbox[3] = f->n_route ? f->route_lon[0] : 0.0;
    for (i = 0; i < f->n_route; i++) {
        if (f->route_lat[i] < f->route_bbox[0]) f->route_bbox[0] = f->route_lat[i];
        if (f->route_lat[i] > f->route_bbox[1]) f->route_bbox[1] = f->route_lat[i];
        if (f->route_lon[i] < f->route_bbox[2]) f->route_bbox[2] = f->route_lon[i];
        if (f->route_lon[i] > f->route_bbox[3]) f->route_bbox[3] = f->route_lon[i];
        f->route_cum[i] = i ? f->route_cum[i - 1] + geo_dist_km(f->route_lat[i - 1], f->route_lon[i - 1],
                                                                 f->route_lat[i], f->route_lon[i])
                            : 0.0;
    }
    f->route_km = f->n_route ? f->route_cum[f->n_route - 1] : 0.0;
}

/* focus_polyline_dist_km over the route (n_route >= 2), using the cumulative
 * lengths from route_bbox: focus_cost_km runs for every flow/incident
 * candidate, so the segment lengths are not recomputed per point. */
static double route_dist_km(const traffic_focus_t *f, double plat, double plon, double *along_km) {
    double kx = KM_PER_DEG * cos(plat * DEG2RAD), best = FAR_KM, best_along = 0.0;
    int i;
    for (i = 0; i + 1 < f->n_route; i++) {
        double t, d = seg_dist(kx, plat, plon, f->route_lat[i], f->route_lon[i],
                               f->route_lat[i + 1], f->route_lon[i + 1], &t);
        if (d < best) {
            best = d;
            best_along = f->route_cum[i] + t * (f->route_cum[i + 1] - f->route_cum[i]);
        }
    }
    *along_km = best_along;
    return best;
}

/* Keep the first FOCUS_ROUTE_KM of lat/lon (in place), interpolating the end.
 * Returns the new count. */
static int cap_length(double *lat, double *lon, int n) {
    double cum = 0.0;
    int i;
    for (i = 1; i < n; i++) {
        double seg = geo_dist_km(lat[i - 1], lon[i - 1], lat[i], lon[i]);
        if (cum + seg > FOCUS_ROUTE_KM && seg > 0.0) {
            double t = (FOCUS_ROUTE_KM - cum) / seg;
            lat[i] = lat[i - 1] + t * (lat[i] - lat[i - 1]);
            lon[i] = lon[i - 1] + t * (lon[i] - lon[i - 1]);
            return i + 1;
        }
        cum += seg;
    }
    return n;
}

void focus_init_position(traffic_focus_t *f, double lat, double lon) {
    memset(f, 0, sizeof(*f));
    f->has_pos = 1;
    f->lat = lat;
    f->lon = lon;
}

int focus_first_loc_ahead(const traffic_focus_t *f) {
    double kx = KM_PER_DEG * cos(f->lat * DEG2RAD), best = FAR_KM, bt = 0.0;
    int i, bi = 0;
    if (f->n_locs < 2) return 0;
    for (i = 0; i + 1 < f->n_locs; i++) {
        double t, d = seg_dist(kx, f->lat, f->lon, f->locs[i].lat, f->locs[i].lon,
                               f->locs[i + 1].lat, f->locs[i + 1].lon, &t);
        if (d < best) { best = d; bi = i; bt = t; }
    }
    /* The car is on segment bi, so locs[bi + 1] is ahead — and locs[bi] too
     * when the car is still before the first point. */
    if (bi == 0 && bt <= 0.0 &&
        geo_dist_km(f->lat, f->lon, f->locs[0].lat, f->locs[0].lon) > LOC_REACHED_KM)
        return 0;
    return bi + 1;
}

void focus_route_from_locs(traffic_focus_t *f) {
    int i, n = 0;
    f->n_route = 0;
    f->route_is_road = 0;
    f->route_km = 0.0;
    if (!f->guidance || !f->has_pos) return;
    f->route_lat[n] = f->lat;
    f->route_lon[n] = f->lon;
    n++;
    for (i = focus_first_loc_ahead(f); i < f->n_locs && n < FOCUS_ROUTE_MAX; i++) {
        if (geo_dist_km(f->route_lat[n - 1], f->route_lon[n - 1],
                          f->locs[i].lat, f->locs[i].lon) < LOC_MERGE_KM) continue;
        f->route_lat[n] = f->locs[i].lat;
        f->route_lon[n] = f->locs[i].lon;
        n++;
    }
    if (n < 2) return;
    f->n_route = cap_length(f->route_lat, f->route_lon, n);
    route_bbox(f);
}

double focus_set_route(traffic_focus_t *f, const double *lat, const double *lon, int n,
                       int is_road) {
    double kx = KM_PER_DEG * cos(f->lat * DEG2RAD), best = FAR_KM;
    double *tlat, *tlon;
    int i, k = 0, m = 0;
    if (n < 2) return -1.0;
    for (i = 0; i + 1 < n; i++) {
        double d = seg_dist(kx, f->lat, f->lon, lat[i], lon[i], lat[i + 1], lon[i + 1], NULL);
        if (d < best) { best = d; k = i; }
    }
    tlat = (double *)malloc(sizeof(double) * (size_t)(n + 1));
    tlon = (double *)malloc(sizeof(double) * (size_t)(n + 1));
    if (!tlat || !tlon) { free(tlat); free(tlon); return -1.0; }
    tlat[m] = f->lat;
    tlon[m] = f->lon;
    m++;
    for (i = k + 1; i < n; i++) {
        tlat[m] = lat[i];
        tlon[m] = lon[i];
        m++;
    }
    m = cap_length(tlat, tlon, m);
    f->n_route = m >= 2 ? simplify(tlat, tlon, m, is_road ? 0.02 : 0.0,
                                   f->route_lat, f->route_lon, FOCUS_ROUTE_MAX) : 0;
    f->route_is_road = is_road;
    free(tlat);
    free(tlon);
    route_bbox(f);
    return best;
}

void focus_point_ahead(const traffic_focus_t *f, double dist_km, double *lat, double *lon) {
    *lat = f->lat;
    *lon = f->lon;
    if (dist_km <= 0.0) return;
    if (f->n_route >= 2) {
        double cum = 0.0;
        int i;
        for (i = 0; i + 1 < f->n_route; i++) {
            double seg = geo_dist_km(f->route_lat[i], f->route_lon[i],
                                       f->route_lat[i + 1], f->route_lon[i + 1]);
            if (cum + seg >= dist_km && seg > 0.0) {
                double t = (dist_km - cum) / seg;
                *lat = f->route_lat[i] + t * (f->route_lat[i + 1] - f->route_lat[i]);
                *lon = f->route_lon[i] + t * (f->route_lon[i + 1] - f->route_lon[i]);
                return;
            }
            cum += seg;
        }
        *lat = f->route_lat[f->n_route - 1];
        *lon = f->route_lon[f->n_route - 1];
        return;
    }
    if (f->has_heading) {
        *lat = f->lat + dist_km * cos(f->heading * DEG2RAD) / KM_PER_DEG;
        *lon = f->lon + dist_km * sin(f->heading * DEG2RAD) /
                        (KM_PER_DEG * cos(f->lat * DEG2RAD));
    }
}

double focus_route_exit_km(const traffic_focus_t *f, double clat, double clon, double r_km) {
    double cum = 0.0;
    int i;
    if (f->n_route < 2) return 0.0;
    if (geo_dist_km(clat, clon, f->route_lat[0], f->route_lon[0]) > r_km) return 0.0;
    for (i = 0; i + 1 < f->n_route; i++) {
        double alat = f->route_lat[i], alon = f->route_lon[i];
        double blat = f->route_lat[i + 1], blon = f->route_lon[i + 1];
        double seg = geo_dist_km(alat, alon, blat, blon);
        if (geo_dist_km(clat, clon, blat, blon) > r_km) {
            /* Inside at a, outside at b: one crossing on a straight segment. */
            double lo = 0.0, hi = 1.0;
            int it;
            for (it = 0; it < 30; it++) {
                double mid = 0.5 * (lo + hi);
                if (geo_dist_km(clat, clon, alat + mid * (blat - alat),
                                  alon + mid * (blon - alon)) > r_km) hi = mid;
                else lo = mid;
            }
            return cum + lo * seg;
        }
        cum += seg;
    }
    return f->route_km;
}

int focus_route_slice(const traffic_focus_t *f, double from_km, double to_km, double tol_km,
                      double *lat, double *lon, int max) {
    double slat[FOCUS_ROUTE_MAX + 2], slon[FOCUS_ROUTE_MAX + 2], cum = 0.0;
    int i, n = 0;
    if (f->n_route < 2 || max < 2) return 0;
    if (from_km < 0.0) from_km = 0.0;
    if (to_km > f->route_km) to_km = f->route_km;
    if (to_km - from_km < 0.1) return 0;
    for (i = 0; i + 1 < f->n_route; i++) {
        double alat = f->route_lat[i], alon = f->route_lon[i];
        double blat = f->route_lat[i + 1], blon = f->route_lon[i + 1];
        double seg = geo_dist_km(alat, alon, blat, blon), end = cum + seg;
        if (seg > 0.0 && end > from_km && cum < to_km) {
            if (n == 0) {                       /* interpolated start */
                double t = (from_km - cum) / seg;
                if (t < 0.0) t = 0.0;
                slat[n] = alat + t * (blat - alat);
                slon[n] = alon + t * (blon - alon);
                n++;
            }
            if (end < to_km) {
                slat[n] = blat;
                slon[n] = blon;
                n++;
            } else {                            /* interpolated end */
                double t = (to_km - cum) / seg;
                slat[n] = alat + t * (blat - alat);
                slon[n] = alon + t * (blon - alon);
                n++;
                break;
            }
        }
        cum = end;
    }
    if (n < 2) return 0;
    return simplify(slat, slon, n, tol_km, lat, lon, max);
}

double focus_cost_km(const traffic_focus_t *f, double lat, double lon) {
    double d = geo_dist_km(f->lat, f->lon, lat, lon), w = 1.0, c;
    if (d <= FOCUS_NEAR_KM) return d;
    if (f->has_heading) {
        double off = geo_bearing_deg(f->lat, f->lon, lat, lon) - f->heading;
        w = 2.0 - cos(off * DEG2RAD);
    }
    c = FOCUS_NEAR_KM + (d - FOCUS_NEAR_KM) * w;
    if (f->n_route >= 2) {
        double tol = f->route_is_road ? ON_ROUTE_ROAD_KM : ON_ROUTE_CHORD_KM;
        double mlat = tol / KM_PER_DEG, mlon = tol / (KM_PER_DEG * cos(lat * DEG2RAD));
        if (lat >= f->route_bbox[0] - mlat && lat <= f->route_bbox[1] + mlat &&
            lon >= f->route_bbox[2] - mlon && lon <= f->route_bbox[3] + mlon) {
            double along, dr = route_dist_km(f, lat, lon, &along);
            if (dr <= tol) {
                double w_route = f->route_is_road ? ON_ROUTE_ROAD_W : ON_ROUTE_CHORD_W;
                double cr = FOCUS_NEAR_KM + dr +
                            (along > FOCUS_NEAR_KM ? (along - FOCUS_NEAR_KM) * w_route : 0.0);
                if (cr < c) c = cr;
            }
        }
    }
    return c;
}

/* ---- getMessages parsing ------------------------------------------------- */

/* Value of the first <tag>..</tag> in [p, end), or NULL. */
static const char *tag_value(const char *p, const char *end, const char *tag) {
    char open[40];
    const char *q;
    snprintf(open, sizeof(open), "<%s>", tag);
    q = strstr(p, open);
    if (!q || q >= end) return NULL;
    return q + strlen(open);
}

static int tag_double(const char *p, const char *end, const char *tag, double *v) {
    const char *s = tag_value(p, end, tag);
    char *e;
    if (!s) return 0;
    *v = strtod(s, &e);
    return e != s;
}

static int plausible(double lat, double lon) {
    return lat >= -90.0 && lat <= 90.0 && lon >= -180.0 && lon <= 180.0 &&
           !(lat == 0.0 && lon == 0.0);
}

/* "1970-01-01T01:39:34Z" -> seconds since 1970 (date part counts, so midnight
 * rollover works). -1 if unparseable. */
static long iso_seconds(const char *s) {
    int y, mo, d, h, mi, se;
    long days;
    if (!s || sscanf(s, "%d-%d-%dT%d:%d:%d", &y, &mo, &d, &h, &mi, &se) != 6) return -1;
    days = days_from_civil(y, mo, d);
    return days * 86400L + h * 3600L + mi * 60L + se;
}

int focus_parse_request(const char *xml, traffic_focus_t *f) {
    const char *end = xml + strlen(xml), *p, *locs_end, *fcd_start;
    double heading = 0.0, olat = 0.0, olon = 0.0, nlat = 0.0, nlon = 0.0, nhead = 0.0;
    long ot = -1, nt = -1;
    int have_heading = 0, n_fcd = 0, have_nhead = 0, i;

    memset(f, 0, sizeof(*f));

    /* <locations>: the car or last passed route point, then the route. */
    locs_end = strstr(xml, "</locations>");
    if (!locs_end) locs_end = xml;
    for (p = strstr(xml, "<loc>"); p && p < locs_end; p = strstr(p, "<loc>")) {
        const char *e = strstr(p, "</loc>");
        focus_loc_t *l;
        double v;
        if (!e) break;
        if (f->n_locs < FOCUS_LOC_MAX) {
            l = &f->locs[f->n_locs];
            if (tag_double(p, e, "lat", &l->lat) && tag_double(p, e, "lon", &l->lon) &&
                plausible(l->lat, l->lon)) {
                l->bearing = tag_double(p, e, "bearing", &v) ? (int)v : 0;
                l->stopover = tag_value(p, e, "isStopOver") &&
                              strncmp(tag_value(p, e, "isStopOver"), "true", 4) == 0;
                f->n_locs++;
            }
        }
        p = e + 6;
    }

    /* Top-level <heading> sits between </locations> and <fcdList>. */
    fcd_start = strstr(locs_end, "<fcdList>");
    if (tag_double(locs_end, fcd_start ? fcd_start : end, "heading", &heading))
        have_heading = 1;

    /* <fcdList>: recent positions, oldest first. */
    for (p = fcd_start ? strstr(fcd_start, "<fcd>") : NULL; p; p = strstr(p, "<fcd>")) {
        const char *e = strstr(p, "</fcd>");
        double la, lo, h;
        long t;
        if (!e) break;
        if (tag_double(p, e, "lat", &la) && tag_double(p, e, "lon", &lo) && plausible(la, lo)) {
            t = iso_seconds(tag_value(p, e, "timestamp"));
            if (n_fcd == 0 || (t >= 0 && ot >= 0 && t < ot)) { olat = la; olon = lo; ot = t; }
            if (n_fcd == 0 || t < 0 || nt < 0 || t >= nt) {
                nlat = la; nlon = lo; nt = t;
                have_nhead = tag_double(p, e, "heading", &h);
                if (have_nhead) nhead = h;
            }
            n_fcd++;
        }
        p = e + 6;
    }

    if (n_fcd > 0) {
        f->lat = nlat;
        f->lon = nlon;
        f->has_pos = 1;
    } else if (f->n_locs > 0) {
        f->lat = f->locs[0].lat;
        f->lon = f->locs[0].lon;
        f->has_pos = 1;
    }
    if (!f->has_pos) return 0;

    if (n_fcd >= 2) {
        double moved = geo_dist_km(olat, olon, nlat, nlon);
        if (ot >= 0 && nt > ot) f->speed_kmh = moved / (double)(nt - ot) * 3600.0;
        if (moved >= HEADING_MIN_MOVE_KM) {
            f->has_heading = 1;
            f->heading = have_heading ? heading
                       : have_nhead   ? nhead
                       : geo_bearing_deg(olat, olon, nlat, nlon);
            while (f->heading < 0.0) f->heading += 360.0;
            while (f->heading >= 360.0) f->heading -= 360.0;
        }
    }

    for (i = 0; i < f->n_locs; i++)
        if (f->locs[i].stopover) f->guidance = f->n_locs >= 2;
    focus_route_from_locs(f);
    return 1;
}

/* ---- HERE flexible polyline ---------------------------------------------- */

static const char FP_TABLE[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";

static int fp_put_uv(unsigned long long v, char *out, size_t outsz, size_t *pos) {
    while (v > 0x1F) {
        if (*pos + 1 >= outsz) return 0;
        out[(*pos)++] = FP_TABLE[(v & 0x1F) | 0x20];
        v >>= 5;
    }
    if (*pos + 1 >= outsz) return 0;
    out[(*pos)++] = FP_TABLE[v];
    return 1;
}

static int fp_put_sv(long long v, char *out, size_t outsz, size_t *pos) {
    unsigned long long u = (unsigned long long)v << 1;
    if (v < 0) u = ~u;
    return fp_put_uv(u, out, outsz, pos);
}

static long long fp_round(double v) {
    double r = floor(fabs(v) * 100000.0 + 0.5);
    return (long long)(v < 0.0 ? -r : r);
}

size_t flexpolyline_encode(const double *lat, const double *lon, int n, char *out, size_t outsz) {
    size_t pos = 0;
    long long plat = 0, plon = 0;
    int i;
    if (!fp_put_uv(1, out, outsz, &pos) || !fp_put_uv(5, out, outsz, &pos)) return 0;
    for (i = 0; i < n; i++) {
        long long a = fp_round(lat[i]), b = fp_round(lon[i]);
        if (!fp_put_sv(a - plat, out, outsz, &pos) || !fp_put_sv(b - plon, out, outsz, &pos))
            return 0;
        plat = a;
        plon = b;
    }
    out[pos] = '\0';
    return pos;
}

int flexpolyline_decode(const char *s, size_t len, double *lat, double *lon, int max) {
    unsigned long long v = 0, hdr = 0;
    long long acc[3] = {0, 0, 0};
    double mul = 1.0;
    int shift = 0, nval = 0, dims = 2, count = 0, k;
    size_t i;
    for (i = 0; i < len; i++) {
        const char *c = strchr(FP_TABLE, s[i]);
        int x;
        if (!c || !s[i]) return -1;
        x = (int)(c - FP_TABLE);
        if (shift > 60) return -1;
        v |= (unsigned long long)(x & 0x1F) << shift;
        if (x & 0x20) { shift += 5; continue; }
        if (nval == 0) {
            if (v != 1) return -1;              /* format version */
        } else if (nval == 1) {
            hdr = v;
            for (k = 0; k < (int)(hdr & 15); k++) mul *= 10.0;
            if ((hdr >> 4) & 7) dims = 3;
        } else {
            long long sv = (v & 1) ? (long long)~(v >> 1) : (long long)(v >> 1);
            int dim = (nval - 2) % dims;
            acc[dim] += sv;
            if (dim == 1) {
                if (count < max) {
                    lat[count] = (double)acc[0] / mul;
                    lon[count] = (double)acc[1] / mul;
                }
                count++;
            }
        }
        nval++;
        v = 0;
        shift = 0;
    }
    return shift ? -1 : count;
}
