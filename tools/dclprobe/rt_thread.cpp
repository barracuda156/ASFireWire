// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 ASFireWire Project

#include "rt_thread.hpp"

#include "wire_math.hpp"

#include <algorithm>
#include <cstring>

#include <mach/mach.h>
#include <mach/mach_time.h>
#include <mach/thread_act.h>
#include <mach/thread_policy.h>
#include <pthread.h>

namespace dclprobe {

// The opaque storage in the header must be able to hold a real pthread_t.
// pthread_t is a pointer on Darwin, but assert rather than assume.
// static_assert is a C++11 keyword; the 10.5.8 system gcc builds this as
// C++98, where the negative-array-size typedef enforces the same invariant
// at compile time.
#if defined(__cplusplus) && __cplusplus >= 201103L
static_assert(sizeof(pthread_t) <= sizeof(void*) * 2,
              "threadStorage_ too small for pthread_t on this platform");
#else
typedef char AsfwThreadStorageFitsPthreadT[
    (sizeof(pthread_t) <= sizeof(void*) * 2) ? 1 : -1];
#endif

// ---------------------------------------------------------------- MachTimebase

MachTimebase::MachTimebase() : numer_(1), denom_(1) {
    mach_timebase_info_data_t info;
    std::memset(&info, 0, sizeof(info));
    if (mach_timebase_info(&info) == KERN_SUCCESS && info.denom != 0) {
        numer_ = info.numer;
        denom_ = info.denom;
    }
}

uint64_t MachTimebase::NanosToAbs(uint64_t nanos) const {
    // nanos * denom / numer, ordered to keep the intermediate in range for the
    // values this probe uses (periods and run lengths, not epoch timestamps).
    return (nanos * static_cast<uint64_t>(denom_)) / static_cast<uint64_t>(numer_);
}

int64_t MachTimebase::AbsDeltaToNanos(int64_t deltaAbs) const {
    // Only ever convert DIFFERENCES, never raw mach_absolute_time() values.
    // The arithmetic lives in wire_math so it stays under host test -- see
    // ScaleTimebaseDelta and the PowerPC wrap case in wire_math_test.cpp.
    return ScaleTimebaseDelta(deltaAbs, numer_, denom_);
}

// ---------------------------------------------------------------- SampleSeries

SampleSeries::SampleSeries(std::size_t capacity) : dropped_(0), sorted_(false) {
    samples_.reserve(capacity);
}

void SampleSeries::Record(int64_t valueNs) {
    // reserve() up front means push_back below capacity never allocates.
    if (samples_.size() < samples_.capacity()) {
        samples_.push_back(valueNs);
        sorted_ = false;
    } else {
        ++dropped_;
    }
}

SampleSeries::Summary SampleSeries::Summarize() {
    Summary s;
    s.min = 0;
    s.p50 = 0;
    s.p99 = 0;
    s.max = 0;
    s.mean = 0.0;
    if (samples_.empty()) {
        return s;
    }

    double total = 0.0;
    for (std::size_t i = 0; i < samples_.size(); ++i) {
        total += static_cast<double>(samples_[i]);
    }
    s.mean = total / static_cast<double>(samples_.size());

    if (!sorted_) {
        std::sort(samples_.begin(), samples_.end());
        sorted_ = true;
    }
    const std::size_t n = samples_.size();
    s.min = samples_.front();
    s.max = samples_.back();
    s.p50 = samples_[n / 2];
    s.p99 = samples_[(n * 99) / 100 < n ? (n * 99) / 100 : n - 1];
    return s;
}

// -------------------------------------------------------- TimeConstraintThread

TimeConstraintThread::TimeConstraintThread(const MachTimebase& timebase,
                                           uint64_t periodNs,
                                           uint64_t computationNs,
                                           uint64_t constraintNs)
    : timebase_(timebase),
      periodNs_(periodNs),
      computationNs_(computationNs),
      constraintNs_(constraintNs),
      tick_(0),
      context_(0),
      // ~150 s at a 750 us period, 1.6 MB per series. Overflow is counted and
      // reported rather than grown: allocating on the RT thread is not an
      // option, and a 10.6-era machine should not lose 30 MB to telemetry.
      lateness_(200000),
      period_(200000),
      ticks_(0),
      overruns_(0),
      policyApplied_(false),
      policyError_("not attempted"),
      stopRequested_(0),
      started_(false) {
    std::memset(threadStorage_, 0, sizeof(threadStorage_));
}

TimeConstraintThread::~TimeConstraintThread() {
    RequestStop();
    Join();
}

bool TimeConstraintThread::Start(TickFn tick, void* context) {
    if (started_ || tick == 0) {
        return false;
    }
    tick_ = tick;
    context_ = context;
    stopRequested_ = 0;

    pthread_t thread;
    if (pthread_create(&thread, 0, &TimeConstraintThread::Trampoline, this) != 0) {
        return false;
    }
    std::memcpy(threadStorage_, &thread, sizeof(thread));
    started_ = true;
    return true;
}

void TimeConstraintThread::RequestStop() {
    stopRequested_ = 1;
}

void TimeConstraintThread::Join() {
    if (!started_) {
        return;
    }
    pthread_t thread;
    std::memcpy(&thread, threadStorage_, sizeof(thread));
    pthread_join(thread, 0);
    started_ = false;
}

void* TimeConstraintThread::Trampoline(void* self) {
    static_cast<TimeConstraintThread*>(self)->Run();
    return 0;
}

void TimeConstraintThread::Run() {
    // Ask for time-constraint scheduling. If the kernel refuses we keep going
    // at default priority and report it -- a refused policy is itself a result
    // worth recording, not a reason to abort the run.
    {
        thread_time_constraint_policy_data_t policy;
        policy.period = static_cast<uint32_t>(timebase_.NanosToAbs(periodNs_));
        policy.computation = static_cast<uint32_t>(timebase_.NanosToAbs(computationNs_));
        policy.constraint = static_cast<uint32_t>(timebase_.NanosToAbs(constraintNs_));
        policy.preemptible = 0;

        const kern_return_t kr = thread_policy_set(
            mach_thread_self(),
            THREAD_TIME_CONSTRAINT_POLICY,
            reinterpret_cast<thread_policy_t>(&policy),
            THREAD_TIME_CONSTRAINT_POLICY_COUNT);
        if (kr == KERN_SUCCESS) {
            policyApplied_ = true;
            policyError_ = "";
        } else {
            policyApplied_ = false;
            policyError_ = "thread_policy_set(THREAD_TIME_CONSTRAINT_POLICY) refused";
        }
    }

    const uint64_t periodAbs = timebase_.NanosToAbs(periodNs_);
    uint64_t deadline = mach_absolute_time() + periodAbs;
    uint64_t previousWake = 0;

    while (stopRequested_ == 0) {
        mach_wait_until(deadline);

        const uint64_t now = mach_absolute_time();
        ++ticks_;

        // Lateness: how far past the intended deadline we actually woke.
        // Subtract in abs units first -- see AbsDeltaToNanos.
        lateness_.Record(timebase_.AbsDeltaToNanos(
            static_cast<int64_t>(now) - static_cast<int64_t>(deadline)));

        if (previousWake != 0) {
            period_.Record(timebase_.AbsDeltaToNanos(
                static_cast<int64_t>(now) - static_cast<int64_t>(previousWake)));
        }
        previousWake = now;

        if (!tick_(context_, now, deadline)) {
            break;
        }

        // Advance the deadline. If we have fallen behind by more than a whole
        // period, resynchronise to now rather than spinning to catch up -- and
        // count it, because that is exactly the failure this probe looks for.
        deadline += periodAbs;
        const uint64_t after = mach_absolute_time();
        if (deadline <= after) {
            ++overruns_;
            deadline = after + periodAbs;
        }
    }
}

// ------------------------------------------------------------------- utilities

void NudgeCurrentThreadPriority(int precedence) {
    thread_precedence_policy_data_t policy;
    policy.importance = precedence;
    (void)thread_policy_set(mach_thread_self(),
                            THREAD_PRECEDENCE_POLICY,
                            reinterpret_cast<thread_policy_t>(&policy),
                            THREAD_PRECEDENCE_POLICY_COUNT);
}

} // namespace dclprobe
