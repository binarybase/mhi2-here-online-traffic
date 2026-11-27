// here_fetch.h — HERE requests (the backend uses HERE for traffic only):
// Traffic API v7 flow/incidents in a circle or route corridor, and Routing v8
// for the guidance route's road geometry. Bodies come back decoded (JSON).
#pragma once

#include <string>
#include <vector>

// /v7/<endpoint> ("incidents" or "flow") for a circle of radius_m around
// lat/lon, with TMC + OpenLR location references. Returns the HTTP status
// (200 on success), 0 on connection/TLS failure. The key is never logged.
int here_fetch(const char* endpoint, double lat, double lon, int radius_m,
               const char* api_key, std::string& out);

// Same for a corridor: the polyline lat/lon[0..n) (<= 300 points) widened by
// radius_m (HERE allows <= 5000 m; tested to ~530 km length).
int here_fetch_corridor(const char* endpoint, const double* lat, const double* lon, int n,
                        int radius_m, const char* api_key, std::string& out);

// HERE Routing v8 car route through lat/lon[0..n): origin, pass-through vias,
// destination. course[i] = direction of travel there (deg), or -1 for none.
// The road geometry of all sections is appended to rlat/rlon. Returns the HTTP
// status (200 with >= 2 points on success), 0 on connection/TLS failure.
int here_route(const double* lat, const double* lon, const int* course, int n,
               const char* api_key, std::vector<double>& rlat, std::vector<double>& rlon);
