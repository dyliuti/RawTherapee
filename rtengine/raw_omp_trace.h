#pragma once

#include <atomic>
#include <cstdio>
#include <cstring>
#ifdef _OPENMP
#include <omp.h>
#endif
#ifdef __ANDROID__
#include <android/log.h>
#endif

namespace rawomp {
using Sink = void (*)(const char*);
inline std::atomic<Sink>& sink()
{
    static std::atomic<Sink> callback{nullptr};
    return callback;
}

inline void trace(const char* stage, const char* path, int team = 0)
{
#if defined(_WIN32) || defined(__ANDROID__)
    const auto log = sink().load();
#ifndef __ANDROID__
    if (!log) return;
#endif
    int version = 0, maximum = 1, processors = 0;
#ifdef _OPENMP
    version = _OPENMP;
    maximum = omp_get_max_threads();
    processors = omp_get_num_procs();
#endif
    const char* name = path;
    for (const char* p = path; *p; ++p)
        if (*p == '/' || *p == '\\') name = p + 1;
    char actual[48] = {};
    if (team) std::snprintf(actual, sizeof(actual), " omp_threads=%d", team);
    char msg[512];
    std::snprintf(msg, sizeof(msg),
        "[RAW_OMP] stage=%s openmp=%d omp_max=%d omp_procs=%d%s file=%s",
        stage, version, maximum, processors, actual, name);
    if (log) log(msg);
#ifdef __ANDROID__
    else __android_log_write(ANDROID_LOG_INFO, "RAW_OMP", msg);
#endif
#else
    (void)stage; (void)path; (void)team;
#endif
}
}
