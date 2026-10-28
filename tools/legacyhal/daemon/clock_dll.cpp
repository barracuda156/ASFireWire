// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 ASFireWire Project

#include "clock_dll.hpp"

#include <cmath>

namespace asfwhal {
namespace {

constexpr double kSqrt2 = 1.4142135623730951;
constexpr double kTwoPi = 6.283185307179586;

// FFADO bandwidths (config.h.in:45, :148-151). FFADO runs its CTR DLL at
// 0.5 Hz for wakeup scheduling (ms accuracy is enough there); the HAL
// anchor needs a rate stable to ~1 ppm, and the GetCycleTime bracket adds
// ~10-20 us of phase jitter per sample that a 0.5 Hz loop turns into tens
// of ppm of rate noise (host check vector). So: 0.5 Hz while converging
// (first 5 s), then 0.05 Hz -- the same converging/running pair FFADO uses
// for its stream DLL.
constexpr double kHostDllConvergingHz = 0.5;
constexpr double kHostDllRunningHz = 0.05;
constexpr uint32_t kHostDllConvergeSamples = 25;
constexpr double kHostDllUpdateSeconds = 0.2;
constexpr double kFrameDllConvergingHz = 5.0;
constexpr double kFrameDllRunningHz = 0.1;
// Switch the frame DLL to its running bandwidth after this many packets
// (~2 s at 48k with 8-frame packets).
constexpr uint32_t kFrameDllConvergeSamples = 12000;
// Re-anchor limits: a host/CTR pair further than 50 ms from prediction, or
// a packet's presentation further than 2 cycles from prediction.
constexpr double kHostResetLimitTicks = 0.05 * kTicksPerSecond;
constexpr double kFrameResetLimitTicks = 2.0 * kTicksPerCycle;

} // namespace

void LinearDll::Configure(double nominalSlope, double nominalStepX, double bandwidthHz,
                          double secondsPerX, double resetLimitY) {
    nominalSlope_ = nominalSlope;
    nominalStepX_ = nominalStepX;
    secondsPerX_ = secondsPerX;
    resetLimit_ = resetLimitY;
    slope_ = nominalSlope;
    SetBandwidth(bandwidthHz);
    primed_ = false;
    samples_ = 0;
    resets_ = 0;
    lastError_ = 0.0;
}

void LinearDll::SetBandwidth(double bandwidthHz) {
    const double bwRel = bandwidthHz * nominalStepX_ * secondsPerX_;
    b_ = bwRel * kSqrt2 * kTwoPi;
    c_ = bwRel * bwRel * kTwoPi * kTwoPi;
}

void LinearDll::Reset(double x, double y) {
    x_ = x;
    y_ = y;
    primed_ = true;
}

bool LinearDll::Sample(double x, double y) {
    ++samples_;
    if (!primed_) {
        Reset(x, y);
        lastError_ = 0.0;
        return false;
    }
    const double dx = x - x_;
    if (dx <= 0.0) {
        // Non-advancing x (duplicate or reordered sample): ignore.
        return false;
    }
    const double predicted = y_ + slope_ * dx;
    const double err = y - predicted;
    lastError_ = err;
    if (resetLimit_ > 0.0 && std::fabs(err) > resetLimit_) {
        Reset(x, y);
        ++resets_;
        return true;
    }
    // FFADO form: next = predicted + b*err; e2 += c*err where e2 is the
    // per-nominal-step increment. Expressed as a slope: e2 = slope*stepX.
    y_ = predicted + b_ * err;
    x_ = x;
    slope_ += (c_ * err) / nominalStepX_;
    return false;
}

void DeviceClock::Configure(uint32_t rateHz, uint32_t framesPerPacket) {
    rateHz_ = rateHz;
    framesPerPacket_ = framesPerPacket;
    hostDll_.Configure(kTicksPerSecond, kHostDllUpdateSeconds, kHostDllConvergingHz, 1.0,
                       kHostResetLimitTicks);
    hostRunningBandwidth_ = false;
    const double ticksPerFrame = kTicksPerSecond / static_cast<double>(rateHz);
    frameDll_.Configure(ticksPerFrame, static_cast<double>(framesPerPacket),
                        kFrameDllConvergingHz, 1.0 / static_cast<double>(rateHz),
                        kFrameResetLimitTicks);
    frameRunningBandwidth_ = false;
}

void DeviceClock::ResetAll() { Configure(rateHz_, framesPerPacket_); }

void DeviceClock::SampleHost(double hostSeconds, uint64_t ticks64) {
    hostDll_.Sample(hostSeconds, static_cast<double>(ticks64));
    if (!hostRunningBandwidth_ && hostDll_.Samples() >= kHostDllConvergeSamples) {
        hostDll_.SetBandwidth(kHostDllRunningHz);
        hostRunningBandwidth_ = true;
    }
}

void DeviceClock::SampleFrames(int64_t frame, uint64_t ticks64) {
    frameDll_.Sample(static_cast<double>(frame), static_cast<double>(ticks64));
    if (!frameRunningBandwidth_ && frameDll_.Samples() >= kFrameDllConvergeSamples) {
        frameDll_.SetBandwidth(kFrameDllRunningHz);
        frameRunningBandwidth_ = true;
    }
}

bool DeviceClock::Converged() const {
    return hostDll_.Samples() >= 3 && frameDll_.Samples() >= 64;
}

DeviceClock::Anchor DeviceClock::Derive(double leadTicks) const {
    Anchor a;
    a.sample = static_cast<int64_t>(frameDll_.X());
    const double pullTicks = frameDll_.Y() - leadTicks;
    a.hostSeconds = hostDll_.XForY(pullTicks);
    // seconds per frame = (ticks per frame) / (ticks per host second)
    a.hostSecondsPerFrame = frameDll_.Slope() / hostDll_.Slope();
    const double nominalSpf = 1.0 / static_cast<double>(rateHz_);
    a.ppm = (nominalSpf / a.hostSecondsPerFrame - 1.0) * 1e6;
    return a;
}

} // namespace asfwhal
