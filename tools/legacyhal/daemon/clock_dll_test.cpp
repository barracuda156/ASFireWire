// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 ASFireWire Project
//
// clock_dll_test.cpp -- host checks for the daemon's clock discipline
// (`make check`): CYCLE_TIMER unwrapping, DLL convergence on a synthetic
// device running +120 ppm fast against a jittery host clock, discontinuity
// re-anchoring, and the composed anchor's slope. Platform-free.

#include "clock_dll.hpp"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>

namespace {

int gFailures = 0;

#define CHECK(cond)                                                                     \
    do {                                                                                \
        if (!(cond)) {                                                                  \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                 \
            ++gFailures;                                                                \
        }                                                                               \
    } while (0)

// Deterministic LCG so the jitter vectors are reproducible.
uint32_t gSeed = 12345;
double Jitter(double amplitude) {
    gSeed = gSeed * 1664525u + 1013904223u;
    return (static_cast<double>(gSeed >> 8) / 16777216.0 - 0.5) * 2.0 * amplitude;
}

uint32_t MakeCycleTimer(uint64_t ticks) {
    const uint64_t t = ticks % asfwhal::kCycleTimerModulusTicks;
    const uint32_t seconds = static_cast<uint32_t>(t / 24576000ull);
    const uint32_t rem = static_cast<uint32_t>(t % 24576000ull);
    return (seconds << 25) | ((rem / 3072u) << 12) | (rem % 3072u);
}

void TestUnwrap() {
    asfwhal::TickUnwrapper u;
    uint64_t t = 100ull * 24576000ull; // 100 s
    uint64_t last = 0;
    for (int i = 0; i < 400; ++i) { // 80 s in 200 ms steps, crossing the 128 s wrap
        const uint64_t got = u.Unwrap(asfwhal::CycleTimerToTicks(MakeCycleTimer(t)));
        if (i == 0) {
            last = got;
        } else {
            CHECK(got - last == 4915200ull);
            last = got;
        }
        t += 4915200ull;
    }
}

// DCL stamps carry three seconds bits: every true time must come back from
// its mod-8 s value given a CYCLE_TIMER reading up to ~3.9 s away, across
// both the 8 s and the 128 s wraps.
void TestStampExtension() {
    const uint64_t second = 24576000ull;
    for (uint64_t trueTicks = 0; trueTicks < 300ull * second; trueTicks += 7919ull * 3072ull) {
        const uint32_t stamp = MakeCycleTimer(trueTicks) & 0x0FFFF000u;
        const uint32_t mod8 = asfwhal::StampToTicks(stamp);
        const uint32_t want = static_cast<uint32_t>(
            (trueTicks - trueTicks % 3072ull) % asfwhal::kCycleTimerModulusTicks);
        const int64_t offsets[] = {0, 1000, -1000, static_cast<int64_t>(39 * second / 10),
                                   -static_cast<int64_t>(39 * second / 10)};
        for (int64_t off : offsets) {
            const int64_t modulus = static_cast<int64_t>(asfwhal::kCycleTimerModulusTicks);
            const int64_t ref = ((static_cast<int64_t>(want) + off) % modulus + modulus) % modulus;
            CHECK(asfwhal::ExtendStampTicks(mod8, static_cast<uint32_t>(ref)) == want);
        }
    }
}

void TestHostDllTracksPpm() {
    asfwhal::DeviceClock clock;
    clock.Configure(48000, 8);
    // Bus ticks run 24.576 MHz * (1 + 30 ppm) vs host seconds; each sample
    // carries +/- 15 us of host-side jitter (the GetCycleTime bracket
    // midpoint). 60 s of samples.
    const double ppm = 30e-6;
    for (int i = 0; i < 300; ++i) {
        const double hostSeconds = 0.2 * i + Jitter(15e-6);
        const double ticks = asfwhal::kTicksPerSecond * (1.0 + ppm) * (0.2 * i);
        clock.SampleHost(hostSeconds, static_cast<uint64_t>(ticks));
    }
    const double slope = clock.HostDll().Slope();
    const double measuredPpm = (slope / asfwhal::kTicksPerSecond - 1.0) * 1e6;
    std::printf("  host dll: slope=%.3f ticks/s (%.2f ppm, expected 30), resets=%u\n", slope,
                measuredPpm, clock.HostDll().Resets());
    CHECK(std::fabs(measuredPpm - 30.0) < 3.0);
    CHECK(clock.HostDll().Resets() == 0);
}

void TestFrameDllAndAnchor() {
    asfwhal::DeviceClock clock;
    clock.Configure(48000, 8);
    // Device at 48000 * (1 + 120 ppm): one data packet of 8 frames every
    // 8/48000 device-seconds. Presentation ticks exact in the bus domain
    // (the bus runs at nominal here). Host clock == bus clock (0 ppm).
    const double devPpm = 120e-6;
    const double ticksPerFrame = asfwhal::kTicksPerSecond / (48000.0 * (1.0 + devPpm));
    int64_t frame = 0;
    double ticks = 1000.0;
    for (int i = 0; i < 30000; ++i) { // 5 s
        clock.SampleFrames(frame, static_cast<uint64_t>(ticks + 0.5));
        frame += 8;
        ticks += 8.0 * ticksPerFrame;
    }
    for (int i = 0; i < 30; ++i) {
        clock.SampleHost(0.2 * i, static_cast<uint64_t>(asfwhal::kTicksPerSecond * 0.2 * i));
    }
    CHECK(clock.Converged());
    const asfwhal::DeviceClock::Anchor a = clock.Derive(0.0);
    std::printf("  frame dll: %.4f ticks/frame (nominal %.4f), ppm=%.2f (expected 120), "
                "resets=%u\n",
                clock.FrameDll().Slope(), asfwhal::kTicksPerSecond / 48000.0, a.ppm,
                clock.FrameDll().Resets());
    CHECK(std::fabs(a.ppm - 120.0) < 5.0);
    CHECK(clock.FrameDll().Resets() == 0);
    // Anchor sample == the last frame fed; host seconds == ticks / 24.576e6.
    CHECK(a.sample == frame - 8);
    const double expectHost = (ticks - 8.0 * ticksPerFrame) / asfwhal::kTicksPerSecond;
    CHECK(std::fabs(a.hostSeconds - expectHost) < 100e-6);
    // Lead subtraction moves the anchor earlier by lead/24.576e6 s.
    const asfwhal::DeviceClock::Anchor b = clock.Derive(640.0 * 3072.0);
    CHECK(std::fabs((a.hostSeconds - b.hostSeconds) - 0.08) < 1e-6);
}

void TestDiscontinuityReanchors() {
    asfwhal::LinearDll dll;
    dll.Configure(1.0, 1.0, 0.1, 1.0, 50.0);
    for (int i = 0; i < 100; ++i) {
        dll.Sample(i, i * 1.0);
    }
    CHECK(dll.Resets() == 0);
    // A 1000-unit jump in y: must re-anchor, not slew through the filter.
    const bool reset = dll.Sample(100.0, 1100.0);
    CHECK(reset);
    CHECK(dll.Resets() == 1);
    CHECK(std::fabs(dll.YForX(101.0) - 1101.0) < 0.5);
    // Non-advancing x is ignored.
    CHECK(!dll.Sample(100.0, 5000.0));
}

} // namespace

int main() {
    TestUnwrap();
    TestStampExtension();
    TestHostDllTracksPpm();
    TestFrameDllAndAnchor();
    TestDiscontinuityReanchors();
    if (gFailures == 0) {
        std::printf("all checks passed\n");
        return 0;
    }
    std::printf("%d check(s) failed\n", gFailures);
    return 1;
}
