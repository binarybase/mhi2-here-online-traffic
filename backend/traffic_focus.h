/*
 * traffic_focus.h — where the car is heading, read from the head unit's
 * getMessages request: position, direction of travel, speed and (with route
 * guidance) the route ahead. The backend uses it to aim the HERE queries ahead
 * of the car and along the route, and to rank flow/incidents when the TPEG
 * budget binds: the visible map first, then the route, then ahead of the car,
 * then the sides, then behind.
 *
 * Request shape (bundle 1.0.0.20181126, esotrace 267):
 *   <getMessages version="1"><sessionId/>
 *     <locations>                     PositionUtils.consolidatingRoute(.., 10):
 *       <loc><order>0</order><lat/><lon/><bearing/>...</loc>   the car, or the
 *       ...                           last passed route point; then <= 9 route
 *       <loc>...<isStopOver>true</isStopOver>...</loc>         points, dense
 *     </locations>                    near the car, sparse far ahead; the
 *     <heading>301</heading>          destination last. No guidance = 1 loc.
 *     <fcdList><fcd><timestamp/><lat/><lon/><heading/><velocity/></fcd>...
 *   </getMessages>                    (last ~30 s, oldest first; <velocity> is
 *                                      not km/h, so speed comes from positions)
 *
 * Geometry is equirectangular in km (good to <1% at these distances) — this
 * ranks and aims queries, it is not navigation.
 */
#ifndef TRAFFIC_FOCUS_H
#define TRAFFIC_FOCUS_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define FOCUS_LOC_MAX    16   /* <loc> route points kept (the bundle sends <= 10)  */
#define FOCUS_ROUTE_MAX 300   /* route polyline points (= HERE's corridor limit)   */
#define FOCUS_ROUTE_KM  400.0 /* route kept ahead of the car                        */
#define FOCUS_NEAR_KM     2.0 /* the visible map: always first, plain distance      */

typedef struct {
    double lat, lon;
    int    bearing;           /* deg as sent; 0 also means "unknown"            */
    int    stopover;          /* <isStopOver>true: destination or a stop         */
} focus_loc_t;

typedef struct {
    int    has_pos;
    double lat, lon;          /* car: newest <fcd>, else locations[0]            */
    int    has_heading;       /* moved far enough for the heading to mean much   */
    double heading;           /* deg clockwise from north                        */
    double speed_kmh;         /* FCD displacement / time; 0 if unknown           */
    int    n_locs;
    focus_loc_t locs[FOCUS_LOC_MAX];
    int    guidance;          /* route guidance active (>= 2 locs, a stopover)   */
    /* Route ahead of the car, car first; n_route = 0 without guidance. */
    int    n_route;
    int    route_is_road;     /* 1 = road geometry, 0 = chords between the locs  */
    double route_km;
    double route_lat[FOCUS_ROUTE_MAX];
    double route_lon[FOCUS_ROUTE_MAX];
    double route_cum[FOCUS_ROUTE_MAX]; /* km along the route at each point   */
    double route_bbox[4];     /* min lat, max lat, min lon, max lon             */
} traffic_focus_t;

/* Position only: no heading, no route, so focus_cost_km is plain distance. */
void   focus_init_position(traffic_focus_t *f, double lat, double lon);

/* Parse a getMessages XML (NUL-terminated). Fills position, heading, speed,
 * locs and — with guidance — the chord route (focus_route_from_locs).
 * Returns 1 when a plausible car position was found. */
int    focus_parse_request(const char *xml, traffic_focus_t *f);

/* Index of the first loc still ahead of the car: the bundle's list starts at
 * the car or at the last route point it passed. */
int    focus_first_loc_ahead(const traffic_focus_t *f);

/* Route = car + the locs ahead (straight chords). */
void   focus_route_from_locs(traffic_focus_t *f);

/* Install road geometry for the route (e.g. HERE routing): keeps the part
 * ahead of the car's nearest point, up to FOCUS_ROUTE_KM, simplified to
 * FOCUS_ROUTE_MAX points. Returns the car's distance to the polyline (km), or
 * -1 (route unchanged) if n < 2. */
double focus_set_route(traffic_focus_t *f, const double *lat, const double *lon, int n,
                       int is_road);

/* Distance (km) from a point to a polyline; *along_km (if non-NULL) gets the
 * distance along the polyline to the nearest point. Large if n < 1. */
double focus_polyline_dist_km(const double *lat, const double *lon, int n,
                              double plat, double plon, double *along_km);

/* The point dist_km ahead of the car: along the route if there is one, else
 * along the heading, else the car itself. */
void   focus_point_ahead(const traffic_focus_t *f, double dist_km, double *lat, double *lon);

/* Distance along the route where it first leaves the circle (clat, clon,
 * r_km); route_km if it never does. */
double focus_route_exit_km(const traffic_focus_t *f, double clat, double clon, double r_km);

/* Route between along-route distances [from_km, to_km], simplified
 * (Douglas-Peucker, tolerance tol_km, raised until it fits) to at most max
 * points. Returns the count (0 = empty slice). */
int    focus_route_slice(const traffic_focus_t *f, double from_km, double to_km, double tol_km,
                         double *lat, double *lon, int max);

/* Relevance cost of a point, in km-equivalents (lower = more relevant):
 *   within FOCUS_NEAR_KM of the car    distance (the visible map)
 *   beyond, off route                  NEAR + (d - NEAR) * (2 - cos(angle off
 *                                      the heading)): ahead x1, side x2, behind x3
 *   on the route (guidance)            NEAR + (along-route km - NEAR) * 0.1
 *                                      (0.25 on the chord fallback)
 * Without heading or route this is plain distance. */
double focus_cost_km(const traffic_focus_t *f, double lat, double lon);

/* HERE flexible polyline, 2D, precision 5. encode returns the string length
 * (NUL-terminated in out) or 0 if outsz is too small. decode returns the total
 * number of points (only the first `max` are stored), or -1 if malformed. */
size_t flexpolyline_encode(const double *lat, const double *lon, int n, char *out, size_t outsz);
int    flexpolyline_decode(const char *s, size_t len, double *lat, double *lon, int max);

#ifdef __cplusplus
}
#endif

#endif /* TRAFFIC_FOCUS_H */
