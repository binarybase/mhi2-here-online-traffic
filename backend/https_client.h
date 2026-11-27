// https_client.h — HTTPS/1.1 client over the vendored mbedTLS (tls_stream.h)
// used for every outbound call: HERE traffic, Google (OAuth, Speech-to-Text,
// Places), Open-Meteo, ČHMÚ, news sites and the VW MBB relay. One request per
// connection ("Connection: close"); replies are de-chunked and gunzipped.
#pragma once

#include <string>
#include <ctime>

// Raw exchange: sends `<method> <path> HTTP/1.1`, Host, `headers` (complete
// "Name: value\r\n" lines), Accept-Encoding: gzip, Connection: close,
// Content-Length and `body`. ca_bundle = PEM bundle to verify the server
// against, or NULL. Returns the status code with the status line, the
// response header block and the decoded body; 0 = no connection, TLS failure
// or no reply, with status_line saying which.
int https_exchange(const char* host, const char* method, const char* path,
                   const std::string& headers, const std::string& body, const char* ca_bundle,
                   std::string& status_line, std::string& resp_headers, std::string& out);

// GET / POST https://<host><path> with a JSON Accept; extra_headers = complete
// "Name: value\r\n" lines or NULL. Returns the HTTP status, 0 on failure.
int https_get(const char* host, const char* path, std::string& out,
              const char* extra_headers = NULL);
int https_post(const char* host, const char* path, const char* content_type,
               const std::string& body, std::string& out, const char* extra_headers = NULL);

// UTC wall clock from the most recent reply's Date header, advanced by the
// time since it arrived; 0 before the first one. The head unit's RTC reads
// ~1970 until a GPS fix (see web_now()).
time_t https_server_time(void);
