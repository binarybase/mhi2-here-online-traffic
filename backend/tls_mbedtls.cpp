// tls_mbedtls.cpp — mbedTLS implementation of TlsStream. Vendored from
// mmi-webradio (common/src/tls_mbedtls.cpp). Links against the same mbedTLS
// static lib already built on the QNX VM (/tmp/libmbedcrypto.a, headers under
// /tmp/mbedtls/). Certificate verification is disabled (VERIFY_NONE) for the
// HERE/Google fetches; tls_stream_create_verified() verifies against a PEM CA
// bundle instead (the MBB relay uses the head unit's own ca-bundle.crt).
#include "tls_stream.h"

#include <cstring>
#include <cstdio>
#include <ctime>
#include <string>

#include <sys/socket.h>
#include <sys/select.h>
#include <sys/time.h>
#include <netdb.h>
#include <arpa/inet.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>

#include "mbedtls/ssl.h"
#include "mbedtls/net_sockets.h"
#include "mbedtls/entropy.h"
#include "mbedtls/ctr_drbg.h"
#include "mbedtls/x509_crt.h"
#include "mbedtls/aes.h"
#include "mbedtls/cipher.h"
#include "mbedtls/ecp.h"

#include "mutex_lock.h"

// Bounded timeouts so a cellular handover (e.g. crossing a border) can never
// hang a connection thread. TCP connect gets its own budget; the TLS
// handshake and every subsequent read/write inherit the socket SO_*TIMEO.
static const int TLS_CONNECT_TIMEOUT_MS = 8000;
static const int TLS_IO_TIMEOUT_MS      = 10000;

// The vendored mbedTLS is built with MBEDTLS_THREADING_C (+ _PTHREAD; the
// vendored mbedtls_config.h says so, keep it that way): DRBG, entropy and RSA
// keys lock themselves, so streams on different threads only share the parsed
// CA bundles below. psa_crypto_init() is never called (TLS 1.2, legacy crypto).
// A few tables are still filled on first use without a lock — every lazily
// initialised static in libmbedcrypto.a (nm: aes_init_done, supported_init x2,
// init_done): fill them before any thread starts.
void tls_init() {
    unsigned char key[16] = {0};
    mbedtls_aes_context aes;
    mbedtls_aes_init(&aes);
    mbedtls_aes_setkey_enc(&aes, key, 128);
    mbedtls_aes_free(&aes);
    mbedtls_ssl_list_ciphersuites();
    mbedtls_cipher_list();
    mbedtls_ecp_grp_id_list();
}

// Verified streams: the head unit's RTC reads 1970 until a GPS fix, so a
// certificate's validity period cannot be judged then. Only in that state the
// expired/not-yet-valid flags are cleared; signature chain to the trusted
// root and the host name are still enforced.
static int verify_cb(void*, mbedtls_x509_crt*, int, uint32_t* flags) {
    if (time(NULL) < 1600000000)
        *flags &= ~(uint32_t)(MBEDTLS_X509_BADCERT_EXPIRED | MBEDTLS_X509_BADCERT_FUTURE);
    return 0;
}

// Parsed CA bundles, shared by all verified streams and kept for the life of
// the process (parsing 20+ RSA certs per connection is slow on the A9).
struct CaBundle { std::string path; mbedtls_x509_crt crt; CaBundle* next; };
static pthread_mutex_t g_ca_mu = PTHREAD_MUTEX_INITIALIZER;
static CaBundle*       g_ca = NULL;

// The parsed PEM bundle at path (loaded on first use). NULL if no certificate
// parsed.
static mbedtls_x509_crt* load_ca_bundle(const char* path) {
    MutexLock lock(g_ca_mu);
    for (CaBundle* b = g_ca; b; b = b->next)
        if (b->path == path) return &b->crt;
    FILE* f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (n <= 0 || n > (1 << 20)) { fclose(f); return NULL; }
    unsigned char* buf = new unsigned char[n + 1];
    size_t got = fread(buf, 1, (size_t)n, f);
    fclose(f);
    buf[got] = 0;
    CaBundle* b = new CaBundle;
    mbedtls_x509_crt_init(&b->crt);
    // PEM input length includes the NUL; >0 = number of certs that failed to
    // parse (tolerated: old/odd entries), <0 = nothing usable.
    int rc = mbedtls_x509_crt_parse(&b->crt, buf, got + 1);
    delete[] buf;
    if (rc < 0 || b->crt.raw.p == NULL) {
        mbedtls_x509_crt_free(&b->crt);
        delete b;
        return NULL;
    }
    b->path = path;
    b->next = g_ca;
    g_ca = b;
    return &b->crt;
}

// Connect with a bounded timeout using a temporarily non-blocking socket.
// Returns true on success; leaves the socket in blocking mode on return.
static bool connect_timeout(int fd, const struct sockaddr* addr,
                            socklen_t addrlen, int timeout_ms) {
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0) return false;
    if (fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) return false;

    int rc = ::connect(fd, addr, addrlen);
    if (rc == 0) {
        fcntl(fd, F_SETFL, flags);         // connected immediately
        return true;
    }
    if (errno != EINPROGRESS) {
        fcntl(fd, F_SETFL, flags);
        return false;
    }

    fd_set wset;
    FD_ZERO(&wset);
    FD_SET(fd, &wset);
    struct timeval tv;
    tv.tv_sec  = timeout_ms / 1000;
    tv.tv_usec = (timeout_ms % 1000) * 1000;
    int sel = select(fd + 1, NULL, &wset, NULL, &tv);
    if (sel <= 0) { fcntl(fd, F_SETFL, flags); return false; }  // timeout/error

    int soerr = 0;
    socklen_t slen = sizeof(soerr);
    if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &soerr, &slen) < 0 || soerr != 0) {
        fcntl(fd, F_SETFL, flags);
        return false;
    }
    fcntl(fd, F_SETFL, flags);             // restore blocking
    return true;
}

class MbedTlsStream : public TlsStream {
public:
    explicit MbedTlsStream(const char* ca_path = NULL)
        : fd_(-1), tls_init_(false), ca_path_(ca_path) { err_[0] = '\0'; }
    ~MbedTlsStream() { close(); }

    bool connect(const char* host, int port, bool use_tls) {
        struct addrinfo hints, *res = NULL;
        memset(&hints, 0, sizeof(hints));
        hints.ai_family = AF_INET;
        hints.ai_socktype = SOCK_STREAM;
        char port_str[8];
        snprintf(port_str, sizeof(port_str), "%d", port);
        err_[0] = '\0';
        if (getaddrinfo(host, port_str, &hints, &res) != 0 || !res) {
            snprintf(err_, sizeof(err_), "%s: DNS lookup failed", host);
            return false;
        }

        fd_ = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
        if (fd_ < 0) { freeaddrinfo(res); return false; }

        if (!connect_timeout(fd_, res->ai_addr, res->ai_addrlen,
                             TLS_CONNECT_TIMEOUT_MS)) {
            snprintf(err_, sizeof(err_), "%s:%d: TCP connect failed", host, port);
            freeaddrinfo(res);
            ::close(fd_); fd_ = -1;
            return false;
        }
        freeaddrinfo(res);

        // Bound every subsequent recv/send (TLS handshake and body reads) so a
        // silent peer after a handover can't wedge the server. A timed-out
        // recv surfaces as MBEDTLS_ERR_SSL_WANT_READ and aborts the request.
        struct timeval iotv;
        iotv.tv_sec  = TLS_IO_TIMEOUT_MS / 1000;
        iotv.tv_usec = (TLS_IO_TIMEOUT_MS % 1000) * 1000;
        setsockopt(fd_, SOL_SOCKET, SO_RCVTIMEO, &iotv, sizeof(iotv));
        setsockopt(fd_, SOL_SOCKET, SO_SNDTIMEO, &iotv, sizeof(iotv));

        if (use_tls) {
            tls_init_ = true;
            mbedtls_ssl_init(&ssl_);
            mbedtls_ssl_config_init(&conf_);
            mbedtls_entropy_init(&entropy_);
            mbedtls_ctr_drbg_init(&ctr_drbg_);
            mbedtls_net_init(&net_ctx_);

            mbedtls_ctr_drbg_seed(&ctr_drbg_, mbedtls_entropy_func, &entropy_, NULL, 0);
            mbedtls_ssl_config_defaults(&conf_, MBEDTLS_SSL_IS_CLIENT,
                MBEDTLS_SSL_TRANSPORT_STREAM, MBEDTLS_SSL_PRESET_DEFAULT);
            if (ca_path_) {
                mbedtls_x509_crt* ca = load_ca_bundle(ca_path_);
                if (!ca) {
                    snprintf(err_, sizeof(err_), "CA bundle %s unusable", ca_path_);
                    close();
                    return false;
                }
                mbedtls_ssl_conf_authmode(&conf_, MBEDTLS_SSL_VERIFY_REQUIRED);
                mbedtls_ssl_conf_ca_chain(&conf_, ca, NULL);
                mbedtls_ssl_conf_verify(&conf_, verify_cb, NULL);
            } else {
                mbedtls_ssl_conf_authmode(&conf_, MBEDTLS_SSL_VERIFY_NONE);
            }
            mbedtls_ssl_conf_rng(&conf_, mbedtls_ctr_drbg_random, &ctr_drbg_);
            mbedtls_ssl_setup(&ssl_, &conf_);
            mbedtls_ssl_set_hostname(&ssl_, host);

            net_ctx_.fd = fd_;
            mbedtls_ssl_set_bio(&ssl_, &net_ctx_, mbedtls_net_send, mbedtls_net_recv, NULL);

            int ret = mbedtls_ssl_handshake(&ssl_);
            if (ret != 0) {
                snprintf(err_, sizeof(err_), "%s: handshake -0x%04x, verify flags 0x%x",
                         host, (unsigned)-ret, (unsigned)mbedtls_ssl_get_verify_result(&ssl_));
                close();
                return false;
            }
        }
        return true;
    }

    bool write_all(const void* data, size_t len) {
        const uint8_t* p = (const uint8_t*)data;
        size_t done = 0;
        while (done < len) {
            int n;
            if (tls_init_)
                n = mbedtls_ssl_write(&ssl_, p + done, len - done);
            else
                n = send(fd_, (const char*)(p + done), len - done, 0);
            if (n <= 0) return false;
            done += n;
        }
        return true;
    }

    int read(void* buf, size_t len) {
        if (tls_init_)
            return mbedtls_ssl_read(&ssl_, (uint8_t*)buf, len);
        return recv(fd_, buf, len, 0);
    }

    int socket_fd() const { return fd_; }

    const char* error() const { return err_; }

    void close() {
        if (tls_init_) {
            mbedtls_ssl_close_notify(&ssl_);
            mbedtls_ssl_free(&ssl_);
            mbedtls_ssl_config_free(&conf_);
            mbedtls_entropy_free(&entropy_);
            mbedtls_ctr_drbg_free(&ctr_drbg_);
            mbedtls_net_free(&net_ctx_);
            tls_init_ = false;
        }
        if (fd_ >= 0) {
            ::close(fd_);
            fd_ = -1;
        }
    }

private:
    int fd_;
    bool tls_init_;
    const char* ca_path_;      // NULL = no certificate verification
    mbedtls_ssl_context ssl_;
    mbedtls_ssl_config conf_;
    mbedtls_entropy_context entropy_;
    mbedtls_ctr_drbg_context ctr_drbg_;
    mbedtls_net_context net_ctx_;
    char err_[160];
};

TlsStream* tls_stream_create() {
    return new MbedTlsStream();
}

TlsStream* tls_stream_create_verified(const char* ca_bundle_path) {
    return new MbedTlsStream(ca_bundle_path);
}
