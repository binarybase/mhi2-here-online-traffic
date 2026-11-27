/*
 * traffic_backend.cpp — native on-device online-traffic backend for Audi MHI2
 * (QNX Neutrino 6.5, ARMv7le / Tegra2). Cross-compiled with ntoarmv7-g++.
 *
 * ROLE
 *   The head unit's online-traffic OSGi bundle is patched (PatchOnlineTraffic)
 *   so that, after Audi mints a valid session (HR->SI remap), every getMessages
 *   request is sent to THIS server instead of tts-audivw.tomtom.com, and the
 *   AES key is nulled. With a null key the wire protocol degrades to:
 *
 *     request  body = gzip( XML )                (no AES, no length prefix)
 *     response body = raw TPEG bytes             (no AES, no gzip)
 *
 *   So this server:
 *     1. accepts the POST on uap0 (10.173.189.1) / loopback,
 *     2. gunzips the request body and logs the getMessages XML (position, tid),
 *     3. replies 200 with a valid (empty) TPEG envelope and the tid+1 header
 *        the bundle expects.
 *
 * MILESTONE 1 (this file): capture + echo.
 *   - Proves cross-compile + deploy + autostart + the redirect patch.
 *   - Captures the REAL request XML the bundle sends (saved under /tmp) so we
 *     can finalise the TomTom->TPEG encoder.
 *   - Keeps the head unit happy (valid empty container => "no traffic").
 *   TomTom fetch (TLS via mbedTLS) + real TPEG encoding are added next.
 *
 * DEPENDENCIES: POSIX sockets (-lsocket), zlib (-lz), libm (-lm). No C++ STL
 * beyond <string>; targets gcc 4.x / gnu++0x on QNX 6.5.
 *
 * ONLINE POI SEARCH: the patched service.dsi.poi bundle (PatchPoiSearch) sends
 *   GET /poi/<service>?key=..&lat=..&lon=..  to this server instead of Audi's
 *   serviceList-resolved poi_v2 endpoint; it is answered from HERE Geocoding &
 *   Search (discover/browse) as the bundle's POIOnlineSearchResult XML.
 *   Voice search arrives as POST /poi/poivoice_v1 with the head unit's Speex
 *   upload, which is transcribed by Google Speech-to-Text first.
 *
 * AUDI CONNECT RELAY (mbb_relay.h): ports 8100/8101 forward the head unit's
 *   plain-HTTP Audi connect requests to VW's MBB hosts over TLS 1.2, which its
 *   TLS-1.0-only J9 can no longer reach (service list, weather, news, ...).
 *
 * Usage: traffic_backend [-b bind_ip] [-p port] [-l logfile] [-k here.key] [-g google_stt.key]
 *                        [-R relay_public_host|none] [-C ca_bundle.pem] [-W weather_asset_dir]
 *        defaults: -b 0.0.0.0  -p 8099  -l /tmp/traffic_backend.log
 *                  -k /mnt/app/armle/etc/here.key  -g /mnt/app/armle/etc/google_stt.key
 *                  -R 10.173.189.1  -C /mnt/ota/app/certs/ca-bundle.crt
 *                  -W /mnt/app/armle/etc/weather
 *        traffic_backend -S '/poi/poi_v2?key=..&lat=..&lon=..' [-V upload.spx]
 *          one-shot: print the POI XML for that request (voice: -V file) and exit
 */

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>
#include <algorithm>
#include <ctime>

#include <unistd.h>
#include <signal.h>
#include <errno.h>
#include <sys/socket.h>
#include <sys/select.h>
#include <netinet/in.h>
#include <arpa/inet.h>


#include "here_source.h"
#include "here_fetch.h"
#include "http_util.h"
#include "https_client.h"
#include "log.h"
#include "mutex_lock.h"
#include "poi_service.h"
#include "util.h"
#include "tls_stream.h"
#include "tpeg_encode.h"
#include "traffic_focus.h"
#include "google_auth.h"
#include "mbb_relay.h"
#include "web_util.h"
#include "rhmi_weather.h"
#include "rhmi_news.h"

// ── Empty TPEG envelope (raw, on-disk decrypted form). ────────────────────────
// Captured from the live SI session: a valid TISA TPEG2 container carrying zero
// messages. The native decoder parses this as "no traffic in area".
static const unsigned char EMPTY_TPEG[] = {
    0xff, 0x0f, 0x00, 0x04, 0x1e, 0x82, 0x01, 0x00, 0x00, 0x00, 0x00
};
static const int EMPTY_TPEG_LEN = (int) sizeof(EMPTY_TPEG);

// Last successfully built TPEG stream. On a transient fetch failure (cellular
// handover, tunnel, border crossing) we keep serving this instead of blanking
// the overlay to EMPTY_TPEG, up to LAST_TPEG_MAX_AGE_S old.
static std::string g_last_tpeg;
static time_t      g_last_tpeg_time = 0;
static const int   LAST_TPEG_MAX_AGE_S = 600;   // 10 min
// Held by a traffic poll (handle_conn) from the fetch to the last-stream update:
// it owns the two above, the HERE pools and the route cache. Polls take turns;
// POI and relay requests run alongside. Dump mode is single-threaded.
static pthread_mutex_t g_traffic_mu = PTHREAD_MUTEX_INITIALIZER;
// Number of fetch attempts per poll before giving up (covers brief drops).
static const int   HERE_FETCH_ATTEMPTS = 3;
// If the incidents fetch (incl. retries) already burned this many ms, skip the
// optional flow overlay this poll so a degraded link can't stack a second
// multi-second stall — incidents matter more than flow colouring.
static const long  FLOW_SKIP_AFTER_MS = 30000;

// Update intervals advertised back to the bundle (seconds).
static const int FREQ_LONG_S  = 120;
static const int FREQ_SHORT_S = 30;

// Voice POI uploads (POST /poi/poivoice_v1, ~27.8 kbit/s Speex) and relay
// request bodies are read with this cap; the recv() timeout matches the
// bundle's encoder, which gives up after 20 s without audio.
static const size_t VOICE_MAX_BYTES = 512 * 1024;
static const int    RECV_TIMEOUT_S  = 20;

// Audi connect relay (mbb_relay.h): the address the head unit reaches the
// relay ports on ("none" disables them) and the CA bundle VW's chain is
// verified against — the head unit's own, as used by its stock HTTP stack.
static const char*  g_relay_public = "10.173.189.1";
static const char*  g_relay_ca     = "/mnt/ota/app/certs/ca-bundle.crt";
static const size_t RELAY_MAX_BODY = 1024 * 1024;

// Radius (metres) of the HERE query circle around the head unit's position.
// Native Audi Connect lists ~220 incidents spanning ~60 km around the car.
// 50 km is HERE's maximum allowed circle radius and returns ~180 incidents,
// covering a comparable region.
static const int  HERE_RADIUS_M = 50000;
// Adaptive flow circle. HERE's flow response balloons in dense cities: ~6 MB
// decoded (1.1 MB gzipped) at 50 km over Prague, vs ~2.5 MB at 15 km, and rural
// 50 km is small (few segments). A multi-MB burst every poll over the car's
// tethered link destabilises it, so we shrink the FLOW radius hard where
// incidents are dense and only keep the full 50 km where they're sparse
// (rural/highway, where the payload is small anyway). Incidents always use the
// full HERE_RADIUS_M so the message list stays comparable to native.
static const int  FLOW_RADIUS_URBAN_M = 15000;
static const int  FLOW_RADIUS_MID_M   = 30000;
static const int  FLOW_RADIUS_RURAL_M = 50000;
// Max incidents emitted per poll — the most relevant ones (focus_cost_km) out
// of the candidate pool below.
static const int  HERE_MAX_INCIDENTS = 256;
// Incident candidates: the whole 50 km circle (Prague returns ~700, which the
// parser used to cut to the first 256 in HERE's order) plus the route corridor.
static const int  HERE_INCIDENT_POOL = 768;
static const int  HERE_INCIDENT_ROUTE_POOL = 256;
// Flow candidate pool the encoder fills the emit budget from, nearest-first.
// Sized to hold the whole urban 15 km circle (~4950 segments) without HERE-order
// truncation, so the nearest-first selection sees every near-car segment before
// picking the emit budget. Only ~9% of Czech (table 25) codes resolve on this
// unit's TMC table, so this is a generous candidate pool, not the emitted count
// (that is TPEG_FLOW_MSG_MAX).
static const int  HERE_MAX_FLOW = 5120;
// Extra flow candidates from the route corridor (r = 1 km over <= 120 km).
static const int  HERE_MAX_FLOW_ROUTE = 1024;

// Where the driver is heading (traffic_focus.h). The query circles lean ahead
// of the car by up to INC_AHEAD_MAX_KM (incidents) / half the flow radius,
// scaled by speed: none below AHEAD_MIN_KMH (in town the heading changes every
// few hundred metres), full from AHEAD_FULL_KMH. The car stays well inside
// both circles (>= 30 km / >= 7.5 km margin), so the visible map never loses
// coverage.
static const double INC_AHEAD_MAX_KM = 20.0;
static const double AHEAD_MIN_KMH    = 30.0;
static const double AHEAD_FULL_KMH   = 100.0;
// With guidance, a HERE corridor covers the route beyond the circles:
// incidents to INC_ROUTE_KM, flow to FLOW_ROUTE_KM along the route. Radii are
// for road geometry (HERE routing) and for the chord fallback, which strays
// km from the road between the bundle's sparse route points. HERE caps a
// corridor at 5000 m and 300 points.
static const double INC_ROUTE_KM          = 300.0;
static const double FLOW_ROUTE_KM         = 120.0;
static const int    INC_CORRIDOR_ROAD_M   = 2000;
static const int    INC_CORRIDOR_CHORD_M  = 5000;
static const int    FLOW_CORRIDOR_ROAD_M  = 1000;
static const int    FLOW_CORRIDOR_CHORD_M = 3000;
static const int    CORRIDOR_POINTS       = 150;   // keeps the GET URL ~1.5 KB
// Road geometry of the guidance route, from HERE Routing v8 through the
// bundle's route points, cached until the destination changes or the car / a
// route point is more than ROUTE_MATCH_KM off it (the head unit re-routed).
// A failed request falls back to chords for ROUTE_RETRY_S.
static const double ROUTE_MATCH_KM = 1.0;
static const long   ROUTE_RETRY_S  = 60;

static const long LOG_MAX_BYTES = 256 * 1024;
// Per-poll request/response dumps to /tmp (also RAM). OFF by default so a long
// drive can't fill shmem; enable for bench debugging via OT_CAPTURE or the flag
// file /tmp/ot_capture (checked once at startup).
static bool g_capture = false;
static std::string g_here_key;   // HERE apiKey (loaded at startup; never logged)

// Extract "tid" from the request target query string (?tid=N or &tid=N).
static int parse_tid(const std::string& target) {
    size_t p = target.find("tid=");
    if (p == std::string::npos) return -1;
    return atoi(target.c_str() + p + 4);
}

// Order incidents nearest-to-car first so the head unit lists the closest
// incidents at the top, like native TomTom (which sorts by distance). qsort
// has no user-data argument, so the reference position is passed via file-scope
// statics (set and used under g_traffic_mu).
static double g_inc_ref_lat = 0.0, g_inc_ref_lon = 0.0;
static int inc_dist_cmp(const void *pa, const void *pb) {
    const here_incident_t *a = (const here_incident_t *)pa;
    const here_incident_t *b = (const here_incident_t *)pb;
    if (a->has_coord != b->has_coord) return a->has_coord ? -1 : 1;
    if (!a->has_coord) return 0;
    double da = geo_dist_km(g_inc_ref_lat, g_inc_ref_lon, a->lat, a->lon);
    double db = geo_dist_km(g_inc_ref_lat, g_inc_ref_lon, b->lat, b->lon);
    return da < db ? -1 : da > db ? 1 : 0;
}

// Choose the flow query radius from local incident density: the distance from
// the incidents circle's centre (lat, lon) to the k-th nearest incident is
// small in a city and large in open country. Incidents without a decoded
// coordinate don't count, so too few safely falls back to the rural radius.
static int pick_flow_radius(const here_incident_t* incs, int n,
                            double lat, double lon) {
    const int K = 150;                       // need this many to call it "urban"
    std::vector<double> d;
    d.reserve((size_t) n);
    for (int i = 0; i < n; ++i)
        if (incs[i].has_coord) d.push_back(geo_dist_km(lat, lon, incs[i].lat, incs[i].lon));
    if ((int) d.size() < K) return FLOW_RADIUS_RURAL_M;
    std::nth_element(d.begin(), d.begin() + (K - 1), d.end());
    double dk_km = d[K - 1];
    if (dk_km <= 30.0) return FLOW_RADIUS_URBAN_M;     // 150 incidents in 30 km
    if (dk_km <= 60.0) return FLOW_RADIUS_MID_M;
    return FLOW_RADIUS_RURAL_M;
}

// How far to lean the query circles ahead, 0..1 (see AHEAD_MIN_KMH).
static double ahead_fraction(const traffic_focus_t& f) {
    if (!f.has_heading && f.n_route < 2) return 0.0;
    double s = (f.speed_kmh - AHEAD_MIN_KMH) / (AHEAD_FULL_KMH - AHEAD_MIN_KMH);
    return s < 0.0 ? 0.0 : s > 1.0 ? 1.0 : s;
}

static std::vector<double> g_route_lat, g_route_lon;
static int    g_route_version = 0;   // bumped when the route geometry changes
static double g_route_dest_lat = 0.0, g_route_dest_lon = 0.0;
static long   g_route_attempt_ms = 0;
static bool   g_route_attempted = false;

// True if the cached road route still is the head unit's route: same
// destination, and the car and every route point ahead lie on it.
static bool route_cache_fits(const traffic_focus_t& f) {
    int n = (int) g_route_lat.size();
    if (n < 2 || f.n_locs < 1) return false;
    const focus_loc_t& dest = f.locs[f.n_locs - 1];
    if (geo_dist_km(dest.lat, dest.lon, g_route_dest_lat, g_route_dest_lon) > 0.3) return false;
    if (focus_polyline_dist_km(&g_route_lat[0], &g_route_lon[0], n, f.lat, f.lon, NULL) >
        ROUTE_MATCH_KM) return false;
    for (int i = focus_first_loc_ahead(&f); i < f.n_locs; ++i)
        if (focus_polyline_dist_km(&g_route_lat[0], &g_route_lon[0], n, f.locs[i].lat,
                                   f.locs[i].lon, NULL) > ROUTE_MATCH_KM) return false;
    return true;
}


// Swap the chord route in f for road geometry (cached HERE route, or a new
// routing request). Returns how the route was obtained, for the log.
static const char* refine_route(traffic_focus_t& f) {
    if (f.n_route < 2) return "none";
    const char* how = "road, cached";
    if (!route_cache_fits(f)) {
        long now = mono_ms();
        if (g_route_attempted && now - g_route_attempt_ms < ROUTE_RETRY_S * 1000L)
            return "chords, routing retry pending";
        g_route_attempted = true;
        g_route_attempt_ms = now;
        // The corridors follow g_route_version: bump it only when the geometry
        // really changes (new road route, road -> chords, or a new
        // destination), so repeated routing failures don't refetch them.
        const focus_loc_t& dest = f.locs[f.n_locs - 1];
        bool changed = !g_route_lat.empty() ||
                       geo_dist_km(dest.lat, dest.lon, g_route_dest_lat, g_route_dest_lon) > 0.3;
        g_route_dest_lat = dest.lat;
        g_route_dest_lon = dest.lon;
        g_route_lat.clear();
        g_route_lon.clear();
        // Waypoints: the car, the route points ahead (pass-through), the
        // destination — with the direction of travel where known.
        double wlat[FOCUS_LOC_MAX + 1], wlon[FOCUS_LOC_MAX + 1];
        int wc[FOCUS_LOC_MAX + 1], n = 1;
        wlat[0] = f.lat;
        wlon[0] = f.lon;
        wc[0] = f.has_heading ? (int) (f.heading + 0.5) : -1;
        for (int i = focus_first_loc_ahead(&f); i < f.n_locs; ++i) {
            if (geo_dist_km(wlat[n - 1], wlon[n - 1], f.locs[i].lat, f.locs[i].lon) < 0.05)
                continue;
            wlat[n] = f.locs[i].lat;
            wlon[n] = f.locs[i].lon;
            wc[n] = f.locs[i].bearing > 0 ? f.locs[i].bearing : -1;
            n++;
        }
        std::vector<double> rlat, rlon;
        int status = n >= 2 ? here_route(wlat, wlon, wc, n, g_here_key.c_str(), rlat, rlon) : 0;
        double road_km = status == 200 ? geo_polyline_km(&rlat[0], &rlon[0], (int) rlat.size()) : 0.0;
        double chord_km = geo_polyline_km(wlat, wlon, n);
        // A via snapped to the wrong carriageway or a parallel road shows up
        // as a detour; keep the chords then.
        if (status != 200 || road_km > 2.0 * chord_km + 10.0) {
            if (changed) g_route_version++;
            log_msg("  routing failed (status=%d, %.1f km road vs %.1f km chords); using chords",
                 status, road_km, chord_km);
            return "chords, routing failed";
        }
        g_route_version++;
        g_route_lat.swap(rlat);
        g_route_lon.swap(rlon);
        log_msg("  routing: %d waypoints -> %.1f km road, %lu points (%ld ms)", n, road_km,
             (unsigned long) g_route_lat.size(), mono_ms() - now);
        how = "road, new";
    }
    focus_set_route(&f, &g_route_lat[0], &g_route_lon[0], (int) g_route_lat.size(), 1);
    return how;
}

// The route beyond the circle (clat, clon, r_km), up to max_km along it, as a
// corridor polyline. Returns the point count; 0 if the route stays inside.
static int route_beyond(const traffic_focus_t& f, double clat, double clon, double r_km,
                        double overlap_km, double max_km, double* lat, double* lon) {
    if (f.n_route < 2) return 0;
    double exit_km = focus_route_exit_km(&f, clat, clon, r_km);
    if (exit_km >= f.route_km || exit_km >= max_km) return 0;
    return focus_route_slice(&f, exit_km - overlap_km, max_km, f.route_is_road ? 0.1 : 0.0,
                             lat, lon, CORRIDOR_POINTS);
}

// FNV-1a over an incident's location and event, so the same incident from the
// circle and the corridor queries is recognised.
static unsigned long long incident_key(const here_incident_t& a) {
    const char* parts[4] = {a.olr, a.type, a.start_time, a.description};
    unsigned long long h = FNV64_INIT;
    for (int k = 0; k < 4; ++k) h = fnv1a64(h, parts[k], strlen(parts[k]) + 1);   // incl. NUL separator
    unsigned long long tmc = ((unsigned long long) a.tmc_loc << 8) ^ (a.tmc_dir << 4) ^ a.alertc_code;
    return h ^ (tmc * 0x9E3779B97F4A7C15ULL);
}

static unsigned long long flow_key(const here_flow_t& a) {
    return ((((unsigned long long) a.tmc_cc * 64 + a.tmc_ltn) * 2 + a.tmc_dir) << 16) |
           (unsigned long long) (a.tmc_loc & 0xFFFF);
}

// ── HERE result cache ───────────────────────────────────────────────────────
// The bundle polls every ~35 s while guiding (frequency-short) and every 2 min
// otherwise, and HERE bills every request: fetching on each poll cost ~200
// transactions per driving hour. HERE itself refreshes flow/incidents every
// 1-2 min, so the parsed results are kept here and each poll only re-ranks and
// re-encodes them for the car's current position. HERE is asked again when a
// pool is older than its TTL or the car has moved away from where it was
// fetched — never sooner than REFETCH_MIN_MS, so failures and stop-and-go
// speed changes (which move the ahead-shifted centre) can't hammer it. The
// route corridors change slowly (far ahead) and get the longest TTL.
static const long   INC_TTL_MS        = 240000;
static const long   FLOW_TTL_MS       = 180000;
static const long   CORRIDOR_TTL_MS   = 600000;
static const long   REFETCH_MIN_MS    = 60000;
static const double REFETCH_MOVE_FRAC = 0.25;   // wanted centre moved > 1/4 radius

struct HerePool {
    bool   tried, valid;
    long   tried_ms, at_ms;   // last attempt / last success (mono_ms)
    double lat, lon;          // circle centre (corridors: unused)
    int    radius_m;
    int    route_version;     // corridors: g_route_version they follow
    int    total;             // items HERE returned
    int    n;                 // items kept
    void*  items;             // here_incident_t[] / here_flow_t[]
};
static HerePool g_inc_circle, g_inc_route, g_flow_circle, g_flow_route;
static int g_flow_radius_m = FLOW_RADIUS_RURAL_M;   // from the incidents density

static long age_s(const HerePool& p, long now) { return p.valid ? (now - p.at_ms) / 1000 : -1; }

// May this pool be fetched again now (REFETCH_MIN_MS since the last attempt)?
static bool may_refetch(const HerePool& p, long now) {
    return !p.tried || now - p.tried_ms >= REFETCH_MIN_MS;
}

// Is the circle pool due: missing, expired, or the wanted centre moved?
static bool circle_due(const HerePool& p, double lat, double lon, int radius_m, long ttl, long now) {
    if (!may_refetch(p, now)) return false;
    if (!p.valid || now - p.at_ms >= ttl || p.radius_m != radius_m) return true;
    double move = REFETCH_MOVE_FRAC * radius_m / 1000.0;
    return geo_dist_km(p.lat, p.lon, lat, lon) > (move > 2.0 ? move : 2.0);
}

static bool corridor_due(const HerePool& p, int route_version, long now) {
    if (!may_refetch(p, now)) return false;
    return !p.valid || p.route_version != route_version || now - p.at_ms >= CORRIDOR_TTL_MS;
}

static void pool_set(HerePool& p, void* items, int n, int total, long now) {
    free(p.items);
    p.items = items;
    p.n = n;
    p.total = total;
    p.valid = true;
    p.at_ms = now;
}

// Usable for this poll: fetched, and not older than the stale-TPEG limit.
static bool pool_fresh(const HerePool& p, long now) {
    return p.valid && now - p.at_ms <= LAST_TPEG_MAX_AGE_S * 1000L;
}

static int fetch_incidents_circle(double lat, double lon, long now) {
    g_inc_circle.tried = true;
    g_inc_circle.tried_ms = now;
    std::string json;
    int status = 0;
    for (int attempt = 0; attempt < HERE_FETCH_ATTEMPTS; ++attempt) {
        status = here_fetch("incidents", lat, lon, HERE_RADIUS_M, g_here_key.c_str(), json);
        if (status == 200 && !json.empty()) break;
        if (attempt + 1 < HERE_FETCH_ATTEMPTS) {
            log_msg("  HERE incidents fetch attempt %d failed (status=%d); retrying",
                 attempt + 1, status);
            usleep(500000);   // 0.5s backoff before retry
        }
    }
    if (status != 200 || json.empty()) {
        log_msg("  HERE incidents fetch failed (status=%d, %lu bytes)",
             status, (unsigned long) json.size());
        return status ? status : -1;
    }
    here_incident_t* incs =
        (here_incident_t*) malloc(sizeof(here_incident_t) * HERE_INCIDENT_POOL);
    int count = 0;
    if (!incs) return -1;
    int rc = here_parse_incidents(json.data(), json.size(), incs, HERE_INCIDENT_POOL, &count);
    if (rc != 0) {
        log_msg("  HERE JSON parse error (rc=%d)", rc);
        free(incs);
        return -1;
    }
    int n = count < HERE_INCIDENT_POOL ? count : HERE_INCIDENT_POOL;
    g_flow_radius_m = pick_flow_radius(incs, n, lat, lon);
    pool_set(g_inc_circle, incs, n, count, now);
    g_inc_circle.lat = lat;
    g_inc_circle.lon = lon;
    g_inc_circle.radius_m = HERE_RADIUS_M;
    return 200;
}

static int fetch_incidents_corridor(const double* clat, const double* clon, int cn, bool road,
                                    int route_version, long now) {
    g_inc_route.tried = true;
    g_inc_route.tried_ms = now;
    std::string json;
    int status = here_fetch_corridor("incidents", clat, clon, cn,
                                     road ? INC_CORRIDOR_ROAD_M : INC_CORRIDOR_CHORD_M,
                                     g_here_key.c_str(), json);
    here_incident_t* incs = status == 200 ? (here_incident_t*) malloc(
        sizeof(here_incident_t) * HERE_INCIDENT_ROUTE_POOL) : NULL;
    int count = 0;
    if (!incs || here_parse_incidents(json.data(), json.size(), incs,
                                      HERE_INCIDENT_ROUTE_POOL, &count) != 0) {
        log_msg("  HERE incidents corridor failed (status=%d)", status);
        free(incs);
        return status ? status : -1;
    }
    pool_set(g_inc_route, incs, count < HERE_INCIDENT_ROUTE_POOL ? count : HERE_INCIDENT_ROUTE_POOL,
             count, now);
    g_inc_route.route_version = route_version;
    return 200;
}

// Parse a flow response and keep only TMC-located items (the only ones this
// unit can render), shrunk to fit.
static here_flow_t* parse_tmc_flows(const std::string& json, int max, int* n, int* total) {
    here_flow_t* flows = (here_flow_t*) malloc(sizeof(here_flow_t) * max);
    *n = *total = 0;
    if (!flows) return NULL;
    if (here_parse_flow(json.data(), json.size(), flows, max, total) != 0) {
        free(flows);
        return NULL;
    }
    int stored = *total < max ? *total : max;
    for (int i = 0; i < stored; ++i) {
        if (!flows[i].has_tmc) continue;
        if (*n != i) flows[*n] = flows[i];
        (*n)++;
    }
    here_flow_t* fit = (here_flow_t*) realloc(flows, sizeof(here_flow_t) * (*n ? *n : 1));
    return fit ? fit : flows;
}

static int fetch_flow_circle(double lat, double lon, int radius_m, long now) {
    g_flow_circle.tried = true;
    g_flow_circle.tried_ms = now;
    std::string json;
    int status = here_fetch("flow", lat, lon, radius_m, g_here_key.c_str(), json);
    int n = 0, total = 0;
    here_flow_t* flows = status == 200 ? parse_tmc_flows(json, HERE_MAX_FLOW, &n, &total) : NULL;
    if (!flows) {
        log_msg("  HERE flow fetch failed (status=%d)", status);
        return status ? status : -1;
    }
    pool_set(g_flow_circle, flows, n, total, now);
    g_flow_circle.lat = lat;
    g_flow_circle.lon = lon;
    g_flow_circle.radius_m = radius_m;
    return 200;
}

static int fetch_flow_corridor(const double* clat, const double* clon, int cn, bool road,
                               int route_version, long now) {
    g_flow_route.tried = true;
    g_flow_route.tried_ms = now;
    std::string json;
    int status = here_fetch_corridor("flow", clat, clon, cn,
                                     road ? FLOW_CORRIDOR_ROAD_M : FLOW_CORRIDOR_CHORD_M,
                                     g_here_key.c_str(), json);
    int n = 0, total = 0;
    here_flow_t* flows = status == 200 ? parse_tmc_flows(json, HERE_MAX_FLOW_ROUTE, &n, &total) : NULL;
    if (!flows) {
        log_msg("  HERE flow corridor failed (status=%d)", status);
        return status ? status : -1;
    }
    pool_set(g_flow_route, flows, n, total, now);
    g_flow_route.route_version = route_version;
    return 200;
}

// Encode a TPEG stream for the focus from the cached HERE pools, refreshing
// whichever are due (see HerePool). Returns true and fills `out` on success;
// false => caller falls back to the last stream / empty.
static bool build_tpeg_response(traffic_focus_t& f, std::string& out) {
    long t0 = mono_ms();
    const char* route_how = refine_route(f);
    double ahead = ahead_fraction(f);
    bool guided = f.n_route >= 2;
    log_msg("  focus: car %.5f,%.5f, heading %s%.0f, %.0f km/h, guidance %s (%d points, route %.1f km, %s)",
         f.lat, f.lon, f.has_heading ? "" : "n/a ", f.heading, f.speed_kmh,
         f.guidance ? "on" : "off", f.n_locs, f.route_km, route_how);
    int fetched = 0;
    double clat[CORRIDOR_POINTS], clon[CORRIDOR_POINTS];

    // ── Incidents: the 50 km circle leaning ahead, then the route beyond it.
    double ilat, ilon;
    focus_point_ahead(&f, ahead * INC_AHEAD_MAX_KM, &ilat, &ilon);
    if (circle_due(g_inc_circle, ilat, ilon, HERE_RADIUS_M, INC_TTL_MS, t0)) {
        fetch_incidents_circle(ilat, ilon, t0);
        fetched++;
    }
    if (!pool_fresh(g_inc_circle, mono_ms())) { log_msg("  no incidents data"); return false; }
    if (guided && corridor_due(g_inc_route, g_route_version, mono_ms())) {
        int cn = route_beyond(f, g_inc_circle.lat, g_inc_circle.lon, HERE_RADIUS_M / 1000.0, 5.0,
                              INC_ROUTE_KM, clat, clon);
        if (cn >= 2) {
            fetch_incidents_corridor(clat, clon, cn, f.route_is_road != 0, g_route_version, mono_ms());
            fetched++;
        }
    }
    long inc_ms = mono_ms() - t0;

    // ── Flow: the adaptive circle leaning ahead, then the route beyond it.
    // Skipped if the incidents fetch already ran long, so a degraded link
    // doesn't stack a second multi-second stall onto this poll.
    int flow_radius_km = g_flow_radius_m / 1000;
    if (inc_ms >= FLOW_SKIP_AFTER_MS) {
        log_msg("  incidents fetch took %ld ms; not refreshing flow this poll", inc_ms);
    } else {
        double flat, flon;
        focus_point_ahead(&f, ahead * flow_radius_km * 0.5, &flat, &flon);
        if (circle_due(g_flow_circle, flat, flon, g_flow_radius_m, FLOW_TTL_MS, mono_ms())) {
            fetch_flow_circle(flat, flon, g_flow_radius_m, mono_ms());
            fetched++;
        }
        if (guided && g_flow_circle.valid && corridor_due(g_flow_route, g_route_version, mono_ms())) {
            int cn = route_beyond(f, g_flow_circle.lat, g_flow_circle.lon,
                                  g_flow_circle.radius_m / 1000.0, 2.0, FLOW_ROUTE_KM, clat, clon);
            if (cn >= 2) {
                fetch_flow_corridor(clat, clon, cn, f.route_is_road != 0, g_route_version, mono_ms());
                fetched++;
            }
        }
    }
    long now = mono_ms();

    // ── Incident candidates: the circle, plus corridor items it doesn't have
    // (the corridor only while it follows the current route).
    const here_incident_t* ci = (const here_incident_t*) g_inc_circle.items;
    std::vector<const here_incident_t*> cand;
    cand.reserve((size_t) g_inc_circle.n + HERE_INCIDENT_ROUTE_POOL);
    for (int i = 0; i < g_inc_circle.n; ++i) cand.push_back(&ci[i]);
    int inc_route_added = 0;
    if (guided && pool_fresh(g_inc_route, now) && g_inc_route.route_version == g_route_version) {
        std::vector<unsigned long long> keys((size_t) g_inc_circle.n);
        for (int i = 0; i < g_inc_circle.n; ++i) keys[(size_t) i] = incident_key(ci[i]);
        std::sort(keys.begin(), keys.end());
        const here_incident_t* ri = (const here_incident_t*) g_inc_route.items;
        for (int j = 0; j < g_inc_route.n; ++j) {
            if (std::binary_search(keys.begin(), keys.end(), incident_key(ri[j]))) continue;
            cand.push_back(&ri[j]);
            inc_route_added++;
        }
    }

    // Keep the most relevant HERE_MAX_INCIDENTS (ahead / on the route first)...
    int n_all = (int) cand.size();
    std::vector<std::pair<double, int> > rank((size_t) n_all);
    for (int i = 0; i < n_all; ++i)
        rank[(size_t) i] = std::make_pair(cand[(size_t) i]->has_coord
            ? focus_cost_km(&f, cand[(size_t) i]->lat, cand[(size_t) i]->lon) : 1e8, i);
    std::sort(rank.begin(), rank.end());
    int n_sel = n_all < HERE_MAX_INCIDENTS ? n_all : HERE_MAX_INCIDENTS;
    here_incident_t* sel = (here_incident_t*) malloc(sizeof(here_incident_t) * (n_sel ? n_sel : 1));
    if (!sel) return false;
    for (int i = 0; i < n_sel; ++i) sel[i] = *cand[(size_t) rank[(size_t) i].second];

    // ...and emit them nearest-first so the head unit's message list matches
    // native's distance ordering (the list follows the stream order).
    g_inc_ref_lat = f.lat;
    g_inc_ref_lon = f.lon;
    qsort(sel, (size_t) n_sel, sizeof(here_incident_t), inc_dist_cmp);

    tpeg_enc_t enc;
    if (tpeg_enc_init(&enc)) { free(sel); return false; }
    tpeg_enc_begin(&enc);
    // Stamp messages with real UTC time. The head unit's own clock reads ~1970
    // until it gets a GPS fix, which would make the stream look stale; web_now()
    // then uses the last HTTPS Date header, advanced by the time since (the
    // pools are cached, so that reply can be minutes old).
    unsigned int gen = (unsigned int) web_now();
    int written = 0;
    for (int i = 0; i < n_sel; ++i) {
        if (tpeg_enc_add_incident(&enc, gen, 1, &sel[i]) == 0) written++;
    }
    free(sel);

    // ── Flow: the circle plus corridor items it doesn't have, most relevant
    // first (the visible map, then the route, then ahead of the car).
    int flow_written = 0, flow_route_added = 0;
    if (pool_fresh(g_flow_circle, now)) {
        const here_flow_t* cf = (const here_flow_t*) g_flow_circle.items;
        std::vector<const here_flow_t*> items;
        items.reserve((size_t) g_flow_circle.n + HERE_MAX_FLOW_ROUTE);
        for (int i = 0; i < g_flow_circle.n; ++i) items.push_back(&cf[i]);
        if (guided && pool_fresh(g_flow_route, now) && g_flow_route.route_version == g_route_version) {
            std::vector<unsigned long long> keys((size_t) g_flow_circle.n);
            for (int i = 0; i < g_flow_circle.n; ++i) keys[(size_t) i] = flow_key(cf[i]);
            std::sort(keys.begin(), keys.end());
            const here_flow_t* rf = (const here_flow_t*) g_flow_route.items;
            for (int j = 0; j < g_flow_route.n; ++j) {
                if (std::binary_search(keys.begin(), keys.end(), flow_key(rf[j]))) continue;
                items.push_back(&rf[j]);
                flow_route_added++;
            }
        }
        if (!items.empty())
            flow_written = tpeg_enc_add_flow_items(&enc, gen, 1, &items[0], (int) items.size(), &f);
    }

    tpeg_enc_finish(&enc);

    bool ok = !enc.error && enc.len > 0;
    if (ok) out.assign((const char*) enc.buf, enc.len);

    log_msg("  HERE (%d fetched): incidents %d +%d route, %lds old -> %d emitted (%d w/OLR, "
         "cut-off %.1f); flow %d TMC +%d route (R %d km), %lds old -> %d msgs (%d chains, "
         "cut-off %.1f) -> %lu-byte TPEG (%ld ms)",
         fetched, g_inc_circle.total, inc_route_added, age_s(g_inc_circle, now), n_sel, written,
         n_sel ? rank[(size_t) n_sel - 1].first : 0.0, g_flow_circle.n, flow_route_added,
         g_flow_circle.radius_m / 1000, age_s(g_flow_circle, now), flow_written,
         enc.flow_chains, enc.flow_cost_cut, (unsigned long) enc.len, mono_ms() - t0);

    tpeg_enc_free(&enc);
    return ok;
}


// Persist the raw + inflated request for offline analysis / encoder work.
static void save_capture(int tid, const std::string& raw, const std::string& xml) {
    write_file(str_printf("/tmp/ot_req_%d.gz", tid), raw);
    if (!xml.empty()) write_file(str_printf("/tmp/ot_req_%d.xml", tid), xml);
}

// Persist the generated TPEG response so it can be diffed against the native
// service's decrypted stream (/tmp/traffic_data.N).
static void save_response(int tid, const unsigned char* tpeg, size_t len) {
    write_file(str_printf("/tmp/ot_resp_%d.tpg", tid).c_str(), tpeg, len);
}

static void handle_poi(int fd, const std::string& method, const std::string& target,
                       const std::string& headers, const std::string& body_start) {
    std::string xml;
    if (method == "POST") {
        std::string speex;
        net_set_timeouts(fd, RECV_TIMEOUT_S);
        if (!http_read_body(fd, headers, body_start, VOICE_MAX_BYTES, speex))
            log_msg("  VOICE: upload incomplete (%lu bytes)", (unsigned long) speex.size());
        xml = poi_voice_response(target, speex);
    } else {
        xml = poi_response(target);
    }
    net_send_all(fd, str_printf("HTTP/1.1 200 OK\r\nContent-Type: text/xml; charset=UTF-8\r\n"
                                "Content-Length: %lu\r\nConnection: close\r\n\r\n",
                                (unsigned long) xml.size()));
    net_send_all(fd, xml);
    log_msg("  -> 200 OK, %lu-byte POI XML", (unsigned long) xml.size());
}

// One request on an Audi connect relay port (see mbb_relay.h).
static void handle_relay_conn(int fd, int idx) {
    net_set_timeouts(fd, RECV_TIMEOUT_S);
    std::string method, target, headers, rest, body;
    if (!http_read_head(fd, method, target, headers, rest, 65536)) return;
    if (!http_read_body(fd, headers, rest, RELAY_MAX_BODY, body)) {
        log_msg("  MBB %s %s: request body incomplete", method.c_str(),
             target.substr(0, target.find('?')).c_str());
        return;
    }
    std::string line;
    std::string resp = mbb_relay(idx, g_relay_public, g_relay_ca, method, target, headers,
                                 body, line);
    net_send_all(fd, resp);
    log_msg("  %s", line.c_str());
}

// ── Handle one connection. ────────────────────────────────────────────────────
static void handle_conn(int fd) {
    net_set_timeouts(fd, RECV_TIMEOUT_S);
    std::string method, target, headers, rest;
    if (!http_read_head(fd, method, target, headers, rest, 65536)) return;

    if ((method == "GET" || method == "POST") && target.compare(0, 5, "/poi/") == 0) {
        log_msg("%s %s", method.c_str(), target.c_str());
        handle_poi(fd, method, target, headers, rest);
        return;
    }

    int tid = parse_tid(target);
    log_msg("%s %s (tid=%d)", method.c_str(), target.c_str(), tid);

    std::string body;
    http_read_body(fd, headers, rest, RELAY_MAX_BODY, body);

    // Inflate + log the request payload (null-key path => plain gzip(XML)).
    std::string req_xml;
    if (!body.empty()) {
        std::string xml;
        bool ok = gunzip(body, xml);
        if (ok && !xml.empty()) {
            log_msg("  request XML (%lu bytes gz -> %lu bytes):",
                 (unsigned long) body.size(), (unsigned long) xml.size());
            if (g_capture)
                save_capture(tid, body, xml);
            req_xml = xml;
        } else {
            log_msg("  request body not gzip (%lu bytes) — key may still be set",
                 (unsigned long) body.size());
            if (g_capture)
                save_capture(tid, body, std::string());
        }
    }

    // Build the response body. Null-key path => RAW TPEG (no gzip, no AES).
    // If we can read the head unit's position and have a HERE key, fetch live
    // incidents and encode them; otherwise fall back to the empty envelope.
    std::string tpeg;
    {
        MutexLock lock(g_traffic_mu);
        // DEBUG replay hook: if /tmp/replay.tpg exists, serve it verbatim. Lets us
        // feed the decoder a known-good native stream to isolate encoder vs. plumbing.
        if (read_file("/tmp/replay.tpg", tpeg, 1 << 20) && !tpeg.empty())
            log_msg("  REPLAY: serving /tmp/replay.tpg (%lu bytes)", (unsigned long) tpeg.size());
        traffic_focus_t focus;
        if (tpeg.empty() && !req_xml.empty() && focus_parse_request(req_xml.c_str(), &focus)) {
            build_tpeg_response(focus, tpeg);
        }
        // Serve the last good stream on a transient failure so the traffic overlay
        // doesn't blink out during a handover/tunnel/border crossing.
        if (!tpeg.empty()) {
            g_last_tpeg = tpeg;
            g_last_tpeg_time = time(NULL);
        } else if (!g_last_tpeg.empty() &&
                   (time(NULL) - g_last_tpeg_time) <= LAST_TPEG_MAX_AGE_S) {
            tpeg = g_last_tpeg;
            log_msg("  fetch failed; serving cached TPEG (%ld s old, %lu bytes)",
                 (long)(time(NULL) - g_last_tpeg_time),
                 (unsigned long) tpeg.size());
        }
    }
    const unsigned char* resp_body;
    int resp_body_len;
    if (!tpeg.empty()) {
        resp_body = (const unsigned char*) tpeg.data();
        resp_body_len = (int) tpeg.size();
    } else {
        resp_body = EMPTY_TPEG;
        resp_body_len = EMPTY_TPEG_LEN;
    }

    int resp_tid = (tid >= 0) ? tid + 1 : 1;

    char date[64];
    time_t now = time(NULL);
    struct tm tmv;
    gmtime_r(&now, &tmv);
    strftime(date, sizeof(date), "%a, %d %b %Y %H:%M:%S GMT", &tmv);

    char hdr[512];
    int hlen = snprintf(hdr, sizeof(hdr),
        "HTTP/1.1 200 OK\r\n"
        "Content-Type: application/octet-stream\r\n"
        "Content-Length: %d\r\n"
        "tid: %d\r\n"
        "frequency: %d\r\n"
        "frequency-short: %d\r\n"
        "Date: %s\r\n"
        "Connection: close\r\n"
        "\r\n",
        resp_body_len, resp_tid, FREQ_LONG_S, FREQ_SHORT_S, date);

    net_send_all(fd, hdr, (size_t) hlen);
    net_send_all(fd, (const char*) resp_body, (size_t) resp_body_len);
    if (g_capture && !tpeg.empty()) save_response(tid, resp_body, (size_t) resp_body_len);
    log_msg("  -> 200 OK, %d-byte TPEG, tid=%d", resp_body_len, resp_tid);
}

// ── Connection threads. ───────────────────────────────────────────────────────
// Every accepted connection is served on its own detached thread, so a slow
// app or relay request (news pictures, Google, VW) never holds up a traffic
// poll. State shared between requests is guarded where it lives: the traffic
// mutex above, and a mutex each in poi_service, google_auth, rhmi_news,
// rhmi_weather, https_client (server clock), tls_mbedtls (CA bundles), log.
// The deepest path (POI search -> HTTPS -> gunzip) needs ~70 KB of stack on
// ARM (-fstack-usage), mbedTLS included.
static const size_t CONN_STACK_BYTES = 256 * 1024;

// One listening port and its connections in flight. At `max` the port is left
// out of select(): new connections wait in its backlog.
struct Listener { int fd, relay_idx, max, active; };   // relay_idx -1 = traffic/POI
static const int        MAX_CONN_TRAFFIC = 4;          // traffic polls, POI searches
static const int        MAX_CONN_RELAY   = 6;          // per relay port (HMI fetches in parallel)
static pthread_mutex_t  g_conn_mu = PTHREAD_MUTEX_INITIALIZER;   // guards Listener::active

struct Conn { int fd; Listener* l; };

static void* conn_main(void* arg) {
    Conn* c = (Conn*) arg;
    if (c->l->relay_idx < 0) handle_conn(c->fd);
    else handle_relay_conn(c->fd, c->l->relay_idx);
    close(c->fd);
    {
        MutexLock lock(g_conn_mu);
        --c->l->active;
    }
    delete c;
    return NULL;
}

static void serve_conn(Listener* l, int fd) {
    Conn* c = new Conn;
    c->fd = fd;
    c->l = l;
    {
        MutexLock lock(g_conn_mu);
        ++l->active;
    }
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
    pthread_attr_setstacksize(&at, CONN_STACK_BYTES);
    pthread_t t;
    bool ok = pthread_create(&t, &at, conn_main, c) == 0;
    pthread_attr_destroy(&at);
    if (!ok) {
        log_msg("no thread for a connection; serving it in the accept loop");
        conn_main(c);
    }
}

// ── Self-test client: POST a synthetic gzip(getMessages) to host:port. ────────
static bool selftest_client(const char* host, int port) {
    const char* xml =
        "<?xml version='1.0' encoding='UTF-8'?>"
        "<getMessages version=\"1\"><sessionId>SELFTEST</sessionId>"
        "<locations><loc><order>0</order><lat>45.815</lat><lon>15.9819</lon>"
        "<country>HR</country></loc></locations>"
        "<heading>0</heading><roaming>false</roaming></getMessages>";

    std::string body;
    if (!gzip(xml, body)) {
        fprintf(stderr, "SELFTEST: gzip failed\n");
        return false;
    }

    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) { fprintf(stderr, "SELFTEST: socket: %s\n", strerror(errno)); return false; }
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons((unsigned short) port);
    addr.sin_addr.s_addr = inet_addr(host);
    if (connect(fd, (struct sockaddr*) &addr, sizeof(addr)) < 0) {
        fprintf(stderr, "SELFTEST: connect %s:%d: %s\n", host, port, strerror(errno));
        close(fd);
        return false;
    }

    char hdr[256];
    int hlen = snprintf(hdr, sizeof(hdr),
        "POST /traffic?tid=5 HTTP/1.1\r\n"
        "Host: %s:%d\r\n"
        "Content-Type: application/octet-stream\r\n"
        "Content-Length: %lu\r\n"
        "Connection: close\r\n"
        "\r\n",
        host, port, (unsigned long) body.size());
    if (!net_send_all(fd, hdr, (size_t) hlen) || !net_send_all(fd, body)) {
        fprintf(stderr, "SELFTEST: send failed\n");
        close(fd);
        return false;
    }

    // Read the whole response.
    std::string resp;
    char buf[2048];
    for (;;) {
        ssize_t r = recv(fd, buf, sizeof(buf), 0);
        if (r <= 0) break;
        resp.append(buf, (size_t) r);
    }
    close(fd);

    size_t he = resp.find("\r\n\r\n");
    std::string rhead = (he == std::string::npos) ? resp : resp.substr(0, he);
    std::string rbody = (he == std::string::npos) ? "" : resp.substr(he + 4);

    printf("SELFTEST: sent %lu-byte gzip request (%lu-byte XML) to %s:%d\n",
           (unsigned long) body.size(), (unsigned long) strlen(xml), host, port);
    printf("--- response headers ---\n%s\n", rhead.c_str());
    printf("--- response body (%lu bytes) ---\n", (unsigned long) rbody.size());
    size_t dump_n = rbody.size() < 64 ? rbody.size() : 64;
    for (size_t i = 0; i < dump_n; ++i)
        printf("%02x ", (unsigned char) rbody[i]);
    if (dump_n < rbody.size()) printf("... (+%lu more)",
                                      (unsigned long)(rbody.size() - dump_n));
    printf("\n");

    bool status_ok = (rhead.find("200") != std::string::npos);
    bool tid_ok    = (http_header(rhead.substr(rhead.find("\r\n") + 2), "tid") == "6");
    // A valid response is a TISA TPEG2 container (envelope magic ff 0f ..): either
    // the empty envelope (no traffic) or a populated stream. Both are acceptable.
    bool is_envelope = (rbody.size() >= (size_t) EMPTY_TPEG_LEN) &&
                       ((unsigned char) rbody[0] == 0xff &&
                        (unsigned char) rbody[1] == 0x0f);
    bool is_empty    = (rbody.size() == (size_t) EMPTY_TPEG_LEN) &&
                       (memcmp(rbody.data(), EMPTY_TPEG, EMPTY_TPEG_LEN) == 0);
    bool body_ok     = is_envelope;
    const char* body_kind = is_empty ? "OK(empty-envelope)"
                          : is_envelope ? "OK(populated-stream)" : "FAIL";
    printf("SELFTEST: status=%s tid=%s body=%s => %s\n",
           status_ok ? "OK" : "FAIL", tid_ok ? "OK(6)" : "FAIL",
           body_kind,
           (status_ok && tid_ok && body_ok) ? "PASS" : "FAIL");
    return status_ok && tid_ok && body_ok;
}

// One-shot dump mode: fetch HERE for a position (-D lat lon outfile) or for a
// captured getMessages request (-M request.xml outfile: heading, route), encode
// a TPEG stream, write it to a file and exit. Used to generate an "ours" stream
// on the head unit for direct comparison against the native /tmp/traffic_data.N.
static int dump_mode(traffic_focus_t& focus, const char* outfile) {
    if (g_here_key.empty()) {
        fprintf(stderr, "DUMP: no HERE key (use -k or $HERE_KEY)\n");
        return 1;
    }
    std::string tpeg;
    if (!build_tpeg_response(focus, tpeg) || tpeg.empty()) {
        fprintf(stderr, "DUMP: build_tpeg_response failed\n");
        return 1;
    }
    if (!write_file(outfile, tpeg)) { fprintf(stderr, "DUMP: cannot write %s\n", outfile); return 1; }
    printf("DUMP: wrote %lu-byte TPEG for %.5f,%.5f -> %s\n",
           (unsigned long) tpeg.size(), focus.lat, focus.lon, outfile);
    return 0;
}

int main(int argc, char** argv) {
    const char* bind_ip = "0.0.0.0";
    int port = 8099;
    const char* logfile = "/tmp/traffic_backend.log";
    bool logfile_explicit = false;
    const char* keyfile = "/mnt/app/armle/etc/here.key";
    bool selftest = false;
    bool dump = false;
    double dump_lat = 0, dump_lon = 0;
    const char* dump_out = "/tmp/ot_ours.tpg";
    const char* dump_request = NULL;
    const char* poi_target = NULL;
    const char* voice_file = NULL;
    const char* stt_keyfile = "/mnt/app/armle/etc/google_stt.key";

    for (int i = 1; i < argc; ++i) {
        if (!strcmp(argv[i], "-b") && i + 1 < argc) bind_ip = argv[++i];
        else if (!strcmp(argv[i], "-p") && i + 1 < argc) port = atoi(argv[++i]);
        else if (!strcmp(argv[i], "-l") && i + 1 < argc) { logfile = argv[++i]; logfile_explicit = true; }
        else if (!strcmp(argv[i], "-k") && i + 1 < argc) keyfile = argv[++i];
        else if (!strcmp(argv[i], "-g") && i + 1 < argc) stt_keyfile = argv[++i];
        else if (!strcmp(argv[i], "-V") && i + 1 < argc) voice_file = argv[++i];
        else if (!strcmp(argv[i], "-R") && i + 1 < argc) g_relay_public = argv[++i];
        else if (!strcmp(argv[i], "-C") && i + 1 < argc) g_relay_ca = argv[++i];
        else if (!strcmp(argv[i], "-W") && i + 1 < argc) weather_set_asset_dir(argv[++i]);
        else if (!strcmp(argv[i], "-T")) selftest = true;
        else if (!strcmp(argv[i], "-D") && i + 3 < argc) {
            dump = true;
            dump_lat = atof(argv[++i]);
            dump_lon = atof(argv[++i]);
            dump_out = argv[++i];
        }
        else if (!strcmp(argv[i], "-M") && i + 2 < argc) {
            dump = true;
            dump_request = argv[++i];
            dump_out = argv[++i];
        }
        else if (!strcmp(argv[i], "-S") && i + 1 < argc) poi_target = argv[++i];
    }

    if (read_file(keyfile, g_here_key, 4096)) g_here_key = trim(g_here_key);
    if (g_here_key.empty() && getenv("HERE_KEY")) g_here_key = getenv("HERE_KEY");
    google_auth_load(stt_keyfile, "GOOGLE_STT_KEY");

    signal(SIGPIPE, SIG_IGN);
    tls_init();

    if (dump) {
        traffic_focus_t focus;
        focus_init_position(&focus, dump_lat, dump_lon);
        if (dump_request) {
            std::string xml;
            if (!read_file(dump_request, xml, 1 << 20)) {
                fprintf(stderr, "DUMP: cannot open %s\n", dump_request);
                return 2;
            }
            if (!focus_parse_request(xml.c_str(), &focus)) {
                fprintf(stderr, "DUMP: no position in %s\n", dump_request);
                return 2;
            }
        }
        return dump_mode(focus, dump_out);
    }

    // One-shot POI mode (-S '/poi/poi_v2?key=..&lat=..&lon=..'): print the XML
    // the bundle would receive for that request URL and exit. With -V <file>
    // the file is the voice upload (Speex byte-header) for a POST.
    if (poi_target && strncmp(poi_target, "/mbb/", 5) == 0) {
        // One-shot local Audi connect app request (news / weather), e.g.
        // -S '/mbb/weather/v2/today?lat=50.08&lon=14.43&lan=cs_CZ'.
        std::string target = poi_target, ctype, body;
        size_t q = target.find('?');
        std::string path = target.substr(0, q), query = q == std::string::npos ? "" : target.substr(q + 1);
        int status = news_handle(path, query, ctype, body);
        if (!status) status = weather_handle(path, query, ctype, body);
        fprintf(stderr, "status %d, %s, %lu bytes\n", status, ctype.c_str(), (unsigned long) body.size());
        fwrite(body.data(), 1, body.size(), stdout);
        return status == 200 ? 0 : 1;
    }
    if (poi_target) {
        if (strncmp(poi_target, "/poi/", 5) != 0) {
            fprintf(stderr, "POI: target must start with /poi/ or /mbb/\n");
            return 2;
        }
        std::string xml;
        if (voice_file) {
            std::string speex;
            if (!read_file(voice_file, speex, VOICE_MAX_BYTES)) {
                fprintf(stderr, "POI: cannot open %s\n", voice_file);
                return 2;
            }
            xml = poi_voice_response(poi_target, speex);
        } else {
            xml = poi_response(poi_target);
        }
        fwrite(xml.data(), 1, xml.size(), stdout);
        fputc('\n', stdout);
        return xml.empty() ? 1 : 0;
    }

    // ── Self-test client mode (-T): exercise a running server over loopback. ──
    // Builds a synthetic gzip(getMessages XML) request identical in shape to the
    // one the online bundle sends, POSTs it, and validates the response. Runs on
    // the device itself, so it works even when the port is firewalled externally.
    if (selftest) {
        const char* host = strcmp(bind_ip, "0.0.0.0") ? bind_ip : "127.0.0.1";
        return selftest_client(host, port) ? 0 : 1;
    }

    // File logging goes to /tmp (RAM-backed shmem), so it's opt-in to avoid
    // filling RAM on a long drive. Enabled by an explicit -l, OT_LOG, or the
    // flag file /tmp/ot_log. Otherwise log_msg() falls through to stderr (which the
    // daemon sends to /dev/null), so nothing is written to /tmp.
    if (logfile_explicit || getenv("OT_LOG") || access("/tmp/ot_log", F_OK) == 0)
        log_open(logfile, LOG_MAX_BYTES);
    // Per-poll /tmp dumps are opt-in (bench only) so they can't fill shmem on a
    // long drive. Enable with OT_CAPTURE=1 or by creating /tmp/ot_capture.
    if (getenv("OT_CAPTURE") || access("/tmp/ot_capture", F_OK) == 0)
        g_capture = true;
    poi_set_capture(g_capture);

    Listener ls[1 + 8];
    int nls = 0;
    ls[nls].fd = net_listen(bind_ip, port, 8);
    if (ls[nls].fd < 0) return 1;
    ls[nls].relay_idx = -1;
    ls[nls].max = MAX_CONN_TRAFFIC;
    ls[nls++].active = 0;

    log_msg("traffic_backend listening on %s:%d (HERE key: %s, Google: %s)", bind_ip, port,
            g_here_key.empty() ? "MISSING — empty-TPEG only" : "loaded",
            google_auth_describe().empty() ? "MISSING — no POI/voice search, no place names"
                                           : google_auth_describe().c_str());


    // Audi connect relay ports, one per MBB host (index = MBB_UPSTREAMS index).
    for (int i = 0; i < MBB_UPSTREAM_COUNT && i < 8; ++i) {
        int fd = strcmp(g_relay_public, "none") ? net_listen(bind_ip, MBB_UPSTREAMS[i].port, 8) : -1;
        if (fd < 0) continue;
        log_msg("MBB relay :%d -> https://%s (as http://%s:%d, CA %s)", MBB_UPSTREAMS[i].port,
             MBB_UPSTREAMS[i].host, g_relay_public, MBB_UPSTREAMS[i].port, g_relay_ca);
        ls[nls].fd = fd;
        ls[nls].relay_idx = i;
        ls[nls].max = MAX_CONN_RELAY;
        ls[nls++].active = 0;
    }

    for (;;) {
        fd_set rset;
        FD_ZERO(&rset);
        int maxfd = -1;
        bool full = false;
        {
            MutexLock lock(g_conn_mu);
            for (int i = 0; i < nls; ++i) {
                if (ls[i].active >= ls[i].max) { full = true; continue; }
                FD_SET(ls[i].fd, &rset);
                if (ls[i].fd > maxfd) maxfd = ls[i].fd;
            }
        }
        // A port at its limit is looked at again when the timeout expires.
        struct timeval tv;
        tv.tv_sec = 0;
        tv.tv_usec = 200000;
        if (select(maxfd + 1, &rset, NULL, NULL, full ? &tv : NULL) < 0) {
            if (errno != EINTR) log_msg("select() failed: %s", strerror(errno));
            continue;
        }
        for (int i = 0; i < nls; ++i) {
            if (!FD_ISSET(ls[i].fd, &rset)) continue;
            struct sockaddr_in cli;
            socklen_t clen = sizeof(cli);
            int fd = accept(ls[i].fd, (struct sockaddr*) &cli, &clen);
            if (fd < 0) continue;
            if (ls[i].relay_idx < 0) log_msg("--- connection from %s ---", inet_ntoa(cli.sin_addr));
            serve_conn(&ls[i], fd);
        }
    }
    return 0;
}
