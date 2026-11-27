// mbb_relay.h — TLS-upgrading relay for Audi connect (VW "MBB" backend).
//
// The head unit's J9 JSSE 1.0 only speaks TLS 1.0 (its best suite is
// TLS_RSA_WITH_AES_128_CBC_SHA). VW's MBB hosts now refuse TLS 1.0, so the
// core cannot fetch the service list ("Could not get the serviceList ...
// ERRORCODE_CONNECTIVITY_ERROR") and the Audi connect menu shows every service
// (weather, news, fuel prices, ...) as unavailable. The services themselves
// are still up and still answer the head unit's Digest challenge.
//
// The backend listens on one plain-HTTP port per MBB host and forwards each
// request unchanged (method, path, Digest Authorization, cookies) over TLS 1.2,
// verifying VW's chain against the head unit's own CA bundle. Digest survives
// the hop because it covers method + request-URI, not the host — which is also
// why each host gets its own port instead of a path prefix. Absolute URLs to
// the MBB hosts in text responses (the service list) are rewritten to the
// relay, so the services the list points to come back through it as well.
//
// Local apps: while /mnt/persist/mbb_news_cz or /mnt/persist/mbb_weather_cz
// exists, the news / weather data requests are answered by rhmi_news.cpp /
// rhmi_weather.cpp (Czech sources) instead of Audi; their templates still
// come from Audi through the relay.
//
// Without VW: while /mnt/persist/mbb_local exists, nothing is forwarded and
// mbb_local.cpp answers the core (service list) and serves local files
// (see mbb_local.h).
//
// Debug: while /tmp/mbb_capture exists, relayed text replies are saved as
// /tmp/mbb_cap_<n>.txt with an index in /tmp/mbb_cap_index.txt.
//
// Enabled by /mnt/ols/core_services/backend.json (a corepath override of the
// core bundle's META-INF/config/backend.json) pointing the Live profile's
// ServiceList / VehicleRegistration at the first relay port.
#pragma once

#include <string>

struct MbbUpstream {
    int port;              // relay listen port on the head unit
    const char* host;      // VW MBB host it forwards to (HTTPS, 443)
};

extern const MbbUpstream MBB_UPSTREAMS[];
extern const int MBB_UPSTREAM_COUNT;

// Forward one request received on relay port MBB_UPSTREAMS[idx].port and
// return the complete HTTP response for the head unit. public_host is the
// address the head unit reaches the relay on (e.g. "10.173.189.1"); ca_bundle
// the PEM bundle VW's certificate is verified against. log_line gets a
// one-line summary (never credentials).
std::string mbb_relay(int idx, const char* public_host, const char* ca_bundle,
                      const std::string& method, const std::string& target,
                      const std::string& headers, const std::string& body,
                      std::string& log_line);

// While this flag exists the relay and the local service list carry the
// licensed satellitemaps_v1 service (Google Earth map view).
#define SATELLITE_FLAG "/mnt/persist/ge_bridge"

// Exposed for host tests.
// Rewrite https://<MBB host> (any case) to http://<public_host>:<relay port>.
std::string mbb_rewrite_urls(const std::string& text, const char* public_host);
// Service list with satellitemaps_v1 (Google Earth) added, licence activated,
// unless it is already there (used while SATELLITE_FLAG exists).
std::string mbb_add_satellite(const std::string& list, const char* public_host, int port);
// Service list with every licence reported activated until 2116, and the
// services the backend answers itself (traffic, POI, news, weather) put back
// with an activated licence if VW dropped them or their licence. Other bodies
// are returned unchanged.
std::string mbb_fix_licences(const std::string& list, const char* public_host);
// Head-unit request header block -> header lines to send upstream.
std::string mbb_request_headers(const std::string& headers);
// Upstream response header block -> header lines for the head unit.
std::string mbb_response_headers(const std::string& headers, const char* public_host);
