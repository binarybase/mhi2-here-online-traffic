// mbb_local.h — Audi connect without VW: the relay ports answer everything
// themselves ("local MBB").
//
// While /mnt/persist/mbb_local exists (checked per request) the relay never
// contacts VW. The Audi connect core's own requests are answered here:
//
//   GET/PUT /mbb/vehicles/v1/...   service list (the core GETs it, PUTs its
//                                  inventory on 404; we answer 200 to both)
//   GET     /mbb/services/v1/...   the same service list
//
// The generated list carries every service the car's own 2026 list had (minus
// the OTA/update ones), each with an activated licence until 2116 and its URL
// on this relay. Everything else is served from MBB_LOCAL_DIR when a file
// exists there:
//
//   app_list.xml             answer to /mbb/applist/v2/... ("{RELAY}" in the
//                            file becomes http://<public host>:8101)
//   pic/<name>               /mbb/applist/v2//pic/<name>
//   www/<request path>       any other GET; a path ending in '/' maps to
//                            www/<path>index
//
// Requests nothing answers get a 404 and a "LOCAL-MISS" log line, so a trace
// lists what is left to implement. The news/weather data paths (rhmi_news.cpp,
// rhmi_weather.cpp, own flags) are answered before this module.
//
// The PUT inventory body (VIN, part numbers) is kept in /tmp/mbb_inventory.xml
// (RAM) for inspection only.
#pragma once

#include <string>

#define MBB_LOCAL_FLAG "/mnt/persist/mbb_local"
#define MBB_LOCAL_DIR  "/mnt/app/armle/etc/mbb"

bool mbb_local_enabled();

// Complete HTTP response for a request on relay port index idx (MBB_UPSTREAMS).
// files_dir: MBB_LOCAL_DIR on the car; tests pass their own.
std::string mbb_local(int idx, const char* public_host, const char* files_dir,
                      const std::string& method, const std::string& target,
                      const std::string& headers, const std::string& body,
                      std::string& log_line);

// <license> element: id 0, activated 2017 until 2116.
extern const char* const MBB_ACTIVE_LICENSE;

// One <service> element of the local catalogue (URL on the relay, licence
// activated), or "" for an id the catalogue lacks.
std::string mbb_local_service(const char* id, const char* public_host);

// Exposed for host tests.
std::string mbb_local_service_list(const char* public_host);
