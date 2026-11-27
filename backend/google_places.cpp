// google_places.cpp — see google_places.h.
#include "google_places.h"
#include "google_auth.h"
#include "https_client.h"
#include "log.h"
#include "poi_search.h"
#include "web_util.h"

static const char* PLACES_HOST = "places.googleapis.com";

// POST /v1/places:<method> with the field mask; one retry with a fresh token
// after a 401.
static int places_post(const char* method, const char* fields, const std::string& body,
                       std::string& json) {
    int status = 0;
    for (int attempt = 0; attempt < 2; ++attempt) {
        std::string auth, err;
        if (!google_auth_header(auth, err)) {
            log_msg("  Places: Google credentials: %s", err.c_str());
            return 0;
        }
        std::string headers = std::string("X-Goog-FieldMask: ") + fields + "\r\n" + auth;
        status = https_post(PLACES_HOST, (std::string("/v1/places:") + method).c_str(),
                            "application/json", body, json, headers.c_str());
        if (status != 401) break;
        google_auth_invalidate();
    }
    return status;
}

static std::string circle(double lat, double lon, double radius_m) {
    return str_printf("{\"circle\":{\"center\":{\"latitude\":%.6f,\"longitude\":%.6f},"
                      "\"radius\":%.1f}}", lat, lon, radius_m);
}

static std::string language(const std::string& lang) {
    return lang.empty() ? "" : ",\"languageCode\":\"" + json_escape(lang) + "\"";
}

int places_search_text(const std::string& text, double lat, double lon, double radius_m,
                       int max, const std::string& lang, const char* fields, std::string& json) {
    std::string body = "{\"textQuery\":\"" + json_escape(text) + "\"" +
                       str_printf(",\"pageSize\":%d", max) + language(lang) +
                       ",\"locationBias\":" + circle(lat, lon, radius_m) + "}";
    return places_post("searchText", fields, body, json);
}

int places_search_nearby(const char* filter, double lat, double lon, double radius_m,
                         int max, const std::string& lang, const char* fields, std::string& json) {
    std::string body = std::string("{") + (filter ? std::string(filter) + "," : "") +
                       "\"rankPreference\":\"DISTANCE\"" + str_printf(",\"maxResultCount\":%d", max) +
                       language(lang) + ",\"locationRestriction\":" + circle(lat, lon, radius_m) + "}";
    return places_post("searchNearby", fields, body, json);
}

std::string places_area_name(double lat, double lon) {
    std::string json;
    int status = places_search_nearby(NULL, lat, lon, 2000.0, 5, "cs", "places.addressComponents", json);
    char name[64];
    if (status != 200 || !poi_parse_google_area(json.data(), json.size(), name, sizeof(name))) {
        log_msg("  Places area name: HTTP %d", status);
        return std::string();
    }
    return name;
}
