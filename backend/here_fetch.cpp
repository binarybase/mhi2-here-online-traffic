// here_fetch.cpp — see here_fetch.h.
#include "here_fetch.h"
#include "https_client.h"
#include "json_util.h"
#include "traffic_focus.h"

#include <cstdio>

static const char* TRAFFIC_HOST = "data.traffic.hereapi.com";
static const char* ROUTER_HOST  = "router.hereapi.com";

int here_fetch(const char* endpoint, double lat, double lon, int radius_m,
               const char* api_key, std::string& out) {
    char path[512];
    snprintf(path, sizeof(path),
             "/v7/%s?in=circle:%.5f,%.5f;r=%d&locationReferencing=tmc,olr&apiKey=%s",
             endpoint, lat, lon, radius_m, api_key);
    return https_get(TRAFFIC_HOST, path, out);
}

int here_fetch_corridor(const char* endpoint, const double* lat, const double* lon, int n,
                        int radius_m, const char* api_key, std::string& out) {
    std::string poly(16 + 24 * (size_t) n, '\0');
    size_t plen = flexpolyline_encode(lat, lon, n, &poly[0], poly.size());
    if (n < 2 || !plen) return 0;
    poly.resize(plen);
    char tail[96];
    snprintf(tail, sizeof(tail), ";r=%d&locationReferencing=tmc,olr&apiKey=", radius_m);
    std::string path = std::string("/v7/") + endpoint + "?in=corridor:" + poly + tail + api_key;
    return https_get(TRAFFIC_HOST, path.c_str(), out);
}

int here_route(const double* lat, const double* lon, const int* course, int n,
               const char* api_key, std::vector<double>& rlat, std::vector<double>& rlon) {
    if (n < 2) return 0;
    std::string path = "/v8/routes?transportMode=car&return=polyline";
    for (int i = 0; i < n; ++i) {
        char wp[96];
        const char* key = i == 0 ? "origin" : i == n - 1 ? "destination" : "via";
        snprintf(wp, sizeof(wp), "&%s=%.6f,%.6f", key, lat[i], lon[i]);
        path += wp;
        if (course[i] >= 0) {
            snprintf(wp, sizeof(wp), ";course=%d", course[i] % 360);
            path += wp;
        }
        if (i > 0 && i < n - 1) path += "!passThrough=true";
    }
    path += std::string("&apiKey=") + api_key;
    std::string body;
    int status = https_get(ROUTER_HOST, path.c_str(), body);
    JsonDoc j;
    if (status != 200 || !j.parse(body)) return status;
    // routes[0].sections[].polyline (only the first route is requested).
    size_t start = rlat.size();
    int sections = j.get(j.at(j.get(0, "routes"), 0), "sections");
    for (int s = 0; j.at(sections, s) >= 0; ++s) {
        std::string poly = j.str(j.get(j.at(sections, s), "polyline"));
        int total = flexpolyline_decode(poly.data(), poly.size(), NULL, NULL, 0);
        if (total <= 0) continue;
        size_t at = rlat.size();
        rlat.resize(at + (size_t) total);
        rlon.resize(at + (size_t) total);
        flexpolyline_decode(poly.data(), poly.size(), &rlat[at], &rlon[at], total);
    }
    return rlat.size() - start >= 2 ? 200 : 0;
}
