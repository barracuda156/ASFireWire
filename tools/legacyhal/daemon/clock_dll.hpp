// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 ASFireWire Project
//
// clock_dll.hpp -- the daemon's clock discipline (BUILD_PLAN.md "M2.8 plan",
// decision 6): two second-order DLLs in FFADO's form, plus CYCLE_TIMER
// unwrapping. Platform-free so `make check` can drive them with synthetic
// ppm offsets, jitter, dropouts and discontinuities.
//
// FFADO's DLL (CycleTimerHelper.cpp:63-65, :493-538; TimestampedBuffer.cpp:
// 100-115, :1025-1102): coefficients b = sqrt(2)*2*pi*bw_rel, c = (2*pi*bw_rel)^2
// with bw_rel = bandwidth[Hz] * update period[s]; per update with error
// err = measured - predicted: next = predicted + b*err; e2 += c*err, where
// e2 is the per-update increment (the rate). The form below generalizes the
// x-axis step to the measured interval (FFADO corrects late wakeups the same
// way, "diff_ticks_corr") and keeps the rate as a slope.
//
//   CTR <-> host (DLL-a): x = host seconds, y = bus ticks (24.576 MHz),
//   nominal update 200 ms, bandwidth 0.5 Hz converging / 0.05 Hz running
//   (FFADO's CTR DLL runs 0.5 Hz, IEEE1394SERVICE_CYCLETIMER_DLL_BANDWIDTH_HZ,
//   config.h.in:45 -- see clock_dll.cpp for why the HAL anchor needs the
//   lower running bandwidth) -- fed from GetCycleTime + mach_absolute_time
//   pairs (AVS UniversalTransmitter.cpp:1030-1036 precedent: read both
//   back to back).
//   frames <-> ticks (DLL-b): x = sample time (frames pulled), y =
//   presentation ticks of the packet carrying that frame, one update per
//   data packet (SYT_INTERVAL frames); 5 Hz while converging, 0.1 Hz once
//   running (config.h.in:148-151, StreamProcessor.cpp:1644-1645).
//
// Discontinuity policy (FFADO's): a measurement further than `resetLimit`
// from the prediction re-anchors the map at the measurement and keeps the
// slope (the integrator reload, TimestampedBuffer.cpp:854-859) -- never a
// slam through the loop filter.

#pragma once

#include <cstdint>

namespace asfwhal {

constexpr double kTicksPerSecond = 24576000.0;
constexpr uint32_t kTicksPerCycle = 3072;
constexpr uint32_t kCyclesPerSecond = 8000;
/// CYCLE_TIMER wraps after 128 seconds (7-bit seconds field).
constexpr uint64_t kCycleTimerModulusTicks = 128ull * 24576000ull;

/// Raw CYCLE_TIMER / DCL stamp (seconds[31:25] | cycles[24:12] |
/// offset[11:0]) to ticks within the 128 s wrap.
[[nodiscard]] constexpr uint32_t CycleTimerToTicks(uint32_t raw) {
    const uint32_t seconds = (raw >> 25) & 0x7Fu;
    const uint32_t cycles = (raw >> 12) & 0x1FFFu;
    const uint32_t offset = raw & 0xFFFu;
    return seconds * 24576000u + cycles * 3072u + offset;
}

/// DCL stamps carry only three seconds bits ([27:25]; AppleFWOHCI shifts the
/// 16-bit OHCI descriptor timestamp into CYCLE_TIMER position), so they wrap
/// every 8 s. Bits above 27 are undefined.
constexpr uint32_t kStampModulusTicks = 8u * 24576000u;

[[nodiscard]] constexpr uint32_t StampToTicks(uint32_t stamp) {
    return ((stamp >> 25) & 0x7u) * 24576000u + ((stamp >> 12) & 0x1FFFu) * 3072u;
}

/// Extends ticks known modulo 8 s into the 128 s CYCLE_TIMER domain, given a
/// CYCLE_TIMER reading (in ticks) taken within 4 s of the event.
[[nodiscard]] constexpr uint32_t ExtendStampTicks(uint32_t ticksMod8, uint32_t referenceTicks) {
    const int64_t modulus = static_cast<int64_t>(kCycleTimerModulusTicks);
    const int64_t span = static_cast<int64_t>(kStampModulusTicks);
    const int64_t ref = static_cast<int64_t>(referenceTicks);
    int64_t value = ref - (ref % span) + static_cast<int64_t>(ticksMod8 % kStampModulusTicks);
    if (value - ref > span / 2) {
        value -= span;
    } else if (ref - value > span / 2) {
        value += span;
    }
    return static_cast<uint32_t>(((value % modulus) + modulus) % modulus);
}

/// Unwraps successive 32-bit tick values (mod 128 s) into a monotonic
/// 64-bit tick count. Samples must arrive less than 64 s apart.
class TickUnwrapper {
  public:
    TickUnwrapper() = default;

    [[nodiscard]] uint64_t Unwrap(uint32_t ticks32) {
        if (!primed_) {
            primed_ = true;
            last_ = ticks32;
            base_ = 0;
            return ticks32;
        }
        if (ticks32 < last_ && (last_ - ticks32) > static_cast<uint32_t>(kCycleTimerModulusTicks / 2)) {
            base_ += kCycleTimerModulusTicks;
        } else if (ticks32 > last_ &&
                   (ticks32 - last_) > static_cast<uint32_t>(kCycleTimerModulusTicks / 2)) {
            // A sample slightly older than the previous one that crossed the
            // wrap backwards (out-of-order feed); fold it back.
            last_ = ticks32;
            return base_ - kCycleTimerModulusTicks + ticks32;
        }
        last_ = ticks32;
        return base_ + ticks32;
    }

    void Reset() {
        primed_ = false;
        last_ = 0;
        base_ = 0;
    }

  private:
    bool primed_{false};
    uint32_t last_{0};
    uint64_t base_{0};
};

/// Second-order DLL mapping x -> y with a tracked slope (dy/dx).
class LinearDll {
  public:
    LinearDll() = default;

    /// @param nominalSlope   dy/dx to start from (and to fall back to on Reset).
    /// @param nominalStepX   the nominal x interval between updates.
    /// @param bandwidthHz    loop bandwidth; converted with the update period
    ///                       in seconds = nominalStepX * secondsPerX.
    /// @param secondsPerX    how many seconds one x unit is (1.0 for host
    ///                       seconds; 1/rate for frames).
    void Configure(double nominalSlope, double nominalStepX, double bandwidthHz,
                   double secondsPerX, double resetLimitY);

    /// Changes the bandwidth without disturbing the state (FFADO's
    /// converging -> running switch).
    void SetBandwidth(double bandwidthHz);

    /// Re-anchors at (x, y) keeping the current slope.
    void Reset(double x, double y);

    /// Feeds one measurement. Returns true when it re-anchored (discontinuity).
    bool Sample(double x, double y);

    [[nodiscard]] bool Primed() const { return primed_; }
    [[nodiscard]] uint32_t Samples() const { return samples_; }
    [[nodiscard]] uint32_t Resets() const { return resets_; }
    [[nodiscard]] double Slope() const { return slope_; }
    [[nodiscard]] double LastError() const { return lastError_; }
    [[nodiscard]] double X() const { return x_; }
    [[nodiscard]] double Y() const { return y_; }

    /// Predicts y for x (linear extrapolation from the current map point).
    [[nodiscard]] double YForX(double x) const { return y_ + (x - x_) * slope_; }
    /// Inverse.
    [[nodiscard]] double XForY(double y) const { return x_ + (y - y_) / slope_; }

  private:
    double nominalSlope_{1.0};
    double nominalStepX_{1.0};
    double secondsPerX_{1.0};
    double resetLimit_{0.0};
    double b_{0.0};
    double c_{0.0};
    double x_{0.0};
    double y_{0.0};
    double slope_{1.0};
    double lastError_{0.0};
    bool primed_{false};
    uint32_t samples_{0};
    uint32_t resets_{0};
};

/// The daemon's composed clock: DLL-a (host seconds -> ticks) and DLL-b
/// (frames -> presentation ticks), plus the published-anchor derivation.
/// Host time is handled as double seconds relative to an arbitrary base
/// the caller fixes (mach_absolute_time scaled by the timebase).
class DeviceClock {
  public:
    DeviceClock() = default;

    /// @param rateHz          nominal PCM rate
    /// @param framesPerPacket SYT_INTERVAL frames (x2 under dual-wire)
    void Configure(uint32_t rateHz, uint32_t framesPerPacket);
    void ResetAll();

    /// DLL-a feed: (hostSeconds, ticks64) pairs, ~every 200 ms.
    void SampleHost(double hostSeconds, uint64_t ticks64);
    /// DLL-b feed: (frame index, presentation ticks64) per data packet.
    void SampleFrames(int64_t frame, uint64_t ticks64);

    [[nodiscard]] const LinearDll& HostDll() const { return hostDll_; }
    [[nodiscard]] const LinearDll& FrameDll() const { return frameDll_; }

    /// True once both DLLs hold enough samples to publish a measured map
    /// (before that the caller publishes the nominal one).
    [[nodiscard]] bool Converged() const;

    /// The anchor: host seconds at which frame S0 (the frame DLL's latest
    /// point) is pulled, given a lead (ring lap + transfer delay) in ticks
    /// to subtract from its presentation time; and host seconds per frame.
    struct Anchor {
        int64_t sample{0};
        double hostSeconds{0.0};
        double hostSecondsPerFrame{0.0};
        double ppm{0.0}; ///< measured frame rate vs nominal, parts per million
    };
    [[nodiscard]] Anchor Derive(double leadTicks) const;

    [[nodiscard]] uint32_t Resets() const { return hostDll_.Resets() + frameDll_.Resets(); }

  private:
    uint32_t rateHz_{48000};
    uint32_t framesPerPacket_{8};
    LinearDll hostDll_;
    LinearDll frameDll_;
    bool hostRunningBandwidth_{false};
    bool frameRunningBandwidth_{false};
};

} // namespace asfwhal
