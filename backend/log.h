// log.h — the backend's log: one timestamped line per call, to the log file
// once log_open() succeeded, otherwise to stderr. Thread-safe (connections
// are served on their own threads).
#pragma once

// Append to `path`; the file is truncated whenever it passes max_bytes (it
// lives in /tmp = RAM on the head unit). Returns false if it cannot be opened.
bool log_open(const char* path, long max_bytes);

void log_msg(const char* fmt, ...)
#ifdef __GNUC__
    __attribute__((format(printf, 1, 2)))
#endif
    ;
