// web_util.cpp — see web_util.h.
#include "web_util.h"
#include "http_util.h"
#include "https_client.h"
#include "util.h"

#include <cctype>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <strings.h>
#include <time.h>

std::string url_decode(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        char c = s[i];
        if (c == '+') { out += ' '; continue; }
        if (c == '%' && i + 2 < s.size() && isxdigit((unsigned char) s[i + 1]) &&
            isxdigit((unsigned char) s[i + 2])) {
            out += (char) strtol(s.substr(i + 1, 2).c_str(), NULL, 16);
            i += 2;
            continue;
        }
        out += c;
    }
    return out;
}

std::string url_encode(const std::string& s) {
    static const char* hex = "0123456789ABCDEF";
    std::string out;
    for (size_t i = 0; i < s.size(); ++i) {
        unsigned char c = (unsigned char) s[i];
        if (isalnum(c) || c == '-' || c == '.' || c == '_' || c == '~') {
            out += (char) c;
        } else {
            out += '%';
            out += hex[c >> 4];
            out += hex[c & 15];
        }
    }
    return out;
}

std::string query_param(const std::string& query, const char* name) {
    size_t nlen = strlen(name), pos = 0;
    while (pos <= query.size()) {
        size_t amp = query.find('&', pos);
        if (amp == std::string::npos) amp = query.size();
        if (amp - pos > nlen && query.compare(pos, nlen, name) == 0 && query[pos + nlen] == '=')
            return url_decode(query.substr(pos + nlen + 1, amp - pos - nlen - 1));
        pos = amp + 1;
    }
    return "";
}

std::string xml_escape(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 16);
    for (size_t i = 0; i < s.size(); ++i) {
        char c = s[i];
        switch (c) {
        case '&':  out += "&amp;";  break;
        case '<':  out += "&lt;";   break;
        case '>':  out += "&gt;";   break;
        case '"':  out += "&quot;"; break;
        case '\'': out += "&apos;"; break;
        default:
            if ((unsigned char) c >= 0x20 || c == '\t' || c == '\n') out += c;
        }
    }
    return out;
}

static void put_utf8(std::string& out, unsigned cp) {
    if (cp < 0x80) {
        out += (char) cp;
    } else if (cp < 0x800) {
        out += (char) (0xC0 | (cp >> 6));
        out += (char) (0x80 | (cp & 0x3F));
    } else if (cp < 0x10000) {
        out += (char) (0xE0 | (cp >> 12));
        out += (char) (0x80 | ((cp >> 6) & 0x3F));
        out += (char) (0x80 | (cp & 0x3F));
    } else {
        out += (char) (0xF0 | (cp >> 18));
        out += (char) (0x80 | ((cp >> 12) & 0x3F));
        out += (char) (0x80 | ((cp >> 6) & 0x3F));
        out += (char) (0x80 | (cp & 0x3F));
    }
}

std::string html_unescape(const std::string& s) {
    // Named entities seen in Czech news markup; anything else is kept as-is.
    static const struct { const char* name; unsigned cp; } named[] = {
        {"amp", '&'}, {"lt", '<'}, {"gt", '>'}, {"quot", '"'}, {"apos", '\''},
        {"nbsp", 0xA0}, {"ndash", 0x2013}, {"mdash", 0x2014}, {"hellip", 0x2026},
        {"lsquo", 0x2018}, {"rsquo", 0x2019}, {"sbquo", 0x201A}, {"ldquo", 0x201C},
        {"rdquo", 0x201D}, {"bdquo", 0x201E}, {"laquo", 0xAB}, {"raquo", 0xBB},
        {"copy", 0xA9}, {"reg", 0xAE}, {"deg", 0xB0}, {"times", 0xD7}, {"euro", 0x20AC},
        {"shy", 0}, {"zwnj", 0}, {NULL, 0} };
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] != '&') { out += s[i]; continue; }
        size_t semi = s.find(';', i);
        if (semi == std::string::npos || semi - i > 10) { out += '&'; continue; }
        std::string ent = s.substr(i + 1, semi - i - 1);
        unsigned cp = 0;
        bool ok = false;
        if (!ent.empty() && ent[0] == '#') {
            cp = (unsigned) (ent.size() > 1 && (ent[1] == 'x' || ent[1] == 'X')
                                 ? strtoul(ent.c_str() + 2, NULL, 16)
                                 : strtoul(ent.c_str() + 1, NULL, 10));
            ok = cp > 0 && cp < 0x110000;
        } else {
            for (int k = 0; named[k].name; ++k)
                if (ent == named[k].name) { cp = named[k].cp; ok = true; break; }
        }
        if (!ok) { out += '&'; continue; }
        if (cp) put_utf8(out, cp);
        i = semi;
    }
    return out;
}

std::string html_text(const std::string& fragment) {
    std::string no_tags;
    no_tags.reserve(fragment.size());
    bool in_tag = false;
    for (size_t i = 0; i < fragment.size(); ++i) {
        char c = fragment[i];
        if (c == '<') { in_tag = true; no_tags += ' '; continue; }
        if (c == '>' && in_tag) { in_tag = false; continue; }
        if (!in_tag) no_tags += c;
    }
    std::string t = html_unescape(no_tags), out;
    out.reserve(t.size());
    bool space = true;   // drops leading whitespace
    for (size_t i = 0; i < t.size(); ++i) {
        unsigned char c = (unsigned char) t[i];
        bool ws = c == ' ' || c == '\t' || c == '\n' || c == '\r';
        if (c == 0xC2 && i + 1 < t.size() && (unsigned char) t[i + 1] == 0xA0) { ws = true; ++i; }
        if (ws) {
            if (!space) out += ' ';
            space = true;
        } else {
            out += (char) c;
            space = false;
        }
    }
    if (!out.empty() && out[out.size() - 1] == ' ') out.resize(out.size() - 1);
    // Tag removal left a space before punctuation ("<b>text</b>." -> "text .").
    std::string fixed;
    fixed.reserve(out.size());
    for (size_t i = 0; i < out.size(); ++i) {
        if (out[i] == ' ' && i + 1 < out.size() && strchr(".,;:!?)", out[i + 1])) continue;
        fixed += out[i];
    }
    return fixed;
}

std::string cp1250_to_utf8(const std::string& s) {
    // windows-1250 0x80..0xFF (0 = undefined).
    static const unsigned short hi[128] = {
        0x20AC, 0, 0x201A, 0, 0x201E, 0x2026, 0x2020, 0x2021, 0, 0x2030, 0x0160, 0x2039,
        0x015A, 0x0164, 0x017D, 0x0179, 0, 0x2018, 0x2019, 0x201C, 0x201D, 0x2022, 0x2013,
        0x2014, 0, 0x2122, 0x0161, 0x203A, 0x015B, 0x0165, 0x017E, 0x017A, 0x00A0, 0x02C7,
        0x02D8, 0x0141, 0x00A4, 0x0104, 0x00A6, 0x00A7, 0x00A8, 0x00A9, 0x015E, 0x00AB,
        0x00AC, 0x00AD, 0x00AE, 0x017B, 0x00B0, 0x00B1, 0x02DB, 0x0142, 0x00B4, 0x00B5,
        0x00B6, 0x00B7, 0x00B8, 0x0105, 0x015F, 0x00BB, 0x013D, 0x02DD, 0x013E, 0x017C,
        0x0154, 0x00C1, 0x00C2, 0x0102, 0x00C4, 0x0139, 0x0106, 0x00C7, 0x010C, 0x00C9,
        0x0118, 0x00CB, 0x011A, 0x00CD, 0x00CE, 0x010E, 0x0110, 0x0143, 0x0147, 0x00D3,
        0x00D4, 0x0150, 0x00D6, 0x00D7, 0x0158, 0x016E, 0x00DA, 0x0170, 0x00DC, 0x00DD,
        0x0162, 0x00DF, 0x0155, 0x00E1, 0x00E2, 0x0103, 0x00E4, 0x013A, 0x0107, 0x00E7,
        0x010D, 0x00E9, 0x0119, 0x00EB, 0x011B, 0x00ED, 0x00EE, 0x010F, 0x0111, 0x0144,
        0x0148, 0x00F3, 0x00F4, 0x0151, 0x00F6, 0x00F7, 0x0159, 0x016F, 0x00FA, 0x0171,
        0x00FC, 0x00FD, 0x0163, 0x02D9 };
    std::string out;
    out.reserve(s.size() + s.size() / 8);
    for (size_t i = 0; i < s.size(); ++i) {
        unsigned char c = (unsigned char) s[i];
        if (c < 0x80) out += (char) c;
        else if (hi[c - 0x80]) put_utf8(out, hi[c - 0x80]);
        else out += '?';
    }
    return out;
}

std::string utf8_truncate(const std::string& s, size_t max_bytes) {
    if (s.size() <= max_bytes) return s;
    size_t n = max_bytes;
    while (n > 0 && ((unsigned char) s[n] & 0xC0) == 0x80) --n;   // not mid-sequence
    size_t sp = s.rfind(' ', n);
    if (sp != std::string::npos && n - sp < 40) n = sp;            // prefer a word break
    return s.substr(0, n) + "\xE2\x80\xA6";
}

time_t web_now() {
    time_t now = time(NULL);
    if (now >= 1600000000) return now;
    time_t server = https_server_time();
    return server ? server : now;
}

void prague_time(time_t t, struct tm* out) {
    struct tm u;
    gmtime_r(&t, &u);
    int y = u.tm_year + 1900;
    // EU: CEST from the last Sunday of March to the last Sunday of October,
    // switching at 01:00 UTC.
    int mar = 31 - (5 * y / 4 + 4) % 7, oct = 31 - (5 * y / 4 + 1) % 7;
    time_t start = (time_t) (days_from_civil(y, 3, mar) * 86400L + 3600);
    time_t end = (time_t) (days_from_civil(y, 10, oct) * 86400L + 3600);
    time_t local = t + ((t >= start && t < end) ? 7200 : 3600);
    gmtime_r(&local, out);
}

int web_get(const std::string& start_url, std::string& body, std::string* content_type) {
    static const char* headers =
        "User-Agent: Mozilla/5.0 (Macintosh; Intel Mac OS X 14_0) AppleWebKit/605.1.15 "
        "(KHTML, like Gecko) Version/17.0 Safari/605.1.15\r\n"
        "Accept: text/html,application/xhtml+xml,application/xml,*/*\r\n"
        "Accept-Language: cs-CZ,cs;q=0.9,en;q=0.5\r\n";
    std::string url = start_url;
    body.clear();
    for (int hop = 0; hop < 4; ++hop) {
        size_t scheme = url.find("://");
        if (scheme == std::string::npos) return 0;
        size_t slash = url.find('/', scheme + 3);
        std::string host = url.substr(scheme + 3, slash == std::string::npos ? std::string::npos
                                                                              : slash - scheme - 3);
        std::string path = slash == std::string::npos ? "/" : url.substr(slash);
        size_t colon = host.find(':');
        if (colon != std::string::npos) host.resize(colon);   // https_exchange is :443 only
        std::string status_line, rh;
        int status = https_exchange(host.c_str(), "GET", path.c_str(), headers, std::string(),
                                    NULL, status_line, rh, body);
        if (content_type) *content_type = http_header(rh, "Content-Type");
        if (status < 300 || status >= 400) return status;
        std::string loc = http_header(rh, "Location");
        if (loc.empty()) return status;
        if (loc.compare(0, 4, "http") == 0) url = loc;
        else if (!loc.empty() && loc[0] == '/') url = url.substr(0, slash) + loc;
        else return status;
    }
    return 0;
}

std::string json_escape(const std::string& in) {
    std::string out;
    for (size_t i = 0; i < in.size(); ++i) {
        unsigned char c = (unsigned char) in[i];
        if (c == '"' || c == '\\') { out += '\\'; out += (char) c; }
        else if (c < 0x20) { char u[8]; snprintf(u, sizeof(u), "\\u%04x", c); out += u; }
        else out += (char) c;
    }
    return out;
}

std::string str_printf(const char* fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    return buf;
}

std::string trim(const std::string& s) {
    size_t b = s.find_first_not_of(" \t\r\n"), e = s.find_last_not_of(" \t\r\n");
    return b == std::string::npos ? std::string() : s.substr(b, e - b + 1);
}

bool read_file(const char* path, std::string& out, size_t max) {
    out.clear();
    FILE* f = path && *path ? fopen(path, "rb") : NULL;
    if (!f) return false;
    char b[8192];
    size_t n;
    while ((n = fread(b, 1, sizeof(b), f)) > 0 && out.size() < max) out.append(b, n);
    fclose(f);
    if (out.size() > max) out.resize(max);
    return true;
}

bool write_file(const char* path, const void* data, size_t n, bool append) {
    FILE* f = fopen(path, append ? "ab" : "wb");
    if (!f) return false;
    bool ok = fwrite(data, 1, n, f) == n;
    fclose(f);
    return ok;
}
