/*
 * poi_search.h — online POI search ("Google search" in the MMI) backed by
 * Google Places (New) (google_places.h).
 *
 * The head unit's service.dsi.poi bundle (patched by PatchPoiSearch) sends
 *   GET /poi/<service>?key=..&lat=..&lon=..&num=..&index=..&lan=..&category=..
 * and parses the reply with its NanoXML-based XmlManagerNanoParser. This module
 * turns a Google places:searchText / places:searchNearby response into that XML:
 *
 *   <POIOnlineSearchResult>
 *     <Query><searchKey/><sortKey/>
 *       <UsedServices><UsedService id=".." name=".." voiceId=".." voiceName=".."/>
 *       </UsedServices></Query>
 *     <VoiceRecognitionResults>                                    (voice only)
 *       <VoiceRecognitionResult conf="0.93">text</VoiceRecognitionResult>...
 *     </VoiceRecognitionResults>
 *     <PoiResults totalCount="N">
 *       <PoiResult><name/><description/>
 *         <Position><lat/><lon/></Position>
 *         <Address><street/><zip/><city/><region/><country/><phone/><url/></Address>
 *       </PoiResult>...
 *     </PoiResults>
 *     <ErrorStatus><errorCode/><errorDescription/></ErrorStatus>   (errors only)
 *   </POIOnlineSearchResult>
 *
 * Voice search (POST /poi/poivoice_v1, Speex wideband with a one-byte frame
 * header) is transcribed by Google Speech-to-Text; poi_parse_google_stt reads
 * its reply and the top transcript becomes the searchKey + Places query.
 *
 * Pure C99, one token buffer + one growable output buffer; QNX 6.5 / gcc 4.x.
 */
#ifndef POI_SEARCH_H
#define POI_SEARCH_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define POI_TEXT_MAX  128
#define POI_SHORT_MAX  64
#define POI_URL_MAX   192

/* One search hit, already JSON-unescaped (UTF-8). */
typedef struct {
    char   title[POI_TEXT_MAX];
    char   category[POI_SHORT_MAX + 32];  /* primary category name          */
    char   street[POI_TEXT_MAX];          /* street + house number          */
    char   postal[16];
    char   city[POI_SHORT_MAX];
    char   region[POI_SHORT_MAX];         /* administrative_area_level_1    */
    char   country[POI_SHORT_MAX];
    char   phone[40];
    char   www[POI_URL_MAX];
    double lat, lon;                      /* access point if any, else position */
    int    distance_m;                    /* from the search centre, -1 if absent */
} poi_place_t;

/* One speech recognition alternative. */
typedef struct {
    char   text[POI_TEXT_MAX];
    double confidence;                    /* 0..1; Google often 0 for non-top */
} poi_voice_alt_t;

/* DSIPoiOnlineSearch STATUS_* codes the bundle forwards to the HMI as the
 * poiResult returnCode when the reply carries an <ErrorStatus>. */
#define POI_STATUS_CONNECTION_REJECTED    43
#define POI_STATUS_UNKNOWN_ERROR          46
#define POI_STATUS_VOICE_NOT_RECOGNIZED   58
#define POI_STATUS_VOICE_NO_RESULTS       59
#define POI_STATUS_VOICE_RECOGNITION_FAIL 62

/* Everything in the reply except the result list. */
typedef struct {
    const char *search_key;               /* <Query><searchKey>; NULL/"" = omit */
    int         sort_key;
    const char *source_id, *source_name;  /* POI data provider (UsedService)  */
    const char *voice_id, *voice_name;    /* speech recognizer (voiceId/Name) */
    const poi_voice_alt_t *alts;          /* voice only, NULL otherwise       */
    int         n_alts;
    int         error_code;               /* 0 = results, else <ErrorStatus>  */
    const char *error_desc;
} poi_reply_t;

/* Field mask the place parser reads. Phone + website put requests on the
 * Enterprise SKU (1,000 free/month). */
#define POI_PLACES_FIELDS "places.displayName,places.primaryTypeDisplayName," \
    "places.location,places.formattedAddress,places.addressComponents," \
    "places.businessStatus,places.nationalPhoneNumber,places.websiteUri"

/* Parse a Google Places (New) places:searchText / places:searchNearby reply
 * ("places" array, POI_PLACES_FIELDS) into
 * out[0..max). Closed places (CLOSED_TEMPORARILY / CLOSED_PERMANENTLY) are
 * skipped; distance_m is measured from clat/clon. Returns the number stored,
 * -1 on malformed JSON, -2 for an API error (its message copied into err). */
int poi_parse_google_places(const char *json, size_t len, double clat, double clon,
                            poi_place_t *out, int max, char *err, size_t errsz);

/* Name of the area around a point from a places:searchNearby reply ordered by
 * distance (field mask places.addressComponents): the most common quarter
 * (neighborhood, "Vinohrady"), else district (sublocality_level_1, "Brno-střed"),
 * else town (locality, "Lhota") among the places. Returns 1 if found. */
int poi_parse_google_area(const char *json, size_t len, char *out, size_t cap);

/* Parse a Google Speech-to-Text v1 speech:recognize reply into out[0..max)
 * (results[0].alternatives[]; later results are appended to the top text).
 * Returns the number of alternatives (0 = no speech recognised), -1 on
 * malformed JSON, -2 for an API error (its message copied into err). */
int poi_parse_google_stt(const char *json, size_t len, poi_voice_alt_t *out, int max,
                         char *err, size_t errsz);

/* voice_encoder_app can also wrap Speex in Ogg ("OGG header" mode), which
 * Google does not take. If in[0..len) is an Ogg Speex stream, write its audio
 * packets to out (capacity >= len) as byte-header frames (one length byte per
 * packet; the Speex header + comment packets are dropped) and return the new
 * length. Returns 0 if the input is not Ogg (send it as-is). */
size_t poi_ogg_to_speex_byte(const unsigned char *in, size_t len, unsigned char *out);

/* Render the XML for places[index .. index+num) out of n total. When
 * r->error_code != 0 an <ErrorStatus> is emitted instead of results.
 * Returns a malloc'd NUL-terminated buffer (caller frees) and its length in
 * *out_len, or NULL on allocation failure. */
char *poi_render_xml(const poi_reply_t *r, const poi_place_t *places, int n,
                     int index, int num, size_t *out_len);

#ifdef __cplusplus
}
#endif

#endif /* POI_SEARCH_H */
