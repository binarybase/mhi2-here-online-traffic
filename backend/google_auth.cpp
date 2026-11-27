// google_auth.cpp — see google_auth.h. Service-account flow per Google's
// "OAuth 2.0 for Server to Server Applications": JWT {iss, scope, aud, iat,
// exp} signed RS256 with the account's private key, POSTed to token_uri as
// grant_type=urn:ietf:params:oauth:grant-type:jwt-bearer.
#include "google_auth.h"
#include "https_client.h"
#include "json_util.h"
#include "mutex_lock.h"
#include "util.h"
#include "web_util.h"

#include <cstdio>
#include <cstdlib>

#include "mbedtls/ctr_drbg.h"
#include "mbedtls/entropy.h"
#include "mbedtls/pk.h"
#include "mbedtls/sha256.h"

static const char* SCOPE = "https://www.googleapis.com/auth/cloud-platform";
static const long  TOKEN_LIFETIME_S = 3600;   // Google's maximum
static const long  TOKEN_MARGIN_S = 120;      // refresh this long before expiry

static std::string g_sa_email, g_sa_pem, g_token_uri, g_token_host, g_token_path;
// Guards the token and rs256()'s RNG; held while a token is fetched, so
// concurrent callers wait for it instead of fetching their own.
static pthread_mutex_t g_token_mu = PTHREAD_MUTEX_INITIALIZER;
static std::string g_token;                   // cached access token (never logged)
static long        g_token_expiry = 0;        // mono_s()

static std::string b64url(const unsigned char* d, size_t n) {
    std::string out(n * 4 / 3 + 4, '\0');
    out.resize(b64_encode(d, n, &out[0], out.size(), 1));
    return out;
}

static std::string b64url(const std::string& s) {
    return b64url((const unsigned char*) s.data(), s.size());
}

// RS256 = RSASSA-PKCS1-v1_5 over SHA-256, base64url-encoded.
static bool rs256(const std::string& msg, std::string& sig_b64, std::string& err) {
    static bool rng_ready = false;
    static mbedtls_entropy_context entropy;
    static mbedtls_ctr_drbg_context drbg;
    if (!rng_ready) {
        mbedtls_entropy_init(&entropy);
        mbedtls_ctr_drbg_init(&drbg);
        if (mbedtls_ctr_drbg_seed(&drbg, mbedtls_entropy_func, &entropy, NULL, 0) != 0) {
            err = "RNG seed failed";
            return false;
        }
        rng_ready = true;
    }
    mbedtls_pk_context pk;
    mbedtls_pk_init(&pk);
    // PEM input length must include the terminating NUL.
    if (mbedtls_pk_parse_key(&pk, (const unsigned char*) g_sa_pem.c_str(), g_sa_pem.size() + 1,
                             NULL, 0, mbedtls_ctr_drbg_random, &drbg) != 0) {
        mbedtls_pk_free(&pk);
        err = "service-account private_key does not parse";
        return false;
    }
    unsigned char hash[32];
    unsigned char sig[MBEDTLS_PK_SIGNATURE_MAX_SIZE];
    size_t slen = 0;
    int rc = mbedtls_sha256((const unsigned char*) msg.data(), msg.size(), hash, 0);
    if (rc == 0)
        rc = mbedtls_pk_sign(&pk, MBEDTLS_MD_SHA256, hash, sizeof(hash), sig, sizeof(sig), &slen,
                             mbedtls_ctr_drbg_random, &drbg);
    mbedtls_pk_free(&pk);
    if (rc != 0) { err = "RS256 signing failed"; return false; }
    sig_b64 = b64url(sig, slen);
    return true;
}

static bool fetch_token(std::string& err) {
    // Two tries: an invalid_grant on the first is usually iat/exp from an
    // unset RTC; that reply's Date header has corrected web_now() by then.
    for (int attempt = 0; attempt < 2; ++attempt) {
        long now = (long) web_now();
        char claims[512];
        snprintf(claims, sizeof(claims),
            "{\"iss\":\"%s\",\"scope\":\"%s\",\"aud\":\"%s\",\"iat\":%ld,\"exp\":%ld}",
            g_sa_email.c_str(), SCOPE, g_token_uri.c_str(), now, now + TOKEN_LIFETIME_S);
        std::string jwt = b64url("{\"alg\":\"RS256\",\"typ\":\"JWT\"}") + "." + b64url(claims);
        std::string sig;
        if (!rs256(jwt, sig, err)) return false;
        std::string body =
            "grant_type=urn%3Aietf%3Aparams%3Aoauth%3Agrant-type%3Ajwt-bearer&assertion=" +
            jwt + "." + sig;
        std::string resp;
        int status = https_post(g_token_host.c_str(), g_token_path.c_str(),
                                "application/x-www-form-urlencoded", body, resp);
        JsonDoc j;
        bool parsed = j.parse(resp);
        std::string token = status == 200 && parsed ? j.str(j.get(0, "access_token")) : "";
        if (!token.empty()) {
            long ttl = j.integer(j.get(0, "expires_in"), (int) TOKEN_LIFETIME_S);
            g_token = token;
            g_token_expiry = mono_s() + (ttl > 2 * TOKEN_MARGIN_S ? ttl - TOKEN_MARGIN_S : ttl / 2);
            return true;
        }
        err = str_printf("token endpoint HTTP %d", status);
        std::string desc = parsed ? j.str(j.get(0, "error_description")) : "";
        if (!desc.empty()) err += ": " + desc;
        if (status == 0) return false;          // no link: retrying now won't help
    }
    return false;
}

bool google_auth_load(const char* path, const char* env_name) {
    std::string content;
    if (!read_file(path, content, 65536) && env_name && getenv(env_name)) content = getenv(env_name);
    JsonDoc j;
    if (!j.parse(trim(content)) || j.str(j.get(0, "type")) != "service_account") return false;
    g_sa_email = j.str(j.get(0, "client_email"));
    g_sa_pem = j.str(j.get(0, "private_key"));
    g_token_uri = j.str(j.get(0, "token_uri"));
    if (g_token_uri.empty()) g_token_uri = "https://oauth2.googleapis.com/token";
    if (g_token_uri.compare(0, 8, "https://") != 0) return false;
    size_t slash = g_token_uri.find('/', 8);
    g_token_host = g_token_uri.substr(8, slash == std::string::npos ? std::string::npos : slash - 8);
    g_token_path = slash == std::string::npos ? "/" : g_token_uri.substr(slash);
    return !g_sa_email.empty() && !g_sa_pem.empty();
}

std::string google_auth_describe() {
    return g_sa_email.empty() ? "" : "service account " + g_sa_email;
}

bool google_auth_header(std::string& header, std::string& err) {
    header.clear();
    if (g_sa_email.empty()) {
        err = "no Google service account";
        return false;
    }
    MutexLock lock(g_token_mu);
    if (g_token.empty() || mono_s() >= g_token_expiry) {
        g_token.clear();
        if (!fetch_token(err)) return false;
    }
    header = "Authorization: Bearer " + g_token + "\r\n";
    return true;
}

void google_auth_invalidate() {
    g_token.clear();
}
