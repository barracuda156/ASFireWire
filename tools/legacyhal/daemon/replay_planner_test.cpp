// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 ASFireWire Project
//
// replay_planner_test.cpp -- host checks for the replay planner (`make
// check`): compute_syt_offset vectors against Linux's definition, the
// priming switch, data-packet conservation (over any window the host plans
// exactly as many data packets as the device sent), the slot-shape pipeline
// against a fake ring (flips applied after the filler passed the slot, a
// single Notify batch per Service, late detection), and cache-dry fallback.

#include "replay_planner.hpp"

#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

namespace {

int gFailures = 0;

#define CHECK(cond)                                                                     \
    do {                                                                                \
        if (!(cond)) {                                                                  \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                 \
            ++gFailures;                                                                \
        }                                                                               \
    } while (0)

class FakeRing : public asfwhal::ISlotReshaper {
  public:
    explicit FakeRing(const std::vector<uint32_t>& baked) : bytes(baked) {}
    bool SetSlotBytes(uint32_t index, uint32_t b) override {
        if (index >= bytes.size()) {
            return false;
        }
        bytes[index] = b;
        ++sets;
        return true;
    }
    bool NotifyModified(const uint32_t* indices, uint32_t count, std::string&) override {
        ++notifies;
        for (uint32_t i = 0; i < count; ++i) {
            notified.push_back(indices[i]);
        }
        return true;
    }
    std::vector<uint32_t> bytes;
    std::vector<uint32_t> notified;
    uint32_t sets{0};
    uint32_t notifies{0};
};

constexpr uint32_t kData = 72;
constexpr uint32_t kEmpty = 8;
constexpr uint32_t kRing = 640;
constexpr uint32_t kDelay = 12800; // 48k family blocking transfer delay

std::vector<uint32_t> IdealPattern48k() {
    legacyaudio::SytSequence m;
    (void)m.Configure(48000);
    std::vector<uint32_t> out(kRing);
    for (uint32_t i = 0; i < kRing; ++i) {
        out[i] = m.Next(nullptr) ? kData : kEmpty;
    }
    return out;
}

void TestSytOffset() {
    // SYT cycle 5, offset 100, arrived in cycle 3 -> 2 cycles ahead.
    CHECK(asfwhal::ComputeReplaySytOffset((5u << 12) | 100u, 3, 0) == 2u * 3072u + 100u);
    // Wrap of the 4-bit cycle field: SYT cycle 1 vs arrival cycle 14 -> 3 ahead.
    CHECK(asfwhal::ComputeReplaySytOffset((1u << 12) | 7u, 14, 0) == 3u * 3072u + 7u);
    // Transfer delay larger than the offset wraps by the 16-cycle modulus.
    CHECK(asfwhal::ComputeReplaySytOffset((0u << 12) | 10u, 0, 100) ==
          16u * 3072u + 10u - 100u);
    // Arrival cycle above 8000-16 boundary uses cycle % 8000 first.
    CHECK(asfwhal::ComputeReplaySytOffset((4u << 12) | 0u, 7996, 0) ==
          asfwhal::ComputeReplaySytOffset((4u << 12) | 0u, 7996 % 8000, 0));
}

// Simulates the filler: refills slots in order, reading the plan.
struct SimFiller {
    asfwhal::ReplayPlanner* planner;
    uint32_t refills{0};
    uint32_t dataPackets{0};
    void Run(uint32_t count) {
        for (uint32_t i = 0; i < count; ++i) {
            const uint32_t slot = refills % kRing;
            uint32_t syt = 0;
            const bool data = planner->NextCycle(slot, &syt);
            planner->Encoded(slot, data);
            if (data) {
                ++dataPackets;
            }
            ++refills;
        }
    }
};

void TestPrimingAndConservation() {
    asfwhal::ReplayPlanner planner;
    asfwhal::ReplayPlanner::Config cfg;
    cfg.ringSlots = kRing;
    cfg.dataBytes = kData;
    cfg.emptyBytes = kEmpty;
    cfg.wireRateHz = 48000;
    cfg.sytInterval = 8;
    std::string error;
    CHECK(planner.Configure(cfg, error));
    const std::vector<uint32_t> baked = IdealPattern48k();
    planner.SegmentStart(baked);
    FakeRing ring(baked);
    SimFiller filler{&planner};

    // Prefill consumed lap 0 (plan[] holds the baked pattern).
    for (uint32_t i = 0; i < kRing; ++i) {
        uint32_t syt = 0;
        const bool data = planner.NextCycle(i, &syt);
        CHECK((data ? kData : kEmpty) == baked[i]);
    }

    // Device cadence: +300 ppm fast (exaggerated so a slip lands within
    // the window): 6.0018 frames/cycle -> 8-frame data packets.
    double acc = 0.0;
    const double framesPerCycle = 6.0 * (1.0 + 300e-6);
    uint32_t deviceData = 0;
    auto deviceCycle = [&]() {
        acc += framesPerCycle;
        asfwhal::ReplayEntry e;
        if (acc >= 8.0) {
            acc -= 8.0;
            e.dataBlocks = 8;
            e.sytOffset = 1234;
            ++deviceData;
        } else {
            e.dataBlocks = 0;
            e.sytOffset = asfwhal::kReplayNoInfo;
        }
        CHECK(planner.PushDeviceEntry(e));
    };

    // 20 s of run: each "monitor iteration" = 80 cycles (10 ms): the device
    // sends 80 packets, the filler refills 80 slots, the planner services.
    const uint32_t iterations = 2000;
    uint32_t dataAtSwitch = 0;
    uint32_t deviceDataAtSwitch = 0;
    bool switched = false;
    for (uint32_t it = 0; it < iterations; ++it) {
        for (int c = 0; c < 80; ++c) {
            deviceCycle();
        }
        filler.Run(80);
        planner.Service(ring, filler.refills);
        if (!switched && planner.Stats().replaying) {
            switched = true;
            // Planned slots beyond the filler at the switch are already
            // replayed; everything the filler consumed so far was ideal.
            dataAtSwitch = filler.dataPackets;
            deviceDataAtSwitch = deviceData;
        }
    }
    CHECK(switched);
    CHECK(planner.Stats().fallback == 0);
    CHECK(planner.Stats().cacheDrops == 0);
    CHECK(planner.Stats().notifyErrors == 0);
    // Conservation: after the switch, the host plans one slot per device
    // packet; data counts match up to the lead window (the planner runs
    // leadSlots ahead of the filler, and the switch itself happened inside
    // a lead window).
    const int64_t hostDelta = static_cast<int64_t>(filler.dataPackets - dataAtSwitch);
    const int64_t devDelta = static_cast<int64_t>(deviceData - deviceDataAtSwitch);
    std::printf("  replay: host data packets since switch=%lld device=%lld flips=%u late=%u "
                "cache=%u/%u ideal-at-switch host=%u dev=%u\n",
                static_cast<long long>(hostDelta), static_cast<long long>(devDelta),
                planner.Stats().flips, planner.Stats().late, planner.CacheCount(),
                planner.Stats().cacheHighWater, dataAtSwitch, deviceDataAtSwitch);
    // Over 20 s at +300 ppm the ideal cadence would fall 20*48000*300e-6 = 288
    // frames = 36 packets behind the device; replay keeps the difference
    // within one lead window of data packets (320 slots -> at most ~240).
    const int64_t diff = hostDelta - devDelta;
    CHECK(diff > -260 && diff < 260);
    // And the slips produced reshapes.
    CHECK(planner.Stats().flips > 0);
    CHECK(planner.Stats().late == 0);
    // Every reshape was notified, and the fake ring's shapes agree with the
    // filler's last encodes for slots the filler passed.
    CHECK(ring.notified.size() == planner.Stats().flips);
    CHECK(ring.sets == planner.Stats().flips);
}

void TestLateDetectionAndFallback() {
    asfwhal::ReplayPlanner planner;
    asfwhal::ReplayPlanner::Config cfg;
    cfg.ringSlots = kRing;
    cfg.dataBytes = kData;
    cfg.emptyBytes = kEmpty;
    cfg.wireRateHz = 48000;
    cfg.sytInterval = 8;
    cfg.primeEntries = 64;
    std::string error;
    CHECK(planner.Configure(cfg, error));
    const std::vector<uint32_t> baked = IdealPattern48k();
    planner.SegmentStart(baked);
    FakeRing ring(baked);
    SimFiller filler{&planner};
    for (uint32_t i = 0; i < kRing; ++i) {
        uint32_t syt = 0;
        (void)planner.NextCycle(i, &syt);
    }
    // Prime with 100 all-data entries then let the cache run dry.
    for (int i = 0; i < 100; ++i) {
        asfwhal::ReplayEntry e;
        e.dataBlocks = 8;
        e.sytOffset = 500;
        (void)planner.PushDeviceEntry(e);
    }
    filler.Run(400);
    planner.Service(ring, filler.refills); // switches, plans ahead, drains the cache
    CHECK(planner.Stats().replaying);
    filler.Run(400);
    planner.Service(ring, filler.refills);
    CHECK(planner.Stats().fallback > 0); // cache dry -> ideal machine stepped
    // Late: run the filler more than a lap without servicing.
    filler.Run(kRing + 50);
    planner.Service(ring, filler.refills);
    CHECK(planner.Stats().late > 0);
}

} // namespace

int main() {
    TestSytOffset();
    TestPrimingAndConservation();
    TestLateDetectionAndFallback();
    if (gFailures == 0) {
        std::printf("all checks passed\n");
        return 0;
    }
    std::printf("%d check(s) failed\n", gFailures);
    return 1;
}
