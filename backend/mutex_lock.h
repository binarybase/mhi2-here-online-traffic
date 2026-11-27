// mutex_lock.h — scoped pthread mutex lock. The server handles each connection
// on its own thread (traffic_backend.cpp), so every module that keeps state
// between requests guards it with a mutex of its own, taken through this.
#pragma once

#include <pthread.h>

class MutexLock {
public:
    explicit MutexLock(pthread_mutex_t& m) : m_(m) { pthread_mutex_lock(&m_); }
    ~MutexLock() { pthread_mutex_unlock(&m_); }
private:
    pthread_mutex_t& m_;
    MutexLock(const MutexLock&);
    MutexLock& operator=(const MutexLock&);
};
