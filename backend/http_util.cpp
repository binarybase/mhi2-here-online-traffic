// http_util.cpp — see http_util.h.
#include "http_util.h"
#include "log.h"

#include <cctype>
#include <cerrno>
#include <cstdlib>
#include <cstring>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <zlib.h>

std::string str_lower(const std::string& s) {
    std::string o(s);
    for (size_t i = 0; i < o.size(); ++i) o[i] = (char) tolower((unsigned char) o[i]);
    return o;
}

bool str_in_list(const std::string& s, const char* const* list) {
    for (int i = 0; list[i]; ++i) if (s == list[i]) return true;
    return false;
}

bool http_next_header(const std::string& block, size_t* pos, std::string& name,
                      std::string& line) {
    while (*pos < block.size()) {
        size_t eol = block.find("\r\n", *pos);
        if (eol == std::string::npos) eol = block.size();
        line = block.substr(*pos, eol - *pos);
        *pos = eol + 2;
        size_t colon = line.find(':');
        if (colon != std::string::npos) {
            name = str_lower(line.substr(0, colon));
            return true;
        }
    }
    return false;
}

std::string http_header(const std::string& block, const char* name) {
    std::string want = str_lower(name), n, line;
    size_t pos = 0;
    while (http_next_header(block, &pos, n, line)) {
        if (n != want) continue;
        size_t b = line.find_first_not_of(" \t", line.find(':') + 1);
        size_t e = line.find_last_not_of(" \t");
        return b == std::string::npos ? std::string() : line.substr(b, e - b + 1);
    }
    return "";
}

std::string http_filter_headers(const std::string& block, const char* const* drop) {
    std::string out, name, line;
    size_t pos = 0;
    while (http_next_header(block, &pos, name, line)) {
        if (!str_in_list(name, drop)) out += line + "\r\n";
    }
    return out;
}

bool gunzip(const std::string& in, std::string& out) {
    out.clear();
    if (in.empty()) return false;
    // gzip carries the inflated size (mod 2^32) in its last 4 bytes: reserve it
    // so multi-MB HERE payloads don't reallocate their way up.
    if (in.size() > 18 && (unsigned char) in[0] == 0x1f && (unsigned char) in[1] == 0x8b) {
        size_t n = in.size();
        unsigned int isize = (unsigned int) (unsigned char) in[n - 4] |
                             ((unsigned int) (unsigned char) in[n - 3] << 8) |
                             ((unsigned int) (unsigned char) in[n - 2] << 16) |
                             ((unsigned int) (unsigned char) in[n - 1] << 24);
        if (isize > 0 && isize <= (32u << 20)) out.reserve(isize);
    }
    z_stream zs;
    memset(&zs, 0, sizeof(zs));
    if (inflateInit2(&zs, 15 + 32) != Z_OK) return false;   // +32: gzip or zlib header
    zs.next_in = (Bytef*) in.data();
    zs.avail_in = (uInt) in.size();
    char buf[16384];
    int ret;
    do {
        zs.next_out = (Bytef*) buf;
        zs.avail_out = sizeof(buf);
        ret = inflate(&zs, Z_NO_FLUSH);
        if (ret != Z_OK && ret != Z_STREAM_END && ret != Z_BUF_ERROR) break;
        out.append(buf, sizeof(buf) - zs.avail_out);
        if (out.size() > (32u << 20)) { ret = Z_DATA_ERROR; break; }
    } while (ret != Z_STREAM_END && zs.avail_in > 0);
    inflateEnd(&zs);
    return ret == Z_STREAM_END;
}

bool gzip(const std::string& in, std::string& out) {
    out.clear();
    z_stream zs;
    memset(&zs, 0, sizeof(zs));
    if (deflateInit2(&zs, Z_DEFAULT_COMPRESSION, Z_DEFLATED, 15 + 16, 8,   // +16: gzip header
                     Z_DEFAULT_STRATEGY) != Z_OK) return false;
    zs.next_in = (Bytef*) in.data();
    zs.avail_in = (uInt) in.size();
    char buf[8192];
    int rc;
    do {
        zs.next_out = (Bytef*) buf;
        zs.avail_out = sizeof(buf);
        rc = deflate(&zs, Z_FINISH);
        if (rc != Z_OK && rc != Z_STREAM_END) { deflateEnd(&zs); return false; }
        out.append(buf, sizeof(buf) - zs.avail_out);
    } while (rc != Z_STREAM_END);
    deflateEnd(&zs);
    return true;
}

std::string http_dechunk(const std::string& in) {
    std::string out;
    size_t p = 0;
    while (p < in.size()) {
        size_t eol = in.find("\r\n", p);
        if (eol == std::string::npos) break;
        long n = strtol(in.c_str() + p, NULL, 16);       // stops at ';' extensions
        if (n <= 0) break;                                // 0 chunk = end
        size_t start = eol + 2;
        if (start + (size_t) n > in.size()) { out.append(in, start, std::string::npos); break; }
        out.append(in, start, (size_t) n);
        p = start + (size_t) n + 2;                       // data + CRLF
    }
    return out;
}

int net_listen(const char* bind_ip, int port, int backlog) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) { log_msg("socket() failed: %s", strerror(errno)); return -1; }
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons((unsigned short) port);
    addr.sin_addr.s_addr = inet_addr(bind_ip);
    if (addr.sin_addr.s_addr == INADDR_NONE) addr.sin_addr.s_addr = INADDR_ANY;
    if (bind(fd, (struct sockaddr*) &addr, sizeof(addr)) < 0 || listen(fd, backlog) < 0) {
        log_msg("listen on %s:%d failed: %s", bind_ip, port, strerror(errno));
        close(fd);
        return -1;
    }
    return fd;
}

bool net_send_all(int fd, const char* p, size_t n) {
    while (n) {
        ssize_t w = send(fd, p, n, 0);
        if (w <= 0) return false;
        p += w;
        n -= (size_t) w;
    }
    return true;
}

void net_set_timeouts(int fd, int seconds) {
    struct timeval tv;
    tv.tv_sec = seconds;
    tv.tv_usec = 0;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
}

static bool recv_more(int fd, std::string& buf) {
    char tmp[8192];
    ssize_t r = recv(fd, tmp, sizeof(tmp), 0);
    if (r <= 0) return false;
    buf.append(tmp, (size_t) r);
    return true;
}

bool http_read_head(int fd, std::string& method, std::string& target,
                    std::string& headers, std::string& rest, size_t max_head) {
    std::string buf;
    size_t end;
    while ((end = buf.find("\r\n\r\n")) == std::string::npos) {
        if (buf.size() > max_head || !recv_more(fd, buf)) return false;
    }
    size_t l1 = buf.find("\r\n");
    std::string line = buf.substr(0, l1);
    size_t s1 = line.find(' '), s2 = line.rfind(' ');
    if (s1 == std::string::npos || s2 <= s1) return false;
    method = line.substr(0, s1);
    target = line.substr(s1 + 1, s2 - s1 - 1);
    headers = l1 < end ? buf.substr(l1 + 2, end - l1 - 2) : std::string();
    rest = buf.substr(end + 4);
    return true;
}

bool http_read_body(int fd, const std::string& headers, std::string have, size_t max,
                    std::string& out) {
    out.clear();
    if (str_lower(http_header(headers, "Transfer-Encoding")).find("chunked") == std::string::npos) {
        long clen = atol(http_header(headers, "Content-Length").c_str());
        if (clen < 0 || (size_t) clen > max) return false;
        while (have.size() < (size_t) clen)
            if (!recv_more(fd, have)) return false;
        out = have.substr(0, (size_t) clen);
        return true;
    }
    // Chunked (the head unit streams the voice upload while encoding).
    for (;;) {
        size_t eol = have.find("\r\n");
        if (eol == std::string::npos) {
            if (!recv_more(fd, have)) return false;
            continue;
        }
        long n = strtol(have.c_str(), NULL, 16);
        if (n < 0 || out.size() + (size_t) n > max) return false;
        size_t next = eol + 2 + (size_t) n + 2;
        while (have.size() < next)
            if (!recv_more(fd, have)) return false;
        if (n == 0) return true;
        out.append(have, eol + 2, (size_t) n);
        have.erase(0, next);
    }
}
