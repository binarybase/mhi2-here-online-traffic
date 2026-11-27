// poi_service.cpp — see poi_service.h.
#include "poi_service.h"
#include "google_auth.h"
#include "google_places.h"
#include "https_client.h"
#include "log.h"
#include "mutex_lock.h"
#include "poi_search.h"
#include "util.h"
#include "web_util.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>

// Hits per search (Places' per-request maximum). The HMI pages 10 at a time
// (index/num); later pages are cut from the cached reply, so one search costs
// one request.
static const int    POI_FETCH_LIMIT = 20;
static const long   POI_CACHE_S     = 300;
static const double POI_RADIUS_M    = 50000.0;   // Places' maximum circle
// <UsedService id=.. name=..>: the bundle maps the id (audi/google/...) to a
// numeric source; "audi" keeps it on a known value.
static const char*  POI_SOURCE_ID   = "audi";
static const char*  POI_SOURCE_NAME = "Google";
// Voice: the head unit's voice_encoder_app streams Speex wideband with a
// one-byte length per frame ("speex_byte"), which Speech-to-Text takes as-is
// (SPEEX_WITH_HEADER_BYTE, 16 kHz). The recognizer is reported as voiceId
// "google" (SOURCEID_GOOGLE).
static const char*  STT_HOST        = "speech.googleapis.com";
static const char*  POI_VOICE_ID    = "google";
static const char*  POI_VOICE_NAME  = "Google";
static const int    STT_MAX_ALTS    = 5;

static bool        g_capture = false;
// Guards the reply cache and the voice counter (requests arrive on their own
// threads; a search holds it while it fetches, so paging waits for the fetch).
static pthread_mutex_t g_poi_mu = PTHREAD_MUTEX_INITIALIZER;
static int         g_voice_seq = 0;
static std::string g_poi_sig;     // query of the cached reply (no credentials)
static std::string g_poi_json;
static long        g_poi_time = 0;

void poi_set_capture(bool on) { g_capture = on; }

// /poi/<service>?<urlParams> as sent by the patched PoiDownloadImpl (text,
// categories) or PoiVoiceDownloadImpl (voice): key, category, orderBy,
// lan ("cs_CZ;de_DE"), lat, lon (WGS84), num, index, radius, huregion, session.
struct PoiRequest {
    std::string service, key, lat, lon, lang;   // lang: "cs-CZ" (BCP 47)
    int sort_key, index, num;
};

static PoiRequest parse_poi_target(const std::string& target) {
    PoiRequest r;
    size_t q = target.find('?');
    r.service = target.substr(5, (q == std::string::npos ? target.size() : q) - 5);
    std::string query = (q == std::string::npos) ? "" : target.substr(q + 1);
    r.key = query_param(query, "key");
    r.lat = query_param(query, "lat");
    r.lon = query_param(query, "lon");
    r.sort_key = atoi(query_param(query, "orderBy").c_str());
    r.index = atoi(query_param(query, "index").c_str());
    r.num = atoi(query_param(query, "num").c_str());
    if (r.num <= 0 || r.num > POI_FETCH_LIMIT) r.num = 10;
    // "cs_CZ;de_DE" -> "cs-CZ" (first preference).
    std::string lan = query_param(query, "lan");
    r.lang = lan.substr(0, lan.find(';'));
    for (size_t i = 0; i < r.lang.size(); ++i) if (r.lang[i] == '_') r.lang[i] = '-';
    return r;
}

// Places nearby filter for each dynamic-POI service (PoiOnlineServiceImpl.
// dynamicServiceIDs); NULL => text search. Fuel must be the primary type
// (otherwise kiosks and shops at the station are listed too); parking and
// chargers come in several primary types.
static const char* places_filter_for(const std::string& service) {
    if (service == "fpi_v2" || service == "gasstations_v1")
        return "\"includedPrimaryTypes\":[\"gas_station\"]";
    if (service == "parkinfo_v1") return "\"includedTypes\":[\"parking\"]";
    if (service == "poi-echarge") return "\"includedTypes\":[\"electric_vehicle_charging_station\"]";
    return NULL;
}

// Text search (filter NULL) or category search around the request position
// into places[0..POI_FETCH_LIMIT) and *n. The last reply is cached so HMI
// paging and a voice search's follow-up pages (re-sent as a text search) cost
// no extra request. Returns the HTTP status (0 = no link / no credentials).
static int poi_search(const char* filter, const std::string& text, const PoiRequest& r,
                      poi_place_t* places, int* n) {
    double lat = atof(r.lat.c_str()), lon = atof(r.lon.c_str());
    std::string sig = std::string(filter ? filter : "") + "|" + r.lat + "," + r.lon + "|" +
                      r.lang + "|" + text;
    char err[160];
    *n = 0;
    MutexLock lock(g_poi_mu);
    if (sig != g_poi_sig || g_poi_json.empty() || mono_s() - g_poi_time > POI_CACHE_S) {
        std::string json;
        int status = filter
            ? places_search_nearby(filter, lat, lon, POI_RADIUS_M, POI_FETCH_LIMIT, r.lang,
                                   POI_PLACES_FIELDS, json)
            : places_search_text(text, lat, lon, POI_RADIUS_M, POI_FETCH_LIMIT, r.lang,
                                 POI_PLACES_FIELDS, json);
        if (status != 200) {
            if (poi_parse_google_places(json.data(), json.size(), lat, lon, NULL, 0, err,
                                        sizeof(err)) != -2)
                err[0] = '\0';
            log_msg("  POI %s '%s': Places HTTP %d %s", r.service.c_str(), text.c_str(), status, err);
            return status;
        }
        g_poi_sig = sig;
        g_poi_json.swap(json);
        g_poi_time = mono_s();
    }
    *n = poi_parse_google_places(g_poi_json.data(), g_poi_json.size(), lat, lon, places,
                                 POI_FETCH_LIMIT, err, sizeof(err));
    if (*n < 0) *n = 0;
    return 200;
}

static std::string render_poi(const poi_reply_t& reply, const poi_place_t* places, int n,
                              int index, int num) {
    size_t len = 0;
    char* xml = poi_render_xml(&reply, places, n, index, num, &len);
    std::string out = xml ? std::string(xml, len) : std::string();
    free(xml);
    return out;
}

static void poi_reply_init(poi_reply_t& reply, const PoiRequest& r) {
    memset(&reply, 0, sizeof(reply));
    reply.sort_key = r.sort_key;
    reply.source_id = POI_SOURCE_ID;
    reply.source_name = POI_SOURCE_NAME;
}

// Search + XML for the request (text = "" for a category search). On a failed
// search the XML carries the bundle's error status; for voice, no hits are an
// error too (VOICE_NO_RESULTS).
static std::string search_reply(poi_reply_t& reply, const PoiRequest& r, const char* filter,
                                const std::string& text, bool voice) {
    poi_place_t places[POI_FETCH_LIMIT];
    int n = 0;
    int status = poi_search(filter, text, r, places, &n);
    char desc[48];
    if (status != 200) {
        snprintf(desc, sizeof(desc), "Places search failed (HTTP %d)", status);
        reply.error_code = status == 0 ? POI_STATUS_CONNECTION_REJECTED : POI_STATUS_UNKNOWN_ERROR;
        reply.error_desc = desc;
        return render_poi(reply, NULL, 0, 0, 0);
    }
    if (voice && n == 0) {
        reply.error_code = POI_STATUS_VOICE_NO_RESULTS;
        reply.error_desc = "no results";
        return render_poi(reply, NULL, 0, 0, 0);
    }
    log_msg("  POI %s '%s' at %s,%s lang=%s -> %d hits, serving %d..%d", r.service.c_str(),
            text.c_str(), r.lat.c_str(), r.lon.c_str(), r.lang.c_str(), n, r.index,
            r.index + r.num - 1);
    return render_poi(reply, places, n, r.index, r.num);
}

std::string poi_response(const std::string& target) {
    PoiRequest r = parse_poi_target(target);
    const char* filter = places_filter_for(r.service);
    poi_reply_t reply;
    poi_reply_init(reply, r);
    reply.search_key = filter ? "" : r.key.c_str();
    if ((!filter && r.key.empty()) || r.lat.empty() || r.lon.empty()) {
        log_msg("  POI %s: missing key/position -> empty list", r.service.c_str());
        return render_poi(reply, NULL, 0, 0, 0);
    }
    return search_reply(reply, r, filter, filter ? "" : r.key, false);
}

static void capture(int seq, const char* ext, const std::string& data) {
    if (!g_capture) return;
    write_file(str_printf("/tmp/poi_voice_%d.%s", seq, ext), data);
}

// The transcript goes back as <searchKey> (the bundle re-sends it as a text
// search for later pages) plus every alternative as <VoiceRecognitionResult>.
std::string poi_voice_response(const std::string& target, const std::string& speex) {
    PoiRequest r = parse_poi_target(target);
    poi_reply_t reply;
    poi_reply_init(reply, r);
    reply.voice_id = POI_VOICE_ID;
    reply.voice_name = POI_VOICE_NAME;

    int seq;
    {
        MutexLock lock(g_poi_mu);
        seq = ++g_voice_seq;
    }
    capture(seq, "spx", speex);
    if (speex.empty()) {
        log_msg("  VOICE: empty upload -> recognition failed");
        reply.error_code = POI_STATUS_VOICE_RECOGNITION_FAIL;
        reply.error_desc = "no audio";
        return render_poi(reply, NULL, 0, 0, 0);
    }

    // voice_encoder_app's "OGG header" mode -> the byte-header framing Google takes.
    std::string audio(speex.size(), '\0');
    size_t olen = poi_ogg_to_speex_byte((const unsigned char*) speex.data(), speex.size(),
                                        (unsigned char*) &audio[0]);
    const char* framing = olen > 0 ? "ogg->speex_byte" : "speex_byte";
    if (olen > 0) audio.resize(olen);
    else audio = speex;

    std::string lang = r.lang.empty() ? "de-DE" : r.lang;
    std::string b64(audio.size() * 4 / 3 + 8, '\0');
    b64.resize(b64_encode((const unsigned char*) audio.data(), audio.size(), &b64[0], b64.size(), 0));
    std::string body = str_printf("{\"config\":{\"encoding\":\"SPEEX_WITH_HEADER_BYTE\","
                                  "\"sampleRateHertz\":16000,\"languageCode\":\"%s\","
                                  "\"maxAlternatives\":%d},\"audio\":{\"content\":\"",
                                  json_escape(lang).c_str(), STT_MAX_ALTS) + b64 + "\"}}";
    std::string json;
    int status = 0;
    for (int attempt = 0; attempt < 2; ++attempt) {
        std::string auth, aerr;
        if (!google_auth_header(auth, aerr)) {
            log_msg("  VOICE: Google credentials: %s -> recognition failed", aerr.c_str());
            reply.error_code = POI_STATUS_VOICE_RECOGNITION_FAIL;
            reply.error_desc = "speech-to-text not authorized";
            return render_poi(reply, NULL, 0, 0, 0);
        }
        status = https_post(STT_HOST, "/v1/speech:recognize", "application/json", body, json,
                            auth.c_str());
        if (status != 401) break;
        google_auth_invalidate();      // token revoked/expired early: mint once more
    }
    capture(seq, "json", json);

    poi_voice_alt_t alts[STT_MAX_ALTS];
    char err[160];
    int n_alts = json.empty() ? -1 : poi_parse_google_stt(json.data(), json.size(), alts,
                                                           STT_MAX_ALTS, err, sizeof(err));
    log_msg("  VOICE #%d: %lu bytes %s, lang=%s -> STT HTTP %d, %d alternative(s)%s%s", seq,
            (unsigned long) audio.size(), framing, lang.c_str(), status, n_alts,
            n_alts > 0 ? ", top: " : "", n_alts > 0 ? alts[0].text : "");
    if (n_alts < 0 || status != 200) {
        if (n_alts == -2) log_msg("  VOICE: Google error: %s", err);
        reply.error_code = POI_STATUS_VOICE_RECOGNITION_FAIL;
        reply.error_desc = n_alts == -2 ? err : "speech-to-text request failed";
        return render_poi(reply, NULL, 0, 0, 0);
    }
    if (n_alts == 0) {
        reply.error_code = POI_STATUS_VOICE_NOT_RECOGNIZED;
        reply.error_desc = "speech not recognized";
        return render_poi(reply, NULL, 0, 0, 0);
    }
    reply.search_key = alts[0].text;
    reply.alts = alts;
    reply.n_alts = n_alts;
    return search_reply(reply, r, NULL, alts[0].text, true);
}
