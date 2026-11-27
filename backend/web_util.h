// web_util.h — URL / HTML / text / time helpers shared by the backend's web
// services (POI search, Audi connect relay, Czech news, weather).
#pragma once

#include <string>
#include <ctime>

// Percent-decode a query component ('+' = space, as java.net.URLEncoder emits).
std::string url_decode(const std::string& s);
// Percent-encode everything except RFC 3986 unreserved characters.
std::string url_encode(const std::string& s);
// Decoded value of `name` in an a=1&b=2 query string, "" if absent.
std::string query_param(const std::string& query, const char* name);

// Escape & < > " ' for XML/HTML text and attribute values.
std::string xml_escape(const std::string& s);
// Decode HTML entities (numeric and the common named ones) to UTF-8.
std::string html_unescape(const std::string& s);
// Text content of an HTML fragment: tags dropped, entities decoded, runs of
// whitespace (incl. NBSP) collapsed to one space, trimmed.
std::string html_text(const std::string& fragment);
// windows-1250 (iDNES and other Czech legacy pages) -> UTF-8.
std::string cp1250_to_utf8(const std::string& s);
// Cut UTF-8 text to at most max_bytes on a character boundary, adding "…".
std::string utf8_truncate(const std::string& s, size_t max_bytes);

// JSON string contents: \" \\ and control characters escaped.
std::string json_escape(const std::string& s);
// printf into a std::string (up to 511 bytes).
std::string str_printf(const char* fmt, ...)
#ifdef __GNUC__
    __attribute__((format(printf, 1, 2)))
#endif
    ;
// s without leading/trailing spaces, tabs and line breaks.
std::string trim(const std::string& s);
// Whole file (at most max bytes) into out. False if it cannot be opened.
bool read_file(const char* path, std::string& out, size_t max);
// Write (or append) n bytes to path. False if it cannot be opened.
bool write_file(const char* path, const void* data, size_t n, bool append = false);
inline bool write_file(const std::string& path, const std::string& data, bool append = false) {
    return write_file(path.c_str(), data.data(), data.size(), append);
}

// Wall clock: the RTC if set (it reads 1970 until a GPS fix), otherwise the
// Date of the most recent HTTPS response (advanced by the time since then).
time_t web_now();
// Europe/Prague local time (CET/CEST, EU DST rule) broken down into tm.
void prague_time(time_t t, struct tm* out);

// HTTPS GET of an absolute https:// URL (http:// is tried as https), following
// up to 3 redirects, with browser-like headers (some news sites refuse bare
// clients). Returns the final HTTP status (0 = connection/TLS failure); body
// is de-chunked and gunzipped; content_type gets the Content-Type header.
int web_get(const std::string& url, std::string& body, std::string* content_type = 0);
