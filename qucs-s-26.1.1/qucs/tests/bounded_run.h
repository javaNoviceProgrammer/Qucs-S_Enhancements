/*
 * bounded_run.h - a piece of a test run under a watch: past a time, or past
 * a growth of the process's peak memory, the test program ends there, says
 * why and fails - where what the piece guards against would otherwise take
 * the machine's memory, or ctest's time limit, before any check of the test
 * could fail.
 */
#ifndef QUCS_TESTS_BOUNDED_RUN_H
#define QUCS_TESTS_BOUNDED_RUN_H

#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <mutex>
#include <thread>

#include "test_scale.h"

#ifndef _WIN32
#include <sys/resource.h>
#endif

namespace qucs_test {

/// The process's peak resident memory, MB (nought on Windows, which has no
/// getrusage(); ru_maxrss is bytes on macOS and kilobytes on Linux).
inline double peakMegabytes()
{
#ifndef _WIN32
    struct rusage use {};
    getrusage(RUSAGE_SELF, &use);
#ifdef __APPLE__
    return double(use.ru_maxrss) / 1048576.0;
#else
    return double(use.ru_maxrss) / 1024.0;
#endif
#else
    return 0;
#endif
}

/// Whether this build is a sanitized one: its memory some times a plain
/// build's (the shadow memory and the red zones about each allocation).
inline bool sanitizedBuild()
{
#if defined(__SANITIZE_ADDRESS__)
    return true;
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
    return true;
#else
    return false;
#endif
#else
    return false;
#endif
}

/*!
 * \a work run here, watched from a thread beside it: past \a seconds, or
 * with the process's peak memory grown by more than \a megabytes from its
 * start, the program ends at once (exit 1), saying \a what and which bound.
 * Back when \a work returns within both. (A thread cannot be stopped, so the
 * program is: a test past these bounds has failed whatever it would say.)
 *
 * The bounds are a plain build's on a quick machine: \a seconds grows as the
 * build scales its tests' limits (test_scale.h - CI's sanitized Debug job
 * 3), and \a megabytes is three times under a sanitizer.
 *
 * What is watched is the process's peak (ru_maxrss), never less than it was:
 * growth below a larger peak that an earlier test of the same program left
 * is not seen until it passes that peak. That is enough for what this is
 * for - an allocation without end, which passes any peak - and not a
 * measure of what \a work takes.
 */
inline void boundedRun(const char* what, double seconds, double megabytes, const std::function<void()>& work)
{
    seconds *= scale();
    if (sanitizedBuild()) megabytes *= 3;
    const double start = peakMegabytes();
    std::mutex lock;
    std::condition_variable wake;
    bool done = false;
    std::thread watch([&] {
        const auto until = std::chrono::steady_clock::now() + std::chrono::duration<double>(seconds);
        std::unique_lock<std::mutex> l(lock);
        while (!wake.wait_for(l, std::chrono::milliseconds(20), [&] { return done; })) {
            const double grown = peakMegabytes() - start;
            const bool late = std::chrono::steady_clock::now() > until;
            if (late || grown > megabytes) {
                std::fprintf(stderr, "FAIL!  : %s: %s - the test program ended here\n", what,
                             late ? "past its time" : "past its memory");
                std::fprintf(stderr, "   (bounds %.0f s and %.0f MB; the peak grew by %.0f MB)\n", seconds, megabytes, grown);
                std::fflush(stderr);
                std::_Exit(1);
            }
        }
    });
    work();
    {
        std::lock_guard<std::mutex> l(lock);
        done = true;
    }
    wake.notify_all();
    watch.join();
}

} // namespace qucs_test

#endif
