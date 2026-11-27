// http_util.h — HTTP/1.1 and socket helpers shared by the backend's servers
// (traffic/POI port, Audi connect relay) and its HTTPS client: header blocks,
// request reading, gzip, plain sockets.
#pragma once

#include <string>

// ---- strings / header blocks ("Name: value\r\n..." without the first line) --

std::string str_lower(const std::string& s);
// Is s one of the strings of the NULL-terminated list?
bool str_in_list(const std::string& s, const char* const* list);
// Trimmed value of header `name` (case-insensitive), "" if absent.
std::string http_header(const std::string& block, const char* name);
// Next "Name: value" line from *pos on: the lower-cased name and the whole
// line. False at the end of the block.
bool http_next_header(const std::string& block, size_t* pos, std::string& name,
                      std::string& line);
// The block's lines minus those whose (lower-case) name is in the
// NULL-terminated `drop` list, each ending in "\r\n".
std::string http_filter_headers(const std::string& block, const char* const* drop);

// ---- gzip (zlib) ------------------------------------------------------------

// Inflate a gzip or zlib stream (<= 32 MiB). False on a corrupt stream.
bool gunzip(const std::string& in, std::string& out);
bool gzip(const std::string& in, std::string& out);
// Body of a chunked transfer.
std::string http_dechunk(const std::string& in);

// ---- sockets ----------------------------------------------------------------

// Listening TCP socket on bind_ip:port (0.0.0.0 if bind_ip does not parse),
// or -1 (logged).
int  net_listen(const char* bind_ip, int port, int backlog);
bool net_send_all(int fd, const char* p, size_t n);
inline bool net_send_all(int fd, const std::string& s) { return net_send_all(fd, s.data(), s.size()); }
// Receive and send timeouts on a socket.
void net_set_timeouts(int fd, int seconds);

// Read a request line + headers: `headers` gets the header block, `rest` the
// bytes already received after the blank line. False on EOF, a malformed
// request line or more than max_head bytes.
bool http_read_head(int fd, std::string& method, std::string& target,
                    std::string& headers, std::string& rest, size_t max_head);
// Read the body (chunked or Content-Length; none = empty), `have` being the
// bytes already received. False on EOF or more than max bytes.
bool http_read_body(int fd, const std::string& headers, std::string have, size_t max,
                    std::string& out);
