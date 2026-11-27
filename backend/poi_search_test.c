/*
 * poi_search_test.c — host test for poi_search: parse a Google Places
 * searchText reply (a synthetic one shaped like a captured "lékárna" search
 * in Prague, built by fake_places_reply), check the fields,
 * render the bundle XML and write it out so it can be fed to the head unit's
 * own parser (tools/poi_oracle). Also checks the Speech-to-Text reply parser
 * and writes a voice-search reply. Not deployed. Build & run: ./build.sh poi-test
 */
#include "poi_search.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures = 0;

#define CHECK(cond, ...) do { \
    if (!(cond)) { printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); \
                   printf("\n"); failures++; } } while (0)

static char *slurp(const char *path, size_t *len_out) {
    FILE *f = fopen(path, "rb");
    long n;
    char *buf;
    if (!f) { perror(path); return NULL; }
    fseek(f, 0, SEEK_END);
    n = ftell(f);
    fseek(f, 0, SEEK_SET);
    buf = (char *)malloc((size_t)n + 1);
    if (!buf) { fclose(f); return NULL; }
    if (fread(buf, 1, (size_t)n, f) != (size_t)n) { fclose(f); free(buf); return NULL; }
    buf[n] = '\0';
    fclose(f);
    *len_out = (size_t)n;
    return buf;
}

/* A Google Places searchText reply with the fields of the backend's field mask:
 * one fully filled pharmacy, then 19 minimal ones (20, relevance order). The
 * names, numbers and addresses are made up; the search origin is Prague's centre. */
#define ORIGIN_LAT 50.0755
#define ORIGIN_LON 14.4378
static char *fake_places_reply(size_t *len_out) {
    static const char first[] =
        "{\"places\":[{\"nationalPhoneNumber\":\"222 000 111\","
        "\"formattedAddress\":\"Vodičkova 1/1, 110 00 Praha 1, Česko\","
        "\"addressComponents\":["
        "{\"longText\":\"1/1\",\"types\":[\"street_number\"]},"
        "{\"longText\":\"Vodičkova\",\"types\":[\"route\"]},"
        "{\"longText\":\"Praha 1\",\"types\":[\"sublocality_level_1\",\"sublocality\",\"political\"]},"
        "{\"longText\":\"Hlavní město Praha\",\"types\":[\"administrative_area_level_2\",\"political\"]},"
        "{\"longText\":\"Česko\",\"shortText\":\"CZ\",\"types\":[\"country\",\"political\"]},"
        "{\"longText\":\"110 00\",\"types\":[\"postal_code\"]}],"
        "\"location\":{\"latitude\":50.0810,\"longitude\":14.4280},"
        "\"websiteUri\":\"https://example.com/lekarna\",\"businessStatus\":\"OPERATIONAL\","
        "\"displayName\":{\"text\":\"Lékárna U Testu\",\"languageCode\":\"cs\"},"
        "\"primaryTypeDisplayName\":{\"text\":\"Lékárna\",\"languageCode\":\"cs\"}}";
    size_t cap = sizeof first + 19 * 200 + 8, n;
    char *buf = (char *)malloc(cap);
    int i;
    if (!buf) return NULL;
    memcpy(buf, first, sizeof first - 1);
    n = sizeof first - 1;
    for (i = 1; i < 20; i++)
        n += (size_t)snprintf(buf + n, cap - n,
                              ",{\"displayName\":{\"text\":\"Lékárna %d\"},"
                              "\"formattedAddress\":\"Ulice %d, 110 00 Praha 1, Česko\","
                              "\"location\":{\"latitude\":%.4f,\"longitude\":14.4300}}",
                              i, i, 50.0700 + 0.001 * i);
    n += (size_t)snprintf(buf + n, cap - n, "]}");
    *len_out = n;
    return buf;
}

int main(int argc, char **argv) {
    const char *out_path = (argc > 1) ? argv[1] : "/tmp/poi_test.xml";
    const char *voice_out_path = (argc > 2) ? argv[2] : "/tmp/poi_test_voice.xml";
    static poi_place_t places[50];
    poi_reply_t reply;
    size_t len, xml_len;
    char *js, *xml, err[96];
    int n, i;
    FILE *f;

    js = fake_places_reply(&len);
    if (!js) return 1;
    n = poi_parse_google_places(js, len, ORIGIN_LAT, ORIGIN_LON, places, 50, err, sizeof err);
    free(js);

    printf("== parsed %d places ==\n", n);
    for (i = 0; i < n && i < 3; i++)
        printf("  %-34s %6dm  %s, %s %s  [%s] %s\n", places[i].title, places[i].distance_m,
               places[i].street, places[i].postal, places[i].city, places[i].category,
               places[i].phone);

    /* Fixture: 20 pharmacies, relevance order. */
    CHECK(n == 20, "expected 20 places, got %d", n);
    CHECK(strcmp(places[0].title, "L\xC3\xA9k\xC3\xA1rna U Testu") == 0, "title '%s'", places[0].title);
    CHECK(strcmp(places[0].street, "Vodičkova 1/1") == 0, "street '%s'", places[0].street);
    CHECK(strcmp(places[0].postal, "110 00") == 0 && strcmp(places[0].city, "Praha 1") == 0,
          "postal/city '%s' '%s'", places[0].postal, places[0].city);
    CHECK(strcmp(places[0].country, "\xC4\x8C" "esko") == 0, "country '%s'", places[0].country);
    CHECK(strcmp(places[0].phone, "222 000 111") == 0, "phone '%s'", places[0].phone);
    CHECK(strcmp(places[0].category, "L\xC3\xA9k\xC3\xA1rna") == 0, "category '%s'", places[0].category);
    CHECK(places[0].www[0] != '\0', "empty www");
    CHECK(places[0].distance_m > 850 && places[0].distance_m < 1000, "distance %d", places[0].distance_m);

    memset(&reply, 0, sizeof reply);
    reply.search_key = "l\xC3\xA9k\xC3\xA1rna";
    reply.source_id = "audi";
    reply.source_name = "Google";

    /* JSON escapes + XML specials survive the round trip. */
    {
        const char *tricky =
            "{\"places\":[{\"displayName\":{\"text\":\"A & B \\\"<Caf\\u00e9>\\\" \\ud83d\\ude97\"},"
            "\"location\":{\"latitude\":1.5,\"longitude\":2.5}}]}";
        poi_place_t p;
        char *x;
        int m = poi_parse_google_places(tricky, strlen(tricky), 1.5, 2.5, &p, 1, err, sizeof err);
        CHECK(m == 1, "tricky parse %d", m);
        CHECK(strcmp(p.title, "A & B \"<Caf\xC3\xA9>\" \xF0\x9F\x9A\x97") == 0, "unescape '%s'", p.title);
        x = poi_render_xml(&reply, &p, 1, 0, 10, NULL);
        CHECK(x && strstr(x, "<name>A &amp; B &quot;&lt;Caf\xC3\xA9&gt;&quot; \xF0\x9F\x9A\x97</name>"),
              "escaped xml: %s", x ? x : "(null)");
        free(x);
    }

    /* Paging: index 15, num 10 -> results 15..19, totalCount stays 20. */
    xml = poi_render_xml(&reply, places, n, 15, 10, &xml_len);
    {
        int cnt = 0;
        const char *s = xml;
        while (s && (s = strstr(s, "<PoiResult>")) != NULL) { cnt++; s++; }
        CHECK(cnt == 5, "page 15+10 rendered %d results", cnt);
        CHECK(xml && strstr(xml, "<PoiResults totalCount=\"20\">"), "totalCount");
    }
    free(xml);

    /* Error reply carries <ErrorStatus> and no results. */
    {
        poi_reply_t er = reply;
        er.error_code = POI_STATUS_CONNECTION_REJECTED;
        er.error_desc = "x";
        xml = poi_render_xml(&er, NULL, 0, 0, 10, &xml_len);
        CHECK(xml && strstr(xml, "<errorCode>43</errorCode>") && !strstr(xml, "PoiResults"),
              "error xml: %s", xml ? xml : "(null)");
        free(xml);
    }

    /* First page, as the head unit requests it, for the Java oracle. */
    xml = poi_render_xml(&reply, places, n, 0, 10, &xml_len);
    f = fopen(out_path, "wb");
    if (f && xml) { fwrite(xml, 1, xml_len, f); fclose(f); }
    printf("== wrote %lu-byte XML -> %s ==\n", (unsigned long)xml_len, out_path);
    free(xml);

    /* ---- Google Speech-to-Text replies (documented v1 shape) ---- */
    {
        const char *ok =
            "{\"results\":[{\"alternatives\":["
            "{\"transcript\":\"Hotel in Stuttgart\",\"confidence\":0.9312},"
            "{\"transcript\":\"Hotels in Stuttgart\"},{\"transcript\":\"hotel in stuttgart\"}],"
            "\"resultEndTime\":\"4.300s\",\"languageCode\":\"de-de\"},"
            "{\"alternatives\":[{\"transcript\":\" Mitte\",\"confidence\":0.8}],"
            "\"resultEndTime\":\"5s\",\"languageCode\":\"de-de\"}],"
            "\"totalBilledTime\":\"5s\",\"requestId\":\"1\"}";
        const char *silence = "{\"totalBilledTime\":\"3s\",\"requestId\":\"2\"}";
        const char *bad =
            "{\"error\":{\"code\":400,\"message\":\"Invalid recognition 'config': bad encoding\","
            "\"status\":\"INVALID_ARGUMENT\"}}";
        poi_voice_alt_t alts[5];
        poi_reply_t vr = reply;
        int m = poi_parse_google_stt(ok, strlen(ok), alts, 5, err, sizeof err);
        CHECK(m == 3, "stt alternatives %d", m);
        CHECK(m > 0 && strcmp(alts[0].text, "Hotel in Stuttgart Mitte") == 0, "stt top '%s'", alts[0].text);
        CHECK(m > 0 && fabs(alts[0].confidence - 0.9312) < 1e-9, "stt conf %f", alts[0].confidence);
        CHECK(m > 1 && strcmp(alts[1].text, "Hotels in Stuttgart") == 0, "stt alt1 '%s'", alts[1].text);
        m = poi_parse_google_stt(silence, strlen(silence), alts, 5, err, sizeof err);
        CHECK(m == 0, "stt silence %d", m);
        m = poi_parse_google_stt(bad, strlen(bad), alts, 5, err, sizeof err);
        CHECK(m == -2 && strstr(err, "bad encoding"), "stt error %d '%s'", m, err);

        /* Voice reply: transcript as searchKey + recognition list + results. */
        m = poi_parse_google_stt(ok, strlen(ok), alts, 5, err, sizeof err);
        vr.search_key = alts[0].text;
        vr.voice_id = "google";
        vr.voice_name = "Google";
        vr.alts = alts;
        vr.n_alts = m;
        xml = poi_render_xml(&vr, places, n, 0, 10, &xml_len);
        CHECK(xml && strstr(xml, "<VoiceRecognitionResult conf=\"0.931\">Hotel in Stuttgart Mitte<"),
              "voice xml: %.300s", xml ? xml : "(null)");
        f = fopen(voice_out_path, "wb");
        if (f && xml) { fwrite(xml, 1, xml_len, f); fclose(f); }
        printf("== wrote %lu-byte voice XML -> %s ==\n", (unsigned long)xml_len, voice_out_path);
        free(xml);
    }

    /* ---- Google Places edge cases ---- */
    {
        static poi_place_t g[20];
        const char *closed =
            "{\"places\":[{\"displayName\":{\"text\":\"Gone\"},\"businessStatus\":\"CLOSED_PERMANENTLY\","
            "\"location\":{\"latitude\":49.19,\"longitude\":16.61}},"
            "{\"displayName\":{\"text\":\"Brno hl.n.\"},\"businessStatus\":\"OPERATIONAL\","
            "\"formattedAddress\":\"602 00 Brno-st\u0159ed, \u010cesko\","
            "\"addressComponents\":[{\"longText\":\"Brno-st\u0159ed\",\"types\":[\"sublocality_level_1\"]},"
            "{\"longText\":\"602 00\",\"types\":[\"postal_code\"]}],"
            "\"location\":{\"latitude\":49.1905,\"longitude\":16.6128}}]}";
        const char *denied =
            "{\"error\":{\"code\":403,\"message\":\"Places API (New) has not been used\","
            "\"status\":\"PERMISSION_DENIED\"}}";
        int m;
        m = poi_parse_google_places(closed, strlen(closed), 49.19, 16.61, g, 20, err, sizeof err);
        CHECK(m == 1 && strcmp(g[0].title, "Brno hl.n.") == 0, "closed skipped: %d '%s'", m, g[0].title);
        CHECK(m == 1 && g[0].street[0] == '\0' && strcmp(g[0].city, "Brno-st\xC5\x99" "ed") == 0,
              "no street, district city: '%s' '%s'", g[0].street, g[0].city);
        m = poi_parse_google_places(denied, strlen(denied), 0, 0, g, 20, err, sizeof err);
        CHECK(m == -2 && strstr(err, "has not been used"), "google error %d '%s'", m, err);
        CHECK(poi_parse_google_places("{}", 2, 0, 0, g, 20, err, sizeof err) == 0, "no places key");
        {
            /* Shapes non-strict jsmn accepts but whose sizes promise missing
             * tokens: rejected by json_parse, never walked past the end. */
            static const char *const bad[] = { "{\"places\"}", "{\"places\":[{\"a\"}]}",
                                               "[\"places\":1]", "{} {}" };
            int b;
            for (b = 0; b < 4; b++)
                CHECK(poi_parse_google_places(bad[b], strlen(bad[b]), 0, 0, g, 20, err,
                                              sizeof err) == -1, "malformed '%s' accepted", bad[b]);
        }
        {
            /* Area name: most common quarter wins over a junk locality. */
            const char *near =
                "{\"places\":["
                "{\"addressComponents\":[{\"longText\":\"Vinohrady\",\"types\":[\"neighborhood\",\"political\"]},"
                "{\"longText\":\"Praha 2\",\"types\":[\"sublocality_level_1\"]}]},"
                "{\"addressComponents\":[{\"longText\":\"Praha 2\",\"types\":[\"sublocality_level_1\"]},"
                "{\"longText\":\"Maari\",\"types\":[\"locality\"]}]},"
                "{\"addressComponents\":[{\"longText\":\"Vinohrady\",\"types\":[\"neighborhood\"]}]}]}";
            const char *village =
                "{\"places\":[{\"addressComponents\":[{\"longText\":\"Lhota\",\"types\":[\"locality\"]}]}]}";
            const char *town =
                "{\"places\":[{\"addressComponents\":[{\"longText\":\"T\u00e1bor\",\"types\":[\"postal_town\"]}]}]}";
            char area[64];
            CHECK(poi_parse_google_area(near, strlen(near), area, sizeof area) == 1 &&
                  strcmp(area, "Vinohrady") == 0, "area '%s'", area);
            CHECK(poi_parse_google_area(village, strlen(village), area, sizeof area) == 1 &&
                  strcmp(area, "Lhota") == 0, "village '%s'", area);
            CHECK(poi_parse_google_area(town, strlen(town), area, sizeof area) == 1 &&
                  strcmp(area, "T\xC3\xA1" "bor") == 0, "postal_town '%s'", area);
            CHECK(poi_parse_google_area("{\"places\":[]}", 13, area, sizeof area) == 0, "empty area");
        }
        {
            const char *unit = "{\"places\":[{\"displayName\":{\"text\":\"L\"},\"formattedAddress\":"
                               "\"12, Korunn\u00ed 440, 120 00 Praha 2, \u010cesko\",\"addressComponents\":"
                               "[{\"longText\":\"120 00\",\"types\":[\"postal_code\"]}],"
                               "\"location\":{\"latitude\":50.075,\"longitude\":14.44}}]}";
            m = poi_parse_google_places(unit, strlen(unit), 50.075, 14.44, g, 20, err, sizeof err);
            CHECK(m == 1 && strcmp(g[0].street, "Korunn\xC3\xAD 440") == 0, "unit prefix: '%s'", g[0].street);
        }
    }

    /* ---- Ogg Speex upload -> byte-header frames (same audio both ways) ---- */
    {
        size_t olen, blen, clen;
        char *ogg = slurp("samples/voice_hotel_in_stuttgart.ogg", &olen);
        char *spxb = slurp("samples/voice_hotel_in_stuttgart.spxb", &blen);
        if (ogg && spxb) {
            unsigned char *conv = (unsigned char *)malloc(olen);
            clen = poi_ogg_to_speex_byte((unsigned char *)ogg, olen, conv);
            CHECK(clen == blen && memcmp(conv, spxb, blen) == 0,
                  "ogg->speex_byte: %lu bytes vs %lu expected", (unsigned long)clen, (unsigned long)blen);
            CHECK(poi_ogg_to_speex_byte((unsigned char *)spxb, blen, conv) == 0,
                  "byte-header input must pass through");
            free(conv);
        } else {
            printf("== SKIP ogg check (fixtures missing) ==\n");
        }
        free(ogg);
        free(spxb);
    }

    printf(failures ? "== %d FAILURE(S) ==\n" : "== all checks passed ==\n", failures);
    return failures ? 1 : 0;
}
