// log.cpp — see log.h.
#include "log.h"

#include <cstdarg>
#include <cstdio>
#include <ctime>

#include "mutex_lock.h"

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static FILE*       g_file = NULL;
static const char* g_path = NULL;
static long        g_max = 0;

bool log_open(const char* path, long max_bytes) {
    FILE* f = fopen(path, "a");
    if (!f) return false;
    MutexLock lock(g_mu);
    g_file = f;
    g_path = path;
    g_max = max_bytes;
    return true;
}

void log_msg(const char* fmt, ...) {
    char ts[32];
    time_t now = time(NULL);
    struct tm tmv;
    gmtime_r(&now, &tmv);
    strftime(ts, sizeof(ts), "%Y-%m-%d %H:%M:%S", &tmv);

    MutexLock lock(g_mu);
    // The log file if open, otherwise stderr (foreground use). Not both: the
    // daemon redirects stderr into the same file.
    FILE* out = g_file ? g_file : stderr;
    va_list ap;
    va_start(ap, fmt);
    fprintf(out, "[%s] ", ts);
    vfprintf(out, fmt, ap);
    fputc('\n', out);
    fflush(out);
    va_end(ap);
    if (g_file && g_max > 0 && ftell(g_file) > g_max) {
        FILE* nf = freopen(g_path, "w", g_file);
        g_file = nf;
    }
}
