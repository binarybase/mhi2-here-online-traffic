/* focus_test.c — host test for traffic_focus (heading / route aiming and
 * ranking of the HERE data). Requests are shaped like the bundle's real
 * getMessages (esotrace 267) but use synthetic coordinates.
 *
 * Build: ./build.sh focus-test
 */
#include "traffic_focus.h"
#include "util.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

static int failures = 0;

#define CHECK(cond, ...) do { \
    if (!(cond)) { printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); \
                   printf("\n"); failures++; } } while (0)
#define NEAR(a, b, tol) (fabs((a) - (b)) <= (tol))

/* Guidance active, car moving 54 km/h on bearing 300; loc0 is the route point
 * it passed 300 m ago, then a route point 6 km ahead, then the destination 7 km
 * north of that. */
static const char *REQ_GUIDANCE =
    "<getMessages version=\"1\"><sessionId>LOCAL</sessionId><locations>"
    "<loc><order>0</order><lat>49.400674</lat><lon>15.198207</lon><bearing>300</bearing>"
    "<country>CZ</country><formOfWay>0</formOfWay><functionalRoadClass>1</functionalRoadClass><roadNumber/></loc>"
    "<loc><order>1</order><lat>49.428973</lat><lon>15.122897</lon><bearing>0</bearing>"
    "<country>CZ</country><formOfWay>0</formOfWay><functionalRoadClass>3</functionalRoadClass><roadNumber/></loc>"
    "<loc><order>2</order><lat>49.491855</lat><lon>15.122897</lon><bearing>0</bearing>"
    "<isStopOver>true</isStopOver><country>CZ</country><formOfWay>0</formOfWay>"
    "<functionalRoadClass>7</functionalRoadClass><roadNumber/></loc></locations>"
    "<heading>300</heading><roaming>false</roaming><fcdList>"
    "<fcd><timestamp>1970-01-01T23:59:45Z</timestamp><lat>49.400000</lat><lon>15.200000</lon>"
    "<heading>299</heading><velocity unit=\"kmh\">4</velocity></fcd>"
    "<fcd><timestamp>1970-01-02T00:00:00Z</timestamp><lat>49.401011</lat><lon>15.197310</lon>"
    "<heading>300</heading><velocity unit=\"kmh\">4</velocity></fcd>"
    "<fcd><timestamp>1970-01-02T00:00:15Z</timestamp><lat>49.402021</lat><lon>15.194621</lon>"
    "<heading>301</heading><velocity unit=\"kmh\">5</velocity></fcd></fcdList></getMessages>";

/* No guidance, parked: one loc (the car), FCDs on the same spot. */
static const char *REQ_PARKED =
    "<getMessages version=\"1\"><sessionId>LOCAL</sessionId><locations>"
    "<loc><order>0</order><lat>49.5</lat><lon>15.5</lon><bearing>0</bearing><country>CZ</country>"
    "<roadNumber/></loc></locations><heading>123</heading><roaming>false</roaming><fcdList>"
    "<fcd><timestamp>1970-01-01T01:00:00Z</timestamp><lat>49.500001</lat><lon>15.500001</lon>"
    "<heading>123</heading><velocity unit=\"kmh\">0</velocity></fcd>"
    "<fcd><timestamp>1970-01-01T01:00:15Z</timestamp><lat>49.500002</lat><lon>15.500001</lon>"
    "<heading>123</heading><velocity unit=\"kmh\">0</velocity></fcd></fcdList></getMessages>";

/* Guidance just started: the car has not reached loc0 yet (no FCD list). */
static const char *REQ_START =
    "<getMessages version=\"1\"><locations>"
    "<loc><order>0</order><lat>49.5</lat><lon>15.5</lon><bearing>0</bearing></loc>"
    "<loc><order>1</order><lat>49.5</lat><lon>15.6</lon><bearing>90</bearing></loc>"
    "<loc><order>2</order><lat>49.5</lat><lon>15.7</lon><bearing>90</bearing>"
    "<isStopOver>true</isStopOver></loc></locations><heading>90</heading></getMessages>";

/* Point dist_km from (lat, lon) on bearing deg (small-distance approximation). */
static void offset(double lat, double lon, double bearing, double dist_km, double *olat, double *olon) {
    double r = bearing * 3.14159265358979323846 / 180.0;
    *olat = lat + dist_km * cos(r) / 111.32;
    *olon = lon + dist_km * sin(r) / (111.32 * cos(lat * 3.14159265358979323846 / 180.0));
}

static void test_polyline(void) {
    const double lat[4] = {50.1022829, 50.1020076, 50.1006313, 50.0987800};
    const double lon[4] = {8.6982122, 8.6956695, 8.6914960, 8.6875156};
    char buf[128];
    double dlat[4], dlon[4];
    int i, n;
    size_t len = flexpolyline_encode(lat, lon, 4, buf, sizeof(buf));
    /* The example in HERE's flexible-polyline README. */
    CHECK(len > 0 && strcmp(buf, "BFoz5xJ67i1B1B7PzIhaxL7Y") == 0, "encode: '%s'", buf);
    n = flexpolyline_decode(buf, len, dlat, dlon, 4);
    CHECK(n == 4, "decode count %d", n);
    for (i = 0; i < n && i < 4; i++)
        CHECK(NEAR(dlat[i], lat[i], 6e-6) && NEAR(dlon[i], lon[i], 6e-6), "decode point %d", i);
    CHECK(flexpolyline_decode(buf, len, NULL, NULL, 0) == 4, "count-only decode");
    CHECK(flexpolyline_decode("BFoz5x!", 7, dlat, dlon, 4) == -1, "malformed accepted");
    CHECK(flexpolyline_encode(lat, lon, 4, buf, 10) == 0, "short buffer accepted");
    printf("== flexible polyline: ok\n");
}

static void test_parse(void) {
    traffic_focus_t f;
    CHECK(focus_parse_request(REQ_GUIDANCE, &f) == 1, "guidance: no position");
    CHECK(NEAR(f.lat, 49.402021, 1e-6) && NEAR(f.lon, 15.194621, 1e-6),
          "car is not the newest FCD: %f,%f", f.lat, f.lon);
    CHECK(f.has_heading && NEAR(f.heading, 300.0, 0.01), "heading %d %f", f.has_heading, f.heading);
    CHECK(NEAR(f.speed_kmh, 54.0, 1.5), "speed %f (across midnight)", f.speed_kmh);
    CHECK(f.n_locs == 3 && f.guidance && f.locs[2].stopover && !f.locs[1].stopover,
          "locs %d guidance %d", f.n_locs, f.guidance);
    CHECK(focus_first_loc_ahead(&f) == 1, "first loc ahead %d", focus_first_loc_ahead(&f));
    CHECK(f.n_route == 3 && !f.route_is_road && NEAR(f.route_lat[1], 49.428973, 1e-9),
          "chord route: %d points", f.n_route);
    CHECK(NEAR(f.route_km, 13.0, 0.15), "route %f km", f.route_km);
    printf("== guidance request: car %.6f,%.6f heading %.0f %.1f km/h, route %d pts %.2f km\n",
           f.lat, f.lon, f.heading, f.speed_kmh, f.n_route, f.route_km);

    CHECK(focus_parse_request(REQ_PARKED, &f) == 1, "parked: no position");
    CHECK(!f.has_heading && !f.guidance && f.n_route == 0 && f.speed_kmh < 1.0,
          "parked: heading %d guidance %d route %d speed %f", f.has_heading, f.guidance,
          f.n_route, f.speed_kmh);

    CHECK(focus_parse_request(REQ_START, &f) == 1, "start: no position");
    CHECK(NEAR(f.lat, 49.5, 1e-9) && !f.has_heading && f.guidance, "start: pos/heading/guidance");
    CHECK(focus_first_loc_ahead(&f) == 1 && f.n_route == 3, "start: first ahead %d route %d",
          focus_first_loc_ahead(&f), f.n_route);

    CHECK(focus_parse_request("<getMessages><sessionId/></getMessages>", &f) == 0, "empty accepted");
    printf("== request parsing: ok\n");
}

static void test_cost(void) {
    traffic_focus_t f;
    double lat, lon, c_ahead, c_side, c_behind, c_near;
    focus_init_position(&f, 49.5, 15.5);
    offset(49.5, 15.5, 270, 10, &lat, &lon);
    CHECK(NEAR(focus_cost_km(&f, lat, lon), 10.0, 0.05), "no heading: plain distance");

    f.has_heading = 1;
    f.heading = 90;
    offset(49.5, 15.5, 90, 10, &lat, &lon);   c_ahead  = focus_cost_km(&f, lat, lon);
    offset(49.5, 15.5, 0, 10, &lat, &lon);    c_side   = focus_cost_km(&f, lat, lon);
    offset(49.5, 15.5, 270, 10, &lat, &lon);  c_behind = focus_cost_km(&f, lat, lon);
    offset(49.5, 15.5, 270, 1.5, &lat, &lon); c_near   = focus_cost_km(&f, lat, lon);
    CHECK(NEAR(c_ahead, 10, 0.1) && NEAR(c_side, 18, 0.2) && NEAR(c_behind, 26, 0.2),
          "heading weights: ahead %f side %f behind %f", c_ahead, c_side, c_behind);
    CHECK(NEAR(c_near, 1.5, 0.01), "visible map is plain distance: %f", c_near);
    printf("== cost, heading east: 10 km ahead %.1f, side %.1f, behind %.1f; 1.5 km behind %.2f\n",
           c_ahead, c_side, c_behind, c_near);
}

/* A road route from 5 km behind the car to 100 km ahead, east, gently curving
 * (1001 points), installed with focus_set_route. */
static void test_route(void) {
    static double rlat[1001], rlon[1001];
    double lat, lon, c_on, c_off, c_off_near, exit_km, slat[150], slon[150];
    traffic_focus_t f;
    int i, n;
    for (i = 0; i < 1001; i++) {
        double km = -5.0 + i * 0.105;
        offset(49.5, 15.5, 90, km, &rlat[i], &rlon[i]);
        rlat[i] += 0.002 * sin(km / 7.0);          /* ~200 m wiggle */
    }
    focus_init_position(&f, 49.5, 15.5);
    f.has_heading = 1;
    f.heading = 90;
    f.speed_kmh = 110;
    CHECK(focus_set_route(&f, rlat, rlon, 1001, 1) < 0.25, "car not on the route");
    CHECK(f.route_is_road && f.n_route >= 2 && f.n_route <= FOCUS_ROUTE_MAX, "route points %d", f.n_route);
    CHECK(f.route_lat[0] == 49.5 && f.route_lon[0] == 15.5, "route does not start at the car");
    CHECK(NEAR(f.route_km, 100.0, 0.8), "route ahead %f km", f.route_km);

    focus_point_ahead(&f, 20.0, &lat, &lon);
    CHECK(NEAR(geo_dist_km(49.5, 15.5, lat, lon), 20.0, 0.3), "20 km ahead is %f km away",
          geo_dist_km(49.5, 15.5, lat, lon));

    offset(49.5, 15.5, 90, 30, &lat, &lon);
    lat += 0.002 * sin(30.0 / 7.0);
    c_on = focus_cost_km(&f, lat, lon);
    offset(49.5, 15.5, 0, 20, &lat, &lon);
    c_off = focus_cost_km(&f, lat, lon);
    offset(49.5, 15.5, 80, 20, &lat, &lon);       /* ahead but ~3.5 km off the road */
    c_off_near = focus_cost_km(&f, lat, lon);
    CHECK(NEAR(c_on, 4.8, 0.4), "on route 30 km: %f", c_on);
    CHECK(c_on < c_off_near && c_off_near < c_off, "on %f < ahead-off %f < side %f",
          c_on, c_off_near, c_off);

    exit_km = focus_route_exit_km(&f, 49.5, 15.5, 50.0);
    CHECK(NEAR(exit_km, 50.0, 0.5), "exit %f", exit_km);
    CHECK(focus_route_exit_km(&f, 49.5, 15.5, 200.0) == f.route_km, "never exits");
    n = focus_route_slice(&f, exit_km - 5.0, 300.0, 0.1, slat, slon, 150);
    CHECK(n >= 2 && n <= 150, "slice %d points", n);
    CHECK(NEAR(geo_dist_km(49.5, 15.5, slat[0], slon[0]), 45.0, 0.6) &&
          NEAR(geo_dist_km(49.5, 15.5, slat[n - 1], slon[n - 1]), 100.0, 1.0),  /* clamped to the end */
          "slice ends %f .. %f km", geo_dist_km(49.5, 15.5, slat[0], slon[0]),
          geo_dist_km(49.5, 15.5, slat[n - 1], slon[n - 1]));
    CHECK(focus_route_slice(&f, 10.0, 10.05, 0.1, slat, slon, 150) == 0, "empty slice");
    n = focus_route_slice(&f, 0.0, 100.0, 0.001, slat, slon, 20);
    CHECK(n >= 2 && n <= 20, "slice cap: %d", n);
    printf("== road route: %d pts %.1f km; on route 30 km %.1f, 3.5 km off at 20 km %.1f, side 20 km %.1f; exit %.1f km\n",
           f.n_route, f.route_km, c_on, c_off_near, c_off, exit_km);
}

int main(void) {
    test_polyline();
    test_parse();
    test_cost();
    test_route();
    printf(failures ? "== %d FAILURE(S) ==\n" : "== all checks passed ==\n", failures);
    return failures ? 1 : 0;
}
