// mbb_local.cpp — see mbb_local.h.
#include "mbb_local.h"
#include "mbb_relay.h"
#include "http_util.h"
#include "util.h"
#include "web_util.h"

#include <cctype>
#include <cstdio>
#include <cstring>
#include <ctime>

#include <unistd.h>

bool mbb_local_enabled() { return access(MBB_LOCAL_FLAG, F_OK) == 0; }

// Licence id 0 is the one every licensed entry of the car's lists carries.
const char* const MBB_ACTIVE_LICENSE =
    "<license><id>0</id><ltype>regular</ltype><state>activated</state>"
    "<activation>201708312200Z</activation><expires>211608312200Z</expires>"
    "<warn>false</warn></license>";

namespace {

// Service catalogue: ids and URL paths as in the car's own 2026 service list
// (protocol facts; hosts become the relay). port: index into MBB_UPSTREAMS.
// Left out on purpose: kundenupdate_v1, otacusession_v1, otacunav_v1,
// otacupromotion_v1 and updatetruststore (software/certificate updates).
struct LocalService { const char* id; int port; bool licensed; const char* path; };

const LocalService SERVICES[] = {
    { "vehicles_v1",        0, false, "/mbb/vehicles/v1/" },
    { "services_v1",        1, false, "/mbb/services/v1/$(checksum)" },
    { "logon_v1",           1, false, "/mbb/logon/v1/logon/?lan=$(lan)" },
    { "logoff_v1",          1, false, "/mbb/logoff/v1//logoff?lan=$(lan)" },
    { "users_v2",           1, false, "/mbb/users/v2/device_registered" },
    { "users_v3",           1, false, "/mbb/users/v3/device_registered" },
    { "license_v1",         1, false, "/mbb/license/v1/$(licenseId)/activated" },
    { "applist_v2",         1, false, "/mbb/applist/v2//$(lan)" },
    { "disclaimer_v1",      1, false, "/mbb/disclaimer/v1/?lan=$(lan)" },
    { "jobs_v1",            1, false, "/mbb/jobs/v1/" },
    { "personalpoi_v1",     1, false, "/mbb/personalpoi/v1/" },
    { "gracenote_v1",       1, false, "/mbb/gracenote/v1//gracenote/v1/" },
    { "sport_v2",           1, false, "/mbb/sport/v2/?lan=$(lan)" },
    { "weather_v2",         1, true,
      "/mbb/weather/v2/?lan=$(lan)&amp;lon=$(lon)&amp;lat=$(lat)&amp;radius=$(radius)&amp;type=$(type)"
      "&amp;hu_region=$(hu_region)" },
    { "news_v2",            1, true,  "/mbb/news/v2/template?lan=$(lan)" },
    { "fpi_v2",             1, true,  "/mbb/fpi/v2/template?lan=$(lan)" },
    { "parkinfo_v1",        1, true,  "/mbb/parkinfo/v1/?lan=$(lan)" },
    { "poi_v2",             1, true,
      "/mbb/poi/v2/?key=$(key)&amp;lan=$(lan)&amp;lat=$(lat)&amp;lon=$(lon)&amp;num=$(num)&amp;index=$(index)"
      "&amp;radius=$(radius)&amp;session=$(session)&amp;hu_region=$(huregion)"
      "&amp;implicitLocation=$(implicitLocation)" },
    { "poivoice_v1",        1, true,
      "/mbb/poivoice/v1/?key=$(key)&amp;speechType=$(speechType)&amp;speechEncoding=$(speechEncoding)"
      "&amp;speechBitrate=$(speechBitrate)&amp;lan=$(lan)&amp;lat=$(lat)&amp;lon=$(lon)&amp;num=$(num)"
      "&amp;index=$(index)&amp;radius=$(radius)&amp;hu_region=$(huregion)"
      "&amp;implicitLocation=$(implicitLocation)&amp;session=$(session)" },
    { "dictation_v1",       1, true,
      "/mbb/dictation/v1/?type=$(type)&amp;userID=$(userID)&amp;audioFormat=$(audioFormat)&amp;rate=$(rate)"
      "&amp;lan=$(lan)&amp;grammar=$(grammar)" },
    { "zieleinspeisung_v1", 1, true,
      "/mbb/destinationfeedservice/v1/?dataElementType=$(dataElementType)&amp;maxNr=$(maxNr)" },
    { "traffic-online_v1",  1, true,
      "/mbb/traffic-online/v1/$(country)/$(dest_country)?source=$(source)" },
    // The car's content services that were missing (2026-11-08, from the car's own service
    // list in firmware/connect-capture). Without them the core disables every online app
    // whose service ids are all absent (OSRApplicationInternal.getAppDisableReasons ->
    // priority 4), e.g. "hmi": Audi connect menu "Tato sluzba neni k dispozici". Paths as on
    // the car; the relay answers what it implements and 404s the rest.
    { "picturenav_v1",      1, false, "/mbb/picturenav/v1/$(function)/$(param1)" },
    { "streetview_v1",      1, true,  "/mbb/streetview/v1/" },
    { "travelinfo_v2",      1, true,  "/mbb/travelinfo/v2/?lan=$(lan)" },
    { "flightinfo_v1",      1, true,  "/mbb/flightinfo/v1/?lan=$(lan)" },
    { "traininfo_v1",       1, true,  "/mbb/traininfo/v1/?lan=$(lan)" },
    { "cityevents_v1",      1, true,  "/mbb/cityevents/v1/?lan=$(lan)" },
    { "twitter_v1",         1, true,  "/mbb/twitter/v1/?lan=$(lan)" },
};
const int SERVICE_COUNT = (int)(sizeof(SERVICES) / sizeof(SERVICES[0]));

std::string service_entry(const LocalService& s, const char* public_host) {
    std::string xml = str_printf("<service licenseRequired=\"%s\" serviceVersion=\"1.0\" serviceId=\"%s\">"
                                 "<url>http://%s:%d%s</url><serviceState>Enabled</serviceState>",
                                 s.licensed ? "true" : "false", s.id, public_host,
                                 MBB_UPSTREAMS[s.port].port, s.path);
    if (s.licensed) xml += MBB_ACTIVE_LICENSE;
    return xml + "</service>";
}

std::string etag_of(const std::string& s) {
    return str_printf("\"%016llx\"", fnv1a64(FNV64_INIT, s.data(), s.size()));
}

std::string http_date() {
    time_t now = web_now();
    if (now < 1600000000) return "";          // clock unknown: no Date (the core sets UTC from it)
    struct tm t;
    gmtime_r(&now, &t);
    char b[64];
    strftime(b, sizeof(b), "%a, %d %b %Y %H:%M:%S GMT", &t);
    return b;
}

const char* reason(int status) {
    switch (status) {
    case 200: return "OK";
    case 304: return "Not Modified";
    case 404: return "Not Found";
    case 405: return "Method Not Allowed";
    default:  return "Error";
    }
}

std::string response(int status, const std::string& ctype, const std::string& extra,
                     const std::string& body) {
    std::string date = http_date();
    std::string r = str_printf("HTTP/1.1 %d %s\r\n", status, reason(status));
    if (!date.empty()) r += "Date: " + date + "\r\n";
    if (!ctype.empty() && status != 304) r += "Content-Type: " + ctype + "\r\n";
    r += extra;
    r += str_printf("Content-Length: %lu\r\nCache-Control: no-cache\r\nConnection: close\r\n\r\n",
                    (unsigned long)(status == 304 ? 0 : body.size()));
    if (status != 304) r += body;
    return r;
}

// Request path below files_dir, or "" if it could escape it.
std::string safe_file(const char* files_dir, const char* sub, const std::string& path) {
    if (path.empty() || path[0] != '/' || path.find("..") != std::string::npos) return "";
    for (size_t i = 0; i < path.size(); ++i) {
        char c = path[i];
        if (!(isalnum((unsigned char)c) || c == '/' || c == '.' || c == '_' || c == '-')) return "";
    }
    std::string f = std::string(files_dir) + "/" + sub + path;
    if (f[f.size() - 1] == '/') f += "index";
    return f;
}

std::string content_type_for(const std::string& file, const std::string& data) {
    size_t dot = file.rfind('.');
    std::string ext = dot == std::string::npos ? "" : str_lower(file.substr(dot + 1));
    if (ext == "png") return "image/png";
    if (ext == "jpg" || ext == "jpeg") return "image/jpeg";
    if (ext == "html" || ext == "htm") return "text/html; charset=UTF-8";
    if (ext == "css") return "text/css";
    if (ext == "js") return "application/javascript";
    if (ext == "json") return "application/json";
    // Audi's logo URLs have no extension (pic/app_logo_logon): go by the magic bytes.
    if (data.compare(0, 4, "\x89PNG") == 0) return "image/png";
    if (data.compare(0, 3, "\xff\xd8\xff") == 0) return "image/jpeg";
    if (data.compare(0, 1, "<") == 0) return "text/xml; charset=UTF-8";
    return "application/octet-stream";
}

std::string replace_all(std::string s, const std::string& from, const std::string& to) {
    for (size_t p = s.find(from); p != std::string::npos; p = s.find(from, p + to.size()))
        s.replace(p, from.size(), to);
    return s;
}

}  // namespace

std::string mbb_local_service(const char* id, const char* public_host) {
    for (int i = 0; i < SERVICE_COUNT; ++i)
        if (strcmp(SERVICES[i].id, id) == 0) return service_entry(SERVICES[i], public_host);
    return "";
}

std::string mbb_local_service_list(const char* public_host) {
    std::string xml = "<serviceList>";
    for (int i = 0; i < SERVICE_COUNT; ++i) xml += service_entry(SERVICES[i], public_host);
    xml += "</serviceList>";
    if (access(SATELLITE_FLAG, F_OK) == 0)
        xml = mbb_add_satellite(xml, public_host, MBB_UPSTREAMS[1].port);
    return xml;
}

std::string mbb_local(int idx, const char* public_host, const char* files_dir,
                      const std::string& method, const std::string& target,
                      const std::string& headers, const std::string& body,
                      std::string& log_line) {
    (void)idx;
    size_t q = target.find('?');
    std::string path = target.substr(0, q);
    std::string ctype, extra, out;
    int status = 404;
    const char* what = "LOCAL-MISS";

    std::string accept = http_header(headers, "accept");
    std::string sent_type = http_header(headers, "content-type");
    if (method == "PUT" && path.compare(0, 17, "/mbb/vehicles/v1/") == 0 &&
        (accept.find("registration") != std::string::npos ||
         sent_type.find("vehicle_v1") != std::string::npos || body.find("<vehicle") != std::string::npos)) {
        // Vehicle registration (registerVehicle -> storeRegistration): the core
        // wants <registration> with a non-empty username and challenge and keeps
        // them as AudiT1Realm credentials. We never send a Digest challenge, so
        // their values don't matter. The first PUT comes without a body.
        if (!body.empty()) write_file("/tmp/mbb_vehicle.xml", body);
        out = "<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?>"
              "<registration><username>mhi2-local</username>"
              "<challenge>" + etag_of(public_host).substr(1, 16) + "</challenge></registration>";
        ctype = "application/vnd.vwg.mbb.registration_v1_1_0+xml;charset=UTF-8";
        status = 200;
        what = "LOCAL-REGISTER";
    } else if (path.compare(0, 17, "/mbb/vehicles/v1/") == 0 || path.compare(0, 17, "/mbb/services/v1/") == 0) {
        // Service list. The core GETs it with If-None-Match (cached ETag) and
        // PUTs its inventory when the GET says 404; both get the list.
        if (method == "PUT" && !body.empty()) write_file("/tmp/mbb_inventory.xml", body);
        std::string list = mbb_local_service_list(public_host);
        std::string etag = etag_of(list);
        ctype = accept.find("serviceList_v1_1_1") != std::string::npos
                    ? "application/vnd.vwg.mbb.serviceList_v1_1_1+xml;charset=UTF-8"
                    : "text/xml;charset=UTF-8";
        extra = "ETag: " + etag + "\r\n";
        if (method == "GET" && http_header(headers, "if-none-match") == etag) {
            status = 304;
        } else if (method == "GET" || method == "PUT") {
            status = 200;
            out = list;
        } else {
            status = 405;
        }
        what = "LOCAL-CORE";
    } else if (method == "GET") {
        std::string file;
        std::string sub = "www";
        std::string rel = path;
        if (path.compare(0, 17, "/mbb/applist/v2//") == 0 && path.find("/pic/") != std::string::npos) {
            sub = "pic";
            rel = path.substr(path.rfind('/'));
        } else if (path.compare(0, 16, "/mbb/applist/v2/") == 0) {
            file = std::string(files_dir) + "/app_list.xml";
        }
        if (file.empty()) file = safe_file(files_dir, sub.c_str(), rel);
        std::string data;
        if (!file.empty() && read_file(file.c_str(), data, 4 * 1024 * 1024)) {
            ctype = content_type_for(file, data);
            if (ctype.find("xml") != std::string::npos || ctype.find("text/") == 0)
                data = replace_all(data, "{RELAY}", str_printf("http://%s:%d", public_host,
                                                               MBB_UPSTREAMS[1].port));
            status = 200;
            out = data;
            what = "LOCAL-FILE";
        }
    }

    // Path only up to '?' (queries can carry position/user parameters).
    log_line = str_printf("%s %s %.100s -> %d (%lu bytes, request %lu bytes%s%.60s%s%.60s)", what,
                          method.c_str(), path.c_str(), status, (unsigned long)out.size(),
                          (unsigned long)body.size(), sent_type.empty() ? "" : ", type ",
                          sent_type.c_str(), accept.empty() ? "" : ", accept ", accept.c_str());
    if (status == 404) out = "";
    return response(status, ctype, extra, out);
}
