// https_client.cpp — see https_client.h.
#include "https_client.h"
#include "http_util.h"
#include "mutex_lock.h"
#include "tls_stream.h"
#include "util.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>

static pthread_mutex_t g_time_mu = PTHREAD_MUTEX_INITIALIZER;
static time_t g_server_time = 0;   // the latest reply's Date
static long   g_server_mono = 0;   // mono_s() when it arrived

time_t https_server_time(void) {
    MutexLock lock(g_time_mu);
    return g_server_time ? g_server_time + (time_t) (mono_s() - g_server_mono) : 0;
}

int https_exchange(const char* host, const char* method, const char* path,
                   const std::string& headers, const std::string& body, const char* ca_bundle,
                   std::string& status_line, std::string& resp_headers, std::string& out) {
    status_line.clear();
    resp_headers.clear();
    out.clear();

    TlsStream* s = ca_bundle ? tls_stream_create_verified(ca_bundle) : tls_stream_create();
    if (!s) return 0;
    if (!s->connect(host, 443, true)) { status_line = s->error(); s->close(); delete s; return 0; }

    std::string req;
    req.reserve(strlen(path) + headers.size() + 160);
    req += method; req += " "; req += path; req += " HTTP/1.1\r\n";
    req += "Host: "; req += host; req += "\r\n";
    req += headers;
    req += "Accept-Encoding: gzip\r\nConnection: close\r\n";
    if (!body.empty() || (strcmp(method, "GET") != 0 && strcmp(method, "HEAD") != 0)) {
        char cl[64];
        snprintf(cl, sizeof(cl), "Content-Length: %lu\r\n", (unsigned long) body.size());
        req += cl;
    }
    req += "\r\n";
    if (!s->write_all(req.data(), req.size()) ||
        (!body.empty() && !s->write_all(body.data(), body.size()))) {
        status_line = "send failed";
        s->close(); delete s; return 0;
    }

    std::string resp;
    resp.reserve(256 * 1024);              // typical gzipped HERE payload
    char buf[16384];
    for (;;) {
        int r = s->read(buf, sizeof(buf));
        if (r <= 0) break;
        resp.append(buf, (size_t) r);
        if (resp.size() > (8u << 20)) break;   // 8 MiB guard
    }
    s->close();
    delete s;
    if (resp.empty()) { status_line = "no reply"; return 0; }

    size_t sp = resp.find(' ');
    int status = sp == std::string::npos ? 0 : atoi(resp.c_str() + sp + 1);
    size_t he = resp.find("\r\n\r\n");
    if (he == std::string::npos) return status;
    size_t sl = resp.find("\r\n");
    status_line = resp.substr(0, sl);
    resp_headers = sl < he ? resp.substr(sl + 2, he - sl - 2) : std::string();
    resp.erase(0, he + 4);                 // the payload, without a multi-MB copy

    // The reply's Date is the backend's wall clock until the RTC is set.
    long t = parse_rfc822(http_header(resp_headers, "Date").c_str());
    if (t > 0) {
        MutexLock lock(g_time_mu);
        g_server_time = (time_t) t;
        g_server_mono = mono_s();
    }

    if (str_lower(http_header(resp_headers, "Transfer-Encoding")).find("chunked") != std::string::npos) {
        out = http_dechunk(resp);
    } else {
        std::string cl = http_header(resp_headers, "Content-Length");
        long n = cl.empty() ? -1 : atol(cl.c_str());
        if (n >= 0 && (size_t) n <= resp.size()) resp.resize((size_t) n);
        out.swap(resp);
    }
    // Content-Encoding applies before chunking, so inflate afterwards. On
    // failure the raw bytes stay (the caller's parse then fails cleanly).
    std::string ce = str_lower(http_header(resp_headers, "Content-Encoding"));
    if (ce.find("gzip") != std::string::npos || ce.find("deflate") != std::string::npos) {
        std::string inflated;
        if (gunzip(out, inflated)) out.swap(inflated);
    }
    return status;
}

static int request(const char* host, const char* method, const char* path,
                   const char* content_type, const std::string& body, std::string& out,
                   const char* extra_headers) {
    std::string headers = "User-Agent: mhi2-traffic/1.0\r\nAccept: application/json\r\n";
    if (content_type) {
        headers += "Content-Type: ";
        headers += content_type;
        headers += "\r\n";
    }
    if (extra_headers) headers += extra_headers;
    std::string status_line, resp_headers;
    return https_exchange(host, method, path, headers, body, NULL, status_line, resp_headers, out);
}

int https_get(const char* host, const char* path, std::string& out, const char* extra_headers) {
    return request(host, "GET", path, NULL, std::string(), out, extra_headers);
}

int https_post(const char* host, const char* path, const char* content_type,
               const std::string& body, std::string& out, const char* extra_headers) {
    return request(host, "POST", path, content_type, body, out, extra_headers);
}
