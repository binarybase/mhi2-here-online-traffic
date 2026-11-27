// rhmi_weather.cpp — see rhmi_weather.h.
#include "rhmi_weather.h"
#include "google_places.h"
#include "json_util.h"
#include "mutex_lock.h"
#include "util.h"
#include "web_util.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <time.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

static std::string g_asset_dir = "/mnt/app/armle/etc/weather";

void weather_set_asset_dir(const char* dir) { g_asset_dir = dir; }

// ČHMÚ MAX Z composite (pacz2gmaps3.*.png, 680x460, EPSG:3857): the radar
// panel covers lon 11.267–19.624, lat 48.047–51.458 and sits in the left
// 598x378 px under an 82 px strip (the image reaches up to 52.167 N); the
// rest are side projections. The page crops it with CSS over a background
// map rendered for exactly that panel (tools: assets/make_weather_assets.py).
static const char*  RADAR_URL = "https://opendata.chmi.cz/meteorology/weather/radar/composite/maxz/png_masked/";
static const double RADAR_W = 11.267, RADAR_E = 19.624, RADAR_S = 48.047, RADAR_N = 51.458;
static const int    RADAR_PX_W = 598, RADAR_PX_H = 378, RADAR_TOP = 82;
static const long   RADAR_REFRESH_S = 240;          // ČHMÚ publishes every 5 min
static const long   FORECAST_CACHE_S = 600;
static const long   PLACE_CACHE_S = 3600;

// ---- JSON (jsmn) ----------------------------------------------------------

// ---- data -----------------------------------------------------------------

struct Hour { std::string time; double temp, precip; int prob, code, day; };
struct Day { std::string date; int code, prob; double tmax, tmin, psum, wmax; };

struct Forecast {
    std::string key;                    // lat|lon|units of this entry
    long fetched;
    std::string unit_t, unit_v;         // "°C" / "km/h" as displayed
    double temp, feel, wind, gust, precip;
    int dir, code, humidity, day;
    int nh; Hour hours[24];
    int nd; Day days[5];
};
static Forecast g_fc;

struct Place { std::string key, name; long fetched; };
static Place g_place;

struct Radar { std::string file, data; long fetched; time_t when; };
static Radar g_radar;
// Guards the three caches above: weather_handle holds it for the whole
// request, fetches included.
static pthread_mutex_t g_weather_mu = PTHREAD_MUTEX_INITIALIZER;

struct Wmo { int code; const char* text; const char* icon_day; const char* icon_night; };
static const Wmo WMO[] = {
    { 0,  "Jasno",              "clear-day",              "clear-night" },
    { 1,  "Skoro jasno",        "partly-cloudy-day",      "partly-cloudy-night" },
    { 2,  "Polojasno",          "partly-cloudy-day",      "partly-cloudy-night" },
    { 3,  "Zataženo",           "overcast",               "overcast" },
    { 45, "Mlha",               "fog-day",                "fog-night" },
    { 48, "Mrznoucí mlha",      "fog-day",                "fog-night" },
    { 51, "Slabé mrholení",     "drizzle",                "drizzle" },
    { 53, "Mrholení",           "drizzle",                "drizzle" },
    { 55, "Silné mrholení",     "drizzle",                "drizzle" },
    { 56, "Mrznoucí mrholení",  "sleet",                  "sleet" },
    { 57, "Mrznoucí mrholení",  "sleet",                  "sleet" },
    { 61, "Slabý déšť",         "rain",                   "rain" },
    { 63, "Déšť",               "rain",                   "rain" },
    { 65, "Silný déšť",         "rain",                   "rain" },
    { 66, "Mrznoucí déšť",      "sleet",                  "sleet" },
    { 67, "Mrznoucí déšť",      "sleet",                  "sleet" },
    { 71, "Slabé sněžení",      "snow",                   "snow" },
    { 73, "Sněžení",            "snow",                   "snow" },
    { 75, "Silné sněžení",      "snow",                   "snow" },
    { 77, "Sněhová zrna",       "snow",                   "snow" },
    { 80, "Slabé přeháňky",     "partly-cloudy-day-rain", "partly-cloudy-night-rain" },
    { 81, "Přeháňky",           "partly-cloudy-day-rain", "partly-cloudy-night-rain" },
    { 82, "Silné přeháňky",     "partly-cloudy-day-rain", "partly-cloudy-night-rain" },
    { 85, "Sněhové přeháňky",   "partly-cloudy-day-snow", "partly-cloudy-night-snow" },
    { 86, "Sněhové přeháňky",   "partly-cloudy-day-snow", "partly-cloudy-night-snow" },
    { 95, "Bouřka",             "thunderstorms-day",      "thunderstorms-night" },
    { 96, "Bouřka s kroupami",  "hail",                   "hail" },
    { 99, "Bouřka s kroupami",  "hail",                   "hail" },
};

static const Wmo& wmo(int code) {
    for (size_t i = 0; i < sizeof(WMO) / sizeof(WMO[0]); ++i) if (WMO[i].code == code) return WMO[i];
    return WMO[3];
}

static std::string icon(int code, bool day) {
    const Wmo& w = wmo(code);
    return std::string("cz/") + (day ? w.icon_day : w.icon_night) + ".png";
}

static std::string deg(double v) { return str_printf("%.0f", fabs(v) < 0.5 ? 0.0 : v); }

// 0,3 (Czech decimal comma).
static std::string dec1(double v) {
    std::string s = str_printf("%.1f", v);
    size_t dot = s.find('.');
    if (dot != std::string::npos) s[dot] = ',';
    return s;
}

static const char* wind_dir(int d, bool long_form) {
    static const char* const s[8] = { "S", "SV", "V", "JV", "J", "JZ", "Z", "SZ" };
    static const char* const l[8] = { "od severu", "od severovýchodu", "od východu", "od jihovýchodu",
                                      "od jihu", "od jihozápadu", "od západu", "od severozápadu" };
    int i = ((d % 360) + 360 + 22) % 360 / 45;
    return long_form ? l[i] : s[i];
}

static const char* degrees_word(long n) {
    n = labs(n);
    return n == 1 ? "stupeň" : (n >= 2 && n <= 4) ? "stupně" : "stupňů";
}

static const char* percent_word(long n) {
    n = labs(n);
    return n == 1 ? "procento" : (n >= 2 && n <= 4) ? "procenta" : "procent";
}

// Condition text for use mid-sentence ("zataženo"; all start with ASCII).
static std::string lower_first(const char* s) {
    std::string r = s;
    if (!r.empty() && r[0] >= 'A' && r[0] <= 'Z') r[0] = (char) (r[0] - 'A' + 'a');
    return r;
}

static std::string weekday_cz(const std::string& date, int index) {
    static const char* const wd[7] = { "Neděle", "Pondělí", "Úterý", "Středa", "Čtvrtek", "Pátek", "Sobota" };
    if (index == 0) return "Dnes";
    if (index == 1) return "Zítra";
    int y = atoi(date.c_str()), m = atoi(date.c_str() + 5), d = atoi(date.c_str() + 8);
    long days = days_from_civil(y, m, d);
    char b[48];
    snprintf(b, sizeof(b), "%s %d. %d.", wd[(days % 7 + 11) % 7], d, m);   // 1970-01-01 = Thursday
    return b;
}

// ---- fetching -------------------------------------------------------------

static bool fetch_forecast(double lat, double lon, const std::string& unit_temp, const std::string& unit_vel) {
    char key[96];
    snprintf(key, sizeof(key), "%.2f|%.2f|%s|%s", lat, lon, unit_temp.c_str(), unit_vel.c_str());
    if (g_fc.key == key && mono_s() - g_fc.fetched < FORECAST_CACHE_S) return true;

    std::string tu = unit_temp == "F" ? "fahrenheit" : "celsius";
    std::string wu = unit_vel == "mph" ? "mph" : unit_vel == "m/s" ? "ms" : unit_vel == "kn" ? "kn" : "kmh";
    char url[1024];
    snprintf(url, sizeof(url),
        "https://api.open-meteo.com/v1/forecast?latitude=%.4f&longitude=%.4f"
        "&current=temperature_2m,apparent_temperature,relative_humidity_2m,weather_code,is_day,"
        "wind_speed_10m,wind_direction_10m,wind_gusts_10m,precipitation"
        "&hourly=temperature_2m,precipitation_probability,precipitation,weather_code,is_day"
        "&daily=weather_code,temperature_2m_max,temperature_2m_min,precipitation_sum,"
        "precipitation_probability_max,wind_speed_10m_max"
        "&timezone=Europe%%2FPrague&forecast_days=5&temperature_unit=%s&wind_speed_unit=%s",
        lat, lon, tu.c_str(), wu.c_str());
    std::string body;
    JsonDoc j;
    if (web_get(url, body) != 200 || !j.parse(body)) return false;

    Forecast& f = g_fc;
    int cur = j.get(0, "current");
    if (cur < 0) return false;
    f.temp = j.num(j.get(cur, "temperature_2m"));
    f.feel = j.num(j.get(cur, "apparent_temperature"));
    f.humidity = j.integer(j.get(cur, "relative_humidity_2m"));
    f.code = j.integer(j.get(cur, "weather_code"));
    f.day = j.integer(j.get(cur, "is_day"), 1);
    f.wind = j.num(j.get(cur, "wind_speed_10m"));
    f.dir = j.integer(j.get(cur, "wind_direction_10m"));
    f.gust = j.num(j.get(cur, "wind_gusts_10m"));
    f.precip = j.num(j.get(cur, "precipitation"));
    std::string now = j.str(j.get(cur, "time")).substr(0, 13);   // "2026-11-02T11"

    int h = j.get(0, "hourly");
    int ht = j.get(h, "time"), htemp = j.get(h, "temperature_2m"), hprob = j.get(h, "precipitation_probability"),
        hpre = j.get(h, "precipitation"), hcode = j.get(h, "weather_code"), hday = j.get(h, "is_day");
    f.nh = 0;
    for (int i = 0; i < j.size(ht) && f.nh < 24; ++i) {
        std::string tm = j.str(j.at(ht, i));
        if (tm.compare(0, 13, now) < 0) continue;
        Hour& x = f.hours[f.nh++];
        x.time = tm;
        x.temp = j.num(j.at(htemp, i));
        x.prob = j.integer(j.at(hprob, i));
        x.precip = j.num(j.at(hpre, i));
        x.code = j.integer(j.at(hcode, i));
        x.day = j.integer(j.at(hday, i), 1);
    }
    int d = j.get(0, "daily");
    int dt = j.get(d, "time"), dcode = j.get(d, "weather_code"), dmax = j.get(d, "temperature_2m_max"),
        dmin = j.get(d, "temperature_2m_min"), dsum = j.get(d, "precipitation_sum"),
        dprob = j.get(d, "precipitation_probability_max"), dwind = j.get(d, "wind_speed_10m_max");
    f.nd = 0;
    for (int i = 0; i < j.size(dt) && f.nd < 5; ++i) {
        Day& x = f.days[f.nd++];
        x.date = j.str(j.at(dt, i));
        x.code = j.integer(j.at(dcode, i));
        x.tmax = j.num(j.at(dmax, i));
        x.tmin = j.num(j.at(dmin, i));
        x.psum = j.num(j.at(dsum, i));
        x.prob = j.integer(j.at(dprob, i));
        x.wmax = j.num(j.at(dwind, i));
    }
    f.unit_t = unit_temp == "F" ? "°F" : "°C";
    f.unit_v = unit_vel.empty() ? "km/h" : unit_vel;
    f.key = key;
    f.fetched = mono_s();
    return true;
}

// Quarter, district or town for the page title ("Vinohrady", "Brno-střed"),
// from Google Places. Failures are not cached.
static std::string place_name(double lat, double lon) {
    std::string key = str_printf("%.3f|%.3f", lat, lon);
    if (g_place.key == key && mono_s() - g_place.fetched < PLACE_CACHE_S) return g_place.name;
    std::string name = places_area_name(lat, lon);
    if (name.empty()) return str_printf("%.2f, %.2f", lat, lon);
    g_place.key = key;
    g_place.name = name;
    g_place.fetched = mono_s();
    return name;
}

// Newest composite: ČHMÚ uploads each 5-minute frame a few minutes late, so
// try the expected names going back up to 25 minutes.
static bool fetch_radar() {
    if (!g_radar.data.empty() && mono_s() - g_radar.fetched < RADAR_REFRESH_S) return true;
    time_t now = web_now();
    if (now < 1600000000) return !g_radar.data.empty();
    time_t slot = now - now % 300;
    for (int back = 1; back <= 5; ++back) {
        time_t t = slot - back * 300;
        struct tm u;
        gmtime_r(&t, &u);
        char name[64];
        snprintf(name, sizeof(name), "pacz2gmaps3.z_max3d.%04d%02d%02d.%02d%02d.0.png",
                 u.tm_year + 1900, u.tm_mon + 1, u.tm_mday, u.tm_hour, u.tm_min);
        if (g_radar.file == name) { g_radar.fetched = mono_s(); return true; }
        std::string body;
        if (web_get(std::string(RADAR_URL) + name, body) == 200 && body.size() > 8 &&
            body.compare(1, 3, "PNG") == 0) {
            g_radar.file = name;
            g_radar.data.swap(body);
            g_radar.when = t;
            g_radar.fetched = mono_s();
            return true;
        }
    }
    return !g_radar.data.empty();
}

static double merc_y(double lat) {
    return log(tan(M_PI / 4 + lat * M_PI / 360));
}

// ---- replies --------------------------------------------------------------

static std::string tts_summary(const std::string& place) {
    const Forecast& f = g_fc;
    std::string s = "Počasí, " + place + ". Aktuálně " + lower_first(wmo(f.code).text) + ", " + deg(f.temp) + " " +
                    degrees_word(lround(f.temp)) + ", vítr " + deg(f.wind) + " " +
                    (f.unit_v == "km/h" ? "kilometrů za hodinu" : f.unit_v) + " " + wind_dir(f.dir, true) + ".";
    for (int i = 0; i < f.nd && i < 3; ++i) {
        const Day& d = f.days[i];
        s += " " + weekday_cz(d.date, i) + " " + lower_first(wmo(d.code).text) + ", " + deg(d.tmin) + " až " +
             deg(d.tmax) + " " + degrees_word(lround(d.tmax)) + ", pravděpodobnost srážek " +
             str_printf("%.0f", (double) d.prob) + " " + percent_word(d.prob) + ".";
    }
    return s;
}

static std::string today_xml(const std::string& query) {
    double lat = atof(query_param(query, "lat").c_str()), lon = atof(query_param(query, "lon").c_str());
    std::string ut = query_param(query, "unitTemp"), uv = query_param(query, "unitVel");
    std::string x =
        "<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"no\"?>\n"
        "<ns2:data xmlns:hmi=\"http://remotehmi.audi.de/CUSTOM\" "
        "xmlns:ns2=\"http://www.w3.org/2005/07/scxml\" name=\"rhmidata\">\n<hmi:dataUpdate>\n"
        "<hmi:viewBrowser id=\"detail.scxml\" version=\"1\">\n<hmi:updating>0</hmi:updating>\n"
        "<hmi:title icon=\"pic/weatherTitle\" iconChecksum=\"2ef978ed284e52f50bff39f326e1d4dc4fde0e05\">"
        "Audi connect</hmi:title>\n";
    if ((lat == 0 && lon == 0) || !fetch_forecast(lat, lon, ut, uv)) {
        x += "<hmi:actionData><nodata>true</nodata></hmi:actionData>\n";
    } else {
        std::string place = place_name(lat, lon);
        x += "<hmi:subtitle>Počasí – " + xml_escape(place) + "</hmi:subtitle>\n<hmi:subtitle>Přehled</hmi:subtitle>\n"
             "<hmi:value>30</hmi:value>\n<hmi:actionData>\n<tts>" + xml_escape(tts_summary(place)) +
             "</tts>\n</hmi:actionData>\n";
        x += "<hmi:callUrl scrollMode=\"2\">view?lat=" + str_printf("%.6f", lat) + "&amp;lon=" + str_printf("%.6f", lon) +
             "&amp;lan=cs_CZ&amp;oem=audi&amp;rev=rev4&amp;timeslot=&amp;unitTemp=" + url_encode(ut) +
             "&amp;unitVel=" + url_encode(uv) + "&amp;unitDist=km</hmi:callUrl>\n";
    }
    x += "</hmi:viewBrowser>\n</hmi:dataUpdate>\n</ns2:data>\n";
    return x;
}

static std::string view_html(const std::string& query) {
    double lat = atof(query_param(query, "lat").c_str()), lon = atof(query_param(query, "lon").c_str());
    std::string ut = query_param(query, "unitTemp"), uv = query_param(query, "unitVel");
    std::string h =
        "<!doctype html>\n<html><head>\n<meta charset=\"UTF-8\"/>\n<title>Počasí</title>\n"
        "<style type=\"text/css\">\n"
        "* {margin:0; font-family:'Audi Type'; font-weight:600;}\n"
        "body {background:#000; color:#fff; font-family:'Audi Type'; font-weight:600;}\n"
        ".container {width:680px;}\n"
        "h2 {font-size:24px; margin:22px 0 6px 25px; overflow:hidden;}\n"
        ".line {height:2px; background:#3c6ea5; margin:0 25px 10px 25px; overflow:hidden;}\n"
        ".now {margin-left:25px; overflow:hidden;}\n"
        ".now img {float:left; margin-right:16px;}\n"
        ".now .t {font-size:50px;}\n"
        ".now .c {font-size:26px;}\n"
        ".info {font-size:21px; color:#b4b4b4; margin:8px 25px 0 25px;}\n"
        ".radar {position:relative; width:598px; height:378px; overflow:hidden; margin-left:41px; background:#151515;}\n"
        ".radar img {position:absolute; left:0;}\n"
        ".car {position:absolute; width:12px; height:12px; border:3px solid #fff; background:#e3001b;}\n"
        ".note {font-size:18px; color:#8c8c8c; margin:6px 25px 0 41px;}\n"
        "table.h {margin-left:25px; font-size:22px; text-align:center;}\n"
        "table.h td {width:104px; padding:1px 0;}\n"
        "table.d {margin-left:25px; font-size:22px;}\n"
        "table.d td {padding:3px 14px 3px 0; vertical-align:middle;}\n"
        ".dim {color:#b4b4b4;}\n.blue {color:#8cc4ff;}\n"
        "</style>\n</head>\n<body>\n<div class=\"container\">\n";
    if ((lat == 0 && lon == 0) || !fetch_forecast(lat, lon, ut, uv))
        return h + "<h2>Předpověď počasí není k dispozici.</h2>\n</div>\n</body>\n</html>\n";
    const Forecast& f = g_fc;
    std::string place = place_name(lat, lon);

    // Now.
    h += "<h2>Aktuálně – " + xml_escape(place) + "</h2>\n<div class=\"line\"></div>\n";
    h += "<div class=\"now\"><img src=\"" + icon(f.code, f.day) + "\" width=\"104\" height=\"104\"/>"
         "<div class=\"t\">" + deg(f.temp) + " " + f.unit_t + "</div><div class=\"c\">" + wmo(f.code).text +
         "</div></div>\n";
    h += "<div class=\"info\">Pocitově " + deg(f.feel) + " " + f.unit_t + " · vítr " + deg(f.wind) + " " +
         f.unit_v + " " + wind_dir(f.dir, false);
    if (f.gust > f.wind + 9) h += " (nárazy " + deg(f.gust) + ")";
    h += " · vlhkost " + str_printf("%.0f", (double) f.humidity) + " % · srážky " + dec1(f.precip) + " mm</div>\n";

    // Radar (only inside the composite's area).
    if (lat > RADAR_S && lat < RADAR_N && lon > RADAR_W && lon < RADAR_E && fetch_radar()) {
        struct tm lt;
        prague_time(g_radar.when, &lt);
        char hm[16];
        snprintf(hm, sizeof(hm), "%02d:%02d", lt.tm_hour, lt.tm_min);
        int x = (int) lround((lon - RADAR_W) / (RADAR_E - RADAR_W) * RADAR_PX_W);
        int y = (int) lround((merc_y(RADAR_N) - merc_y(lat)) / (merc_y(RADAR_N) - merc_y(RADAR_S)) * RADAR_PX_H);
        h += std::string("<h2>Srážkový radar ČHMÚ · ") + hm + "</h2>\n<div class=\"line\"></div>\n";
        h += "<div class=\"radar\"><img src=\"cz/radar_base.png\" style=\"top:0\"/>"
             "<img src=\"cz/radar.png?f=" + g_radar.file.substr(20, 13) + "\" style=\"top:-" +
             str_printf("%.0f", (double) RADAR_TOP) + "px\"/>"
             // Hide ČHMÚ's UTC caption at the panel's top-left (no Czech area there).
             "<div style=\"position:absolute; left:0; top:0; width:340px; height:18px; "
             "background:#1c1c1f\"></div>"
             "<div class=\"car\" style=\"left:" + str_printf("%.0f", (double) (x - 9)) + "px; top:" +
             str_printf("%.0f", (double) (y - 9)) + "px\"></div></div>\n";
        h += "<img src=\"cz/radar_legend.png\" style=\"margin:6px 0 0 41px\"/>\n";
    }

    // Next hours, every 2 hours.
    if (f.nh > 1) {
        std::string t1, t2, t3, t4;
        for (int i = 0, cols = 0; i < f.nh && cols < 6; i += 2, ++cols) {
            const Hour& x = f.hours[i];
            t1 += "<td>" + x.time.substr(11, 5) + "</td>";
            t2 += "<td><img src=\"" + icon(x.code, x.day) + "\" width=\"56\" height=\"56\"/></td>";
            t3 += "<td>" + deg(x.temp) + "°</td>";
            t4 += "<td>" + str_printf("%.0f", (double) x.prob) + " %</td>";
        }
        h += "<h2>Příští hodiny</h2>\n<div class=\"line\"></div>\n<table class=\"h\">"
             "<tr class=\"dim\">" + t1 + "</tr><tr>" + t2 + "</tr><tr>" + t3 + "</tr><tr class=\"blue\">" + t4 +
             "</tr></table>\n";
    }

    // Days.
    h += "<h2>Následující dny</h2>\n<div class=\"line\"></div>\n<table class=\"d\">\n";
    for (int i = 0; i < f.nd; ++i) {
        const Day& d = f.days[i];
        h += "<tr><td>" + weekday_cz(d.date, i) + "</td><td><img src=\"" + icon(d.code, true) +
             "\" width=\"56\" height=\"56\"/></td><td>" + deg(d.tmax) + "° / " + deg(d.tmin) + "°</td>"
             "<td class=\"blue\">" + str_printf("%.0f", (double) d.prob) + " %";
        if (d.psum >= 0.1) h += ", " + dec1(d.psum) + " mm";
        h += "</td><td class=\"dim\">vítr " + deg(d.wmax) + " " + f.unit_v + "</td></tr>\n";
    }
    h += "</table>\n<p class=\"note\">Předpověď: Open-Meteo (DWD ICON, ECMWF) · Radar: ČHMÚ · "
         "Hranice: Natural Earth</p>\n<br/>&nbsp;<br/>\n</div>\n</body>\n</html>\n";
    return h;
}

// cz/<name>.png from the asset directory (names: [a-z0-9_-]).
static int asset(const std::string& name, std::string& ctype, std::string& body) {
    if (name.empty() || name.size() > 64) return 404;
    for (size_t i = 0; i < name.size(); ++i) {
        char c = name[i];
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.'))
            return 404;
    }
    if (name.find("..") != std::string::npos) return 404;
    if (!read_file((g_asset_dir + "/" + name).c_str(), body, 4 * 1024 * 1024)) return 404;
    ctype = "image/png";
    return 200;
}

int weather_handle(const std::string& path, const std::string& query,
                   std::string& content_type, std::string& body) {
    static const std::string base = "/mbb/weather/v2/";
    if (path.compare(0, base.size(), base) != 0) return 0;
    MutexLock lock(g_weather_mu);
    std::string leaf = path.substr(base.size());
    if (leaf == "today") {
        content_type = "text/xml;charset=utf-8";
        body = today_xml(query);
        return 200;
    }
    if (leaf == "view") {
        content_type = "text/html;charset=utf-8";
        body = view_html(query);
        return 200;
    }
    if (leaf == "cz/radar.png") {
        if (!fetch_radar()) return 404;
        content_type = "image/png";
        body = g_radar.data;
        return 200;
    }
    if (leaf.compare(0, 3, "cz/") == 0) return asset(leaf.substr(3), content_type, body);
    return 0;
}
