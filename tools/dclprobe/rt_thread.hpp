// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 ASFireWire Project
//
// rt_thread.hpp — Real-time (time-constraint) periodic thread + jitter stats.
//
// Deliberately free of ObjC blocks, ARC, libdispatch and C++ beyond C++11 so
// the same source builds under Xcode clang (10.15) and MacPorts GCC (10.6 PPC).
// The tick callback is a plain C function pointer; there is no closure type.

#ifndef ASFW_DCLPROBE_RT_THREAD_HPP
#define ASFW_DCLPROBE_RT_THREAD_HPP

#include <cstddef>
// C++98 fallback: the official-10.5.8 system toolchain (Xcode 3.x gcc) has no
// <cstdint>; <stdint.h> provides the same types there.
#if defined(__cplusplus) && __cplusplus >= 201103L
#include <cstdint>
#else
#include <stdint.h>
#endif
#include <vector>

namespace dclprobe {

/// mach_absolute_time() <-> nanoseconds, using the machine's timebase.
/// On PPC the timebase numer/denom is not 1/1, so never assume abs == ns.
class MachTimebase {
  public:
    MachTimebase();

    uint64_t NanosToAbs(uint64_t nanos) const;

    /// Converts an interval, not a timestamp. Deliberately the only abs->ns
    /// direction offered: multiplying a raw mach_absolute_time() by `numer`
    /// overflows uint64 on PowerPC, where numer is ~1e9 rather than x86's 1.
    int64_t AbsDeltaToNanos(int64_t deltaAbs) const;

    uint32_t Numer() const { return numer_; }
    uint32_t Denom() const { return denom_; }

  private:
    uint32_t numer_;
    uint32_t denom_;
};

/// Fixed-capacity sample buffer for period/latency measurements. Samples are
/// recorded on the RT thread, so recording must not allocate: capacity is
/// reserved up front and overflow is counted rather than grown.
class SampleSeries {
  public:
    explicit SampleSeries(std::size_t capacity);

    /// RT-safe: no allocation, no locks.
    void Record(int64_t valueNs);

    std::size_t Count() const { return samples_.size(); }
    uint64_t Dropped() const { return dropped_; }
    bool Empty() const { return samples_.empty(); }

    /// Sorts internally; call only after the RT thread has stopped.
    struct Summary {
        int64_t min;
        int64_t p50;
        int64_t p99;
        int64_t max;
        double mean;
    };
    Summary Summarize();

  private:
    std::vector<int64_t> samples_;
    uint64_t dropped_;
    bool sorted_;
};

/// Periodic thread running under THREAD_TIME_CONSTRAINT_POLICY.
///
/// This is the scheduling class CoreAudio's own IO threads use. Without it a
/// 750 us service cadence is not achievable on a general-purpose run loop; with
/// it, sub-millisecond periods are routinely met. `thread_policy_set` is
/// available from 10.4 onward, so the same code path serves both targets.
class TimeConstraintThread {
  public:
    /// Called once per period on the RT thread. Return false to stop the loop.
    /// Plain function pointer: no blocks, no std::function on the RT path.
    typedef bool (*TickFn)(void* context, uint64_t nowAbs, uint64_t deadlineAbs);

    TimeConstraintThread(const MachTimebase& timebase,
                         uint64_t periodNs,
                         uint64_t computationNs,
                         uint64_t constraintNs);
    ~TimeConstraintThread();

    /// Starts the thread. Returns false if the thread could not be created;
    /// `PolicyApplied()` separately reports whether RT scheduling was granted
    /// (the thread still runs at normal priority if it was refused).
    bool Start(TickFn tick, void* context);
    void RequestStop();
    void Join();

    bool PolicyApplied() const { return policyApplied_; }
    const char* PolicyError() const { return policyError_; }

    /// Observed wake time minus intended deadline, per tick.
    SampleSeries& Lateness() { return lateness_; }
    /// Observed interval between consecutive wakes, per tick.
    SampleSeries& Period() { return period_; }

    uint64_t Ticks() const { return ticks_; }
    uint64_t Overruns() const { return overruns_; }

  private:
    static void* Trampoline(void* self);
    void Run();

    MachTimebase timebase_;
    uint64_t periodNs_;
    uint64_t computationNs_;
    uint64_t constraintNs_;

    TickFn tick_;
    void* context_;

    SampleSeries lateness_;
    SampleSeries period_;

    uint64_t ticks_;
    uint64_t overruns_;

    bool policyApplied_;
    const char* policyError_;

    volatile int stopRequested_;
    bool started_;

    // pthread_t kept as an opaque buffer so this header pulls in no pthread.h.
    // Sized generously; asserted against the real type in the .cpp.
    unsigned char threadStorage_[sizeof(void*) * 2];
};

/// Elevates the calling (non-RT) thread out of the default priority band.
/// Used for the reporting thread so it does not starve while the RT thread runs.
void NudgeCurrentThreadPriority(int precedence);

} // namespace dclprobe

#endif // ASFW_DCLPROBE_RT_THREAD_HPP
