// mbb_relay_test.cpp — host test for the Audi connect relay's rewriting and
// header filtering (the network path is exercised live by `build.sh
// relay-live`). Not deployed.
//
// Build & run (host):
//   c++ -std=gnu++11 -O2 -Wall -I. -I$(brew --prefix mbedtls@3)/include \
//       mbb_relay_test.cpp mbb_relay.cpp here_fetch.cpp tls_mbedtls.cpp \
//       -L$(brew --prefix mbedtls@3)/lib -lmbedtls -lmbedx509 -lmbedcrypto -lz -o /tmp/mbb_relay_test && \
//     /tmp/mbb_relay_test samples/mbb_servicelist_2026.xml
#include "mbb_relay.h"
#include "mbb_local.h"
#include "web_util.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

static int failures = 0;

#define CHECK(cond, ...) do { \
    if (!(cond)) { printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); \
                   printf("\n"); failures++; } } while (0)

static int count(const std::string& s, const char* needle) {
    int n = 0;
    for (size_t p = s.find(needle); p != std::string::npos; p = s.find(needle, p + 1)) ++n;
    return n;
}

int main(int argc, char** argv) {
    const char* pub = "10.173.189.1";

    // Service list as cached by the head unit on 2026-10-04 (last good fetch).
    const char* path = argc > 1 ? argv[1] : "samples/mbb_servicelist_2026.xml";
    FILE* f = fopen(path, "rb");
    if (f) {
        std::string xml;
        char b[4096];
        size_t n;
        while ((n = fread(b, 1, sizeof(b), f)) > 0) xml.append(b, n);
        fclose(f);
        std::string out = mbb_rewrite_urls(xml, pub);
        int a = count(xml, "https://mbbmib2high-1a.prd.ece.vwg-connect.com/");
        int e = count(xml, "https://er-mib2high-mbbservices.audi-connect.de/");
        CHECK(a > 0 && count(out, "http://10.173.189.1:8101/") == a, "1a host: %d", a);
        CHECK(e > 0 && count(out, "http://10.173.189.1:8100/") == e, "er host: %d", e);
        CHECK(count(out, "https://") == 1 && out.find("https://{ESOCLOUD}") != std::string::npos,
              "only the {ESOCLOUD} template should stay https");
        CHECK(out.find("http://10.173.189.1:8101/mbb/weather/v2/?lan=$(lan)&amp;lon=$(lon)") !=
              std::string::npos, "weather URL template rewritten intact");
        printf("== service list: %d + %d URLs rewritten ==\n", a, e);
    } else {
        printf("== SKIP service list (%s missing) ==\n", path);
    }

    // Case-insensitive host, explicit :443, and no rewrite of a longer host.
    std::string t = mbb_rewrite_urls(
        "<a>https://ER-mib2high-mbbservices.audi-connect.de/mbb/x</a>"
        "<b>https://mbbmib2high-1a.prd.ece.vwg-connect.com:443/mbb/y</b>"
        "<c>https://er-mib2high-mbbservices.audi-connect.de.example.com/z</c>", pub);
    CHECK(t.find("<a>http://10.173.189.1:8100/mbb/x</a>") != std::string::npos, "case: %s", t.c_str());
    CHECK(t.find("<b>http://10.173.189.1:8101/mbb/y</b>") != std::string::npos, ":443: %s", t.c_str());
    CHECK(t.find("<c>https://er-mib2high-mbbservices.audi-connect.de.example.com/z</c>") !=
          std::string::npos, "longer host must stay: %s", t.c_str());

    // Request headers: Digest + cookies + content type pass, framing and
    // conditionals are dropped.
    std::string rq = mbb_request_headers(
        "Host: 10.173.189.1:8100\r\n"
        "Authorization: Digest username=\"u\", realm=\"AudiT1Realm\", uri=\"/mbb/services/v1/x\"\r\n"
        "Cookie: LBCOOKIE=abc\r\n"
        "Accept: application/vnd.vwg.mbb.serviceList_v1_1_1+xml\r\n"
        "If-None-Match: a3185d9362619db22d68942ca0407237\r\n"
        "Accept-Encoding: gzip\r\n"
        "Transfer-Encoding: chunked\r\n"
        "Connection: keep-alive\r\n"
        "Content-Type: audio/x-speex");
    CHECK(rq.find("Authorization: Digest username=\"u\"") != std::string::npos, "auth kept");
    CHECK(rq.find("Cookie: LBCOOKIE=abc\r\n") != std::string::npos, "cookie kept");
    CHECK(rq.find("Accept: application/vnd.vwg.mbb.serviceList_v1_1_1+xml\r\n") != std::string::npos,
          "accept kept");
    CHECK(rq.find("Content-Type: audio/x-speex\r\n") != std::string::npos, "content-type kept");
    CHECK(rq.find("Host:") == std::string::npos && rq.find("If-None-Match") == std::string::npos &&
          rq.find("Accept-Encoding") == std::string::npos &&
          rq.find("Transfer-Encoding") == std::string::npos && rq.find("Connection") == std::string::npos,
          "dropped headers leaked: %s", rq.c_str());

    // Response headers: cookie loses Domain/Secure, Location rewritten,
    // framing/encoding dropped, auth challenge kept.
    std::string rs = mbb_response_headers(
        "WWW-Authenticate: Digest realm=\"AudiT1Realm\", qop=\"auth\"\r\n"
        "Set-Cookie: LBCOOKIE=1ccb; Path=/; Domain=.audi-connect.de; Secure; HttpOnly\r\n"
        "Location: https://mbbmib2high-1a.prd.ece.vwg-connect.com/mbb/z\r\n"
        "Content-Length: 92\r\n"
        "Transfer-Encoding: chunked\r\n"
        "Content-Encoding: gzip\r\n"
        "ETag: \"a3185d93\"\r\n"
        "Connection: keep-alive", pub);
    CHECK(rs.find("WWW-Authenticate: Digest realm=\"AudiT1Realm\", qop=\"auth\"\r\n") != std::string::npos,
          "challenge kept");
    CHECK(rs.find("Set-Cookie: LBCOOKIE=1ccb; Path=/; HttpOnly\r\n") != std::string::npos,
          "cookie: %s", rs.c_str());
    CHECK(rs.find("Location: http://10.173.189.1:8101/mbb/z\r\n") != std::string::npos, "location");
    CHECK(rs.find("ETag: \"a3185d93\"\r\n") != std::string::npos, "etag kept");
    CHECK(rs.find("Content-Length") == std::string::npos && rs.find("Transfer-Encoding") == std::string::npos &&
          rs.find("Content-Encoding") == std::string::npos && rs.find("Connection") == std::string::npos,
          "framing leaked: %s", rs.c_str());

    // Google Earth: licensed satellitemaps_v1 added once, before </serviceList>.
    {
        std::string list = "<serviceList><service serviceId=\"news_v2\"></service></serviceList>";
        std::string sat = mbb_add_satellite(list, pub, 8101);
        CHECK(count(sat, "serviceId=\"satellitemaps_v1\"") == 1 &&
              sat.find("<url>http://10.173.189.1:8101/mbb/satellitemaps/v1/</url>") != std::string::npos &&
              count(sat, "<state>activated</state>") == 2 &&
              sat.compare(sat.size() - 14, 14, "</serviceList>") == 0, "satellite: %s", sat.c_str());
        CHECK(mbb_add_satellite(sat, pub, 8101) == sat, "satellite added twice");
        CHECK(mbb_add_satellite("{\"x\":1}", pub, 8101) == "{\"x\":1}", "non-list touched");
    }

    // Licences: VW's expired trial (car, 2026-11-27) comes out activated; own
    // services VW drops, or lists without a licence, are put back licensed.
    {
        std::string list =
            "<serviceList><service licenseRequired=\"true\" serviceVersion=\"1.0\" serviceId=\"traffic-online_v1\">"
            "<url>http://10.173.189.1:8101/mbb/traffic-online/v1/$(country)/$(dest_country)?source=$(source)</url>"
            "<serviceState>Enabled</serviceState><license><id>0</id><ltype>regular</ltype><state>expired</state>"
            "<activation>202610261304Z</activation><expires>202611261304Z</expires><warn>true</warn></license></service>"
            "<service licenseRequired=\"true\" serviceVersion=\"1.0\" serviceId=\"news_v2\">"
            "<url>http://10.173.189.1:8101/mbb/news/v2/template?lan=$(lan)</url><serviceState>Enabled</serviceState>"
            "<license><id>0</id><ltype>regular</ltype><state>activated</state><activation>201708312200Z</activation>"
            "<expires>211608312200Z</expires><warn>false</warn></license>"
            "<license><id>84942124</id><ltype>regular</ltype><state>activated</state><activation>201708312200Z</activation>"
            "<expires>211608312200Z</expires><warn>false</warn></license></service>"
            "<service licenseRequired=\"true\" serviceVersion=\"1.0\" serviceId=\"poi_v2\">"
            "<url>http://10.173.189.1:8101/mbb/poi/v2/</url><serviceState>Enabled</serviceState></service>"
            "<service licenseRequired=\"true\" serviceVersion=\"1.0\" serviceId=\"dictation_v1\">"
            "<url>http://10.173.189.1:8101/mbb/dictation/v1/</url><serviceState>Enabled</serviceState></service>"
            "</serviceList>";
        std::string fixed = mbb_fix_licences(list, pub);
        CHECK(fixed.find("<state>expired</state>") == std::string::npos &&
              fixed.find("<activation>202610261304Z</activation><expires>211608312200Z</expires><warn>false</warn>") !=
              std::string::npos, "expired licence: %s", fixed.c_str());
        CHECK(fixed.find("<id>84942124</id>") != std::string::npos, "licence ids kept");
        // Own services present once each; poivoice, parkinfo, weather appended.
        static const char* const own[] = { "traffic-online_v1", "poi_v2", "poivoice_v1", "parkinfo_v1",
                                           "news_v2", "weather_v2" };
        for (int i = 0; i < 6; ++i)
            CHECK(count(fixed, str_printf("serviceId=\"%s\"", own[i]).c_str()) == 1, "%s", own[i]);
        CHECK(fixed.find("<url>http://10.173.189.1:8101/mbb/parkinfo/v1/?lan=$(lan)</url>") != std::string::npos,
              "parkinfo url");
        // Every own service licensed; dictation (not ours) left without one.
        CHECK(count(fixed, "<service ") == 7 && count(fixed, "<license>") == 7 &&
              count(fixed, "<state>activated</state>") == 7, "licences: %s", fixed.c_str());
        size_t d = fixed.find("serviceId=\"dictation_v1\"");
        CHECK(d != std::string::npos &&
              fixed.substr(d, fixed.find("</service>", d) - d).find("<license>") == std::string::npos,
              "dictation untouched");
        CHECK(fixed.compare(fixed.size() - 14, 14, "</serviceList>") == 0, "list closed");
        CHECK(mbb_fix_licences(fixed, pub) == fixed, "idempotent");
        CHECK(mbb_fix_licences("<scxml/>", pub) == "<scxml/>", "non-list touched");
    }

    // Local MBB (no VW): service list, 304 on a matching ETag, files, misses.
    {
        std::string list = mbb_local_service_list(pub);
        CHECK(list.compare(0, 13, "<serviceList>") == 0 && count(list, "<service ") == 29 &&
              list.find("vwg-connect") == std::string::npos && list.find("audi-connect") == std::string::npos,
              "local list: %s", list.c_str());
        CHECK(list.find("<url>http://10.173.189.1:8100/mbb/vehicles/v1/</url>") != std::string::npos &&
              list.find("<url>http://10.173.189.1:8101/mbb/news/v2/template?lan=$(lan)</url>") != std::string::npos,
              "local urls");
        CHECK(count(list, "licenseRequired=\"true\"") == count(list, "<state>activated</state>"),
              "every licensed service has a licence");
        std::string log, dir = "/tmp/mbb_local_test";
        std::string r = mbb_local(0, pub, dir.c_str(), "GET", "/mbb/vehicles/v1/",
                                  "Accept: application/vnd.vwg.mbb.serviceList_v1_1_1+xml\r\n", "", log);
        CHECK(r.compare(0, 15, "HTTP/1.1 200 OK") == 0 && r.find(list) != std::string::npos &&
              r.find("Content-Type: application/vnd.vwg.mbb.serviceList_v1_1_1+xml") != std::string::npos,
              "local GET: %s", r.c_str());
        size_t e = r.find("ETag: ");
        std::string etag = e == std::string::npos ? "" : r.substr(e + 6, r.find("\r\n", e) - e - 6);
        CHECK(etag.size() == 18, "etag %s", etag.c_str());
        r = mbb_local(0, pub, dir.c_str(), "GET", "/mbb/vehicles/v1/", "If-None-Match: " + etag + "\r\n", "", log);
        CHECK(r.compare(0, 12, "HTTP/1.1 304") == 0 && r.find("<serviceList>") == std::string::npos, "304: %s", r.c_str());
        r = mbb_local(0, pub, dir.c_str(), "PUT", "/mbb/vehicles/v1/",
                      "Content-Type: application/vnd.vwg.mbb.vehicle_v1_1_1+xml\r\n"
                      "Accept: application/vnd.vwg.mbb.registration_v1_1_0+xml\r\n", "", log);
        CHECK(r.compare(0, 15, "HTTP/1.1 200 OK") == 0 && r.find("<registration><username>mhi2-local</username><challenge>") !=
              std::string::npos && log.compare(0, 14, "LOCAL-REGISTER") == 0, "register: %s", r.c_str());
        r = mbb_local(0, pub, dir.c_str(), "PUT", "/mbb/vehicles/v1/",
                      "Content-Type: application/vnd.vwg.mbb.installedBase_v1_1_2+xml\r\n", "<inventory/>", log);
        CHECK(r.compare(0, 15, "HTTP/1.1 200 OK") == 0 && r.find(list) != std::string::npos, "PUT");
        system("rm -rf /tmp/mbb_local_test && mkdir -p /tmp/mbb_local_test/www/mbb/news/v2 /tmp/mbb_local_test/pic");
        write_file("/tmp/mbb_local_test/app_list.xml", std::string("<a>{RELAY}/mbb/x</a>"));
        write_file("/tmp/mbb_local_test/www/mbb/news/v2/template", std::string("<scxml/>"));
        write_file("/tmp/mbb_local_test/pic/app_logo_news.png", std::string("\x89PNG"));
        r = mbb_local(1, pub, dir.c_str(), "GET", "/mbb/applist/v2//cs_CZ", "", "", log);
        CHECK(r.find("<a>http://10.173.189.1:8101/mbb/x</a>") != std::string::npos, "app list: %s", r.c_str());
        r = mbb_local(1, pub, dir.c_str(), "GET", "/mbb/news/v2/template?lan=cs_CZ", "", "", log);
        CHECK(r.find("<scxml/>") != std::string::npos && log.compare(0, 10, "LOCAL-FILE") == 0, "template: %s", log.c_str());
        r = mbb_local(1, pub, dir.c_str(), "GET", "/mbb/applist/v2//pic/app_logo_news.png?serviceName=news", "", "", log);
        CHECK(r.find("Content-Type: image/png") != std::string::npos, "logo: %s", r.c_str());
        write_file("/tmp/mbb_local_test/pic/app_logo_logon", std::string("\x89PNG\r\n"));
        r = mbb_local(1, pub, dir.c_str(), "GET", "/mbb/applist/v2//pic/app_logo_logon?serviceName=applist", "", "", log);
        CHECK(r.find("Content-Type: image/png") != std::string::npos, "logo without extension: %s", r.c_str());
        r = mbb_local(1, pub, dir.c_str(), "GET", "/mbb/../etc/passwd", "", "", log);
        CHECK(r.compare(0, 12, "HTTP/1.1 404") == 0, "traversal");
        r = mbb_local(1, pub, dir.c_str(), "POST", "/mbb/jobs/v1/", "", "x", log);
        CHECK(r.compare(0, 12, "HTTP/1.1 404") == 0 && log.compare(0, 10, "LOCAL-MISS") == 0, "miss: %s", log.c_str());
    }

    printf(failures ? "== %d FAILURE(S) ==\n" : "== all checks passed ==\n", failures);
    return failures ? 1 : 0;
}
