#pragma once
// Lightweight per-section frame timing. Each section is fed from a single thread, so no locking.
// Once per 10 s window a section writes one line to the log, but only when the section was
// noticeably expensive (average above 0.5 ms or a single frame above 8 ms).
#include "core/diagnostics/log.hpp"

#include <windows.h>

#include <cstdint>

namespace FramePerf
{
inline uint64_t Now()
{
    LARGE_INTEGER v;
    QueryPerformanceCounter(&v);
    return static_cast<uint64_t>(v.QuadPart);
}

inline double ToMs(uint64_t ticks)
{
    static const double perMs = []
    {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        return static_cast<double>(f.QuadPart) / 1000.0;
    }();
    return static_cast<double>(ticks) / perMs;
}

struct Section
{
    const char* name;
    uint64_t windowStart = 0;
    double sumMs = 0.0;
    double maxMs = 0.0;
    uint32_t frames = 0;

    explicit Section(const char* n) : name(n) {}

    void Add(uint64_t startTicks)
    {
        const uint64_t now = Now();
        const double ms = ToMs(now - startTicks);
        if (windowStart == 0)
            windowStart = now;
        sumMs += ms;
        if (ms > maxMs)
            maxMs = ms;
        ++frames;
        if (ToMs(now - windowStart) < 10000.0)
            return;
        const double avg = sumMs / static_cast<double>(frames);
        if (avg > 0.5 || maxMs > 8.0)
            LOGF("Perf", "%s: %u frames in 10s, avg %.2f ms, max %.2f ms", name, frames, avg, maxMs);
        windowStart = now;
        sumMs = 0.0;
        maxMs = 0.0;
        frames = 0;
    }
};
} // namespace FramePerf
