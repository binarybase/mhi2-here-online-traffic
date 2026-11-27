// tls_stream.h — abstract TLS/plain TCP stream. Vendored from mmi-webradio
// (common/include/common/tls_stream.h) so the traffic backend reuses the same
// mbedTLS wrapper already built for the QNX head unit.
#pragma once

#include <cstdint>
#include <cstddef>

class TlsStream {
public:
    virtual ~TlsStream() {}

    // Connect to host:port. If use_tls, perform TLS handshake.
    virtual bool connect(const char* host, int port, bool use_tls) = 0;

    // Send all bytes (blocking).
    virtual bool write_all(const void* data, size_t len) = 0;

    // Read up to len bytes. Returns bytes read, 0 on EOF, <0 on error.
    virtual int read(void* buf, size_t len) = 0;

    // Get the underlying socket fd (for poll).
    virtual int socket_fd() const = 0;

    // Why connect() failed (DNS, TCP, CA bundle, or handshake error with
    // mbedTLS verify flags); "" after a successful connect().
    virtual const char* error() const = 0;

    // Close connection and free resources.
    virtual void close() = 0;
};

// Factory — implemented in tls_mbedtls.cpp.
TlsStream* tls_stream_create();

// Like tls_stream_create(), but the TLS handshake verifies the server chain
// against the PEM CA bundle at ca_bundle_path (parsed once, then cached) and
// the certificate name against the host passed to connect(). connect() fails
// if the bundle has no usable certificate or verification fails.
TlsStream* tls_stream_create_verified(const char* ca_bundle_path);

// Fill mbedTLS's lazily built tables. Call once before starting threads.
void tls_init();
