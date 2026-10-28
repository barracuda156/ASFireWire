// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 ASFireWire Project
//
// shm_test.cpp -- host checks for the shared plane (`make check`): the C99
// layout pins compile in C++ too, the anchor seqlock round-trips (including
// the split 64-bit/double words), the ring index math wraps, the output
// source zeroes what it pulled and counts underruns against the client's
// write cursor, the input writer wraps, and the IR engine decodes AM824
// (incl. dual-wire un-pairing) into the input ring and feeds the replay
// cache with Linux-rebased SYT offsets.

#include "ir_engine.hpp"
#include "replay_planner.hpp"
#include "shm_source.hpp"

#include "../../legacyaudio/ir_observer.hpp"
#include "../shared/asfw_hal_shm.h"

#include <cstdio>
#include <cstring>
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

void StoreBe32(uint8_t* p, uint32_t v) {
    p[0] = static_cast<uint8_t>(v >> 24);
    p[1] = static_cast<uint8_t>(v >> 16);
    p[2] = static_cast<uint8_t>(v >> 8);
    p[3] = static_cast<uint8_t>(v);
}

void TestAnchorSeqlock() {
    asfw_hal_anchor anchor;
    std::memset(&anchor, 0, sizeof(anchor));
    asfw_hal_anchor_view in;
    in.epoch = 7;
    in.valid = 1;
    in.rate_hz = 48000;
    in.sample = -123456789012LL;
    in.host = 0x1122334455667788ull;
    in.htpf = 20.833333333333332;
    in.published = 99;
    in.ppm_x1000 = -4500;
    asfw_hal_anchor_write(&anchor, &in);
    CHECK((anchor.seq & 1u) == 0);
    asfw_hal_anchor_view out;
    CHECK(asfw_hal_anchor_read(&anchor, &out) == 1);
    CHECK(out.epoch == 7 && out.valid == 1 && out.rate_hz == 48000);
    CHECK(out.sample == in.sample);
    CHECK(out.host == in.host);
    CHECK(out.htpf == in.htpf);
    CHECK(out.published == 99);
    CHECK(out.ppm_x1000 == -4500);
    // A busy writer (odd seq) is never returned.
    anchor.seq |= 1u;
    CHECK(asfw_hal_anchor_read(&anchor, &out) == 0);
    anchor.seq &= ~1u;
    // Mapping: 480 frames later is 480*htpf host ticks later.
    const uint64_t h = asfw_hal_host_for_sample(&out, in.sample + 480);
    CHECK(h == in.host + 10000ull);
    const double s = asfw_hal_sample_for_host(&out, in.host + 10000ull);
    CHECK(s > static_cast<double>(in.sample + 480) - 0.01 &&
          s < static_cast<double>(in.sample + 480) + 0.01);
}

void TestLayout() {
    CHECK(sizeof(asfw_hal_control) == 1088);
    CHECK(offsetof(asfw_hal_control, anchor) == 1024);
    CHECK(asfw_hal_ring_index(1024, 1024 + 5) == 5);
    CHECK(asfw_hal_ring_index(1024, -1) == 1023);
    CHECK(asfw_hal_segment_bytes(32768, 2, 2) == 4096u + 262144u + 262144u);
    CHECK(asfw_hal_segment_bytes(16, 2, 0) == 4096u + 4096u);
}

void TestOutputSource() {
    asfw_hal_control control;
    std::memset(&control, 0, sizeof(control));
    std::vector<int32_t> ring(64 * 2, 0);
    asfwhal::ShmOutputSource src;
    src.Configure(ring.data(), 64, 2, &control);
    control.io_active = 1;
    control.client_write_lo = 68;
    int32_t dest[64 * 2];
    CHECK(src.Pull(dest, 60) == 60); // frames 0..59: zeros, no underrun (60 <= 68)
    CHECK(src.UnderrunFrames() == 0);
    // Client writes frames 60..67 (wrapping), ahead of the pull.
    for (int f = 60; f < 68; ++f) {
        ring[static_cast<std::size_t>(f & 63) * 2 + 0] = f;
        ring[static_cast<std::size_t>(f & 63) * 2 + 1] = -f;
    }
    std::memset(dest, 0x55, sizeof(dest));
    CHECK(src.Pull(dest, 8) == 8); // frames 60..67 across the wrap
    for (int i = 0; i < 8; ++i) {
        CHECK(dest[i * 2] == 60 + i && dest[i * 2 + 1] == -(60 + i));
    }
    CHECK(src.Cursor() == 68);
    // Pulled frames were zeroed.
    for (int f = 60; f < 68; ++f) {
        CHECK(ring[static_cast<std::size_t>(f & 63) * 2] == 0);
    }
    // Pulling beyond the client's write cursor counts underrun.
    CHECK(src.Pull(dest, 4) == 4);
    CHECK(src.UnderrunFrames() == 4);
    control.io_active = 0;
    CHECK(src.Pull(dest, 4) == 4);
    CHECK(src.UnderrunFrames() == 4);
}

void TestInputWriterWrap() {
    std::vector<int32_t> ring(16 * 2, 0);
    asfwhal::ShmInputWriter w;
    w.Configure(ring.data(), 16, 2);
    int32_t frames[6 * 2];
    for (int i = 0; i < 6; ++i) {
        frames[i * 2] = 100 + i;
        frames[i * 2 + 1] = 200 + i;
    }
    w.Write(frames, 6, 13); // 13,14,15,0,1,2
    CHECK(ring[13 * 2] == 100 && ring[15 * 2 + 1] == 202);
    CHECK(ring[0 * 2] == 103 && ring[2 * 2 + 1] == 205);
}

// Builds a device TX packet: isoch header quadlet (host order) + CIP + body.
std::vector<uint8_t> MakePacket(uint32_t channel, uint8_t dbs, uint8_t dbc, uint16_t syt,
                                uint32_t blocks, const std::vector<uint32_t>& quadlets) {
    const uint32_t len = 8 + 4 * static_cast<uint32_t>(quadlets.size());
    std::vector<uint8_t> p(4 + len, 0);
    const uint32_t header = (len << 16) | (1u << 14) | (channel << 8) | (0xAu << 4);
    std::memcpy(p.data(), &header, 4);
    ASFW::Protocols::Audio::IEC61883::CipHeaderConfig cfg{};
    cfg.sid = 1;
    cfg.dbs = dbs;
    cfg.fmt = 0x10;
    cfg.fdf = 0x02;
    ASFW::Protocols::Audio::IEC61883::CipHeaderBuilder b(cfg);
    const auto words = blocks != 0 ? b.BuildData(dbc, syt) : b.BuildNoData(dbc);
    StoreBe32(p.data() + 4, words.q0);
    StoreBe32(p.data() + 8, words.q1);
    for (std::size_t i = 0; i < quadlets.size(); ++i) {
        StoreBe32(p.data() + 12 + 4 * i, quadlets[i]);
    }
    return p;
}

void TestIrEngine() {
    asfwhal::ReplayPlanner planner;
    asfwhal::ReplayPlanner::Config pc;
    pc.ringSlots = 640;
    pc.dataBytes = 72;
    pc.emptyBytes = 8;
    pc.wireRateHz = 48000;
    std::string error;
    CHECK(planner.Configure(pc, error));

    std::vector<int32_t> outRing(4096 * 2, 0);
    std::vector<int32_t> inRing(4096 * 2, 0);
    asfwhal::ShmOutputSource pull;
    pull.Configure(outRing.data(), 4096, 2, nullptr);
    asfwhal::ShmInputWriter input;
    input.Configure(inRing.data(), 4096, 2);

    asfwhal::IrEngine engine;
    asfwhal::IrEngine::Config ec;
    ec.planner = &planner;
    ec.transferDelayTicks = 12800;
    ec.dualWire = false;
    ec.txAudio = 2;
    ec.txMidi = 0;
    ec.input = &input;
    ec.pullClock = &pull;
    ec.inLead = 64;
    engine.Configure(ec);
    engine.Configure(5, 2);
    engine.BeginSegment();

    // Advance the pull clock to 1000 so the input label = 1064.
    int32_t scratch[8 * 2];
    for (int i = 0; i < 125; ++i) {
        (void)pull.Pull(scratch, 8);
    }
    CHECK(pull.Cursor() == 1000);

    // A data packet: 8 blocks x 2 channels of AM824 samples.
    std::vector<uint32_t> q;
    for (uint32_t f = 0; f < 8; ++f) {
        q.push_back(0x40000000u | ((0x100u + f) & 0xFFFFFFu));
        q.push_back(0x40000000u | ((0xFFFF00u - f) & 0xFFFFFFu)); // negative samples
    }
    const uint32_t stamp = (3u << 25) | (100u << 12);
    const uint16_t syt = static_cast<uint16_t>(((100u + 3u) & 0xFu) << 12 | 0x123u);
    const std::vector<uint8_t> pkt = MakePacket(5, 2, 0, syt, 8, q);
    engine.TickBegin();
    engine.ConsumeSlot(pkt.data(), 256, stamp);
    engine.TickEnd();
    CHECK(engine.Stats().dataPackets_ == 1);
    CHECK(engine.CaptureFrames() == 8);
    // Decoded samples landed at 1064.. in the input ring.
    CHECK(inRing[1064 * 2] == 0x100);
    CHECK(inRing[1064 * 2 + 1] == -256); // 0xFFFF00 sign-extended
    CHECK(inRing[(1064 + 7) * 2] == 0x107);
    // Replay cache got one data entry with the Linux-rebased offset:
    // syt cycle (103 & 0xF = 7) vs arrival (100 & 0xF = 4) -> 3 cycles +
    // 0x123, minus the 12800-tick transfer delay.
    CHECK(planner.CacheCount() == 1);
    const uint32_t expect = asfwhal::ComputeReplaySytOffset(syt, 100, 12800);
    CHECK(expect == 3u * 3072u + 0x123u + 16u * 3072u - 12800u ||
          expect == 3u * 3072u + 0x123u - 12800u);

    // An empty packet caches as (NO_INFO, 0).
    const std::vector<uint8_t> empty = MakePacket(5, 2, 8, 0xFFFF, 0, {});
    engine.ConsumeSlot(empty.data(), 256, stamp + (1u << 12));
    CHECK(planner.CacheCount() == 2);
    CHECK(engine.Stats().emptyPackets_ == 1);

    // Dual-wire: 2 PCM channels -> DBS 4, blocks [ch0A ch0B ch1A ch1B].
    asfwhal::IrEngine::Config dc = ec;
    dc.dualWire = true;
    asfwhal::IrEngine dw;
    dw.Configure(dc);
    dw.Configure(5, 4);
    dw.BeginSegment();
    std::vector<uint32_t> q2;
    for (uint32_t blk = 0; blk < 16; ++blk) {
        q2.push_back(0x40000000u | (1000u + 2 * blk));     // ch0 frame A
        q2.push_back(0x40000000u | (1000u + 2 * blk + 1)); // ch0 frame B
        q2.push_back(0x40000000u | (2000u + 2 * blk));     // ch1 frame A
        q2.push_back(0x40000000u | (2000u + 2 * blk + 1)); // ch1 frame B
    }
    const std::vector<uint8_t> pkt2 = MakePacket(5, 4, 0, syt, 16, q2);
    dw.ConsumeSlot(pkt2.data(), 512, stamp);
    CHECK(dw.CaptureFrames() == 32);
    // Frame 0 = [ch0A(blk0), ch1A(blk0)], frame 1 = [ch0B, ch1B], frame 2 = blk1 A...
    CHECK(inRing[1064 * 2] == 1000 && inRing[1064 * 2 + 1] == 2000);
    CHECK(inRing[1065 * 2] == 1001 && inRing[1065 * 2 + 1] == 2001);
    CHECK(inRing[1066 * 2] == 1002 && inRing[1066 * 2 + 1] == 2002);
}

} // namespace

int main() {
    TestAnchorSeqlock();
    TestLayout();
    TestOutputSource();
    TestInputWriterWrap();
    TestIrEngine();
    if (gFailures == 0) {
        std::printf("all checks passed\n");
        return 0;
    }
    std::printf("%d check(s) failed\n", gFailures);
    return 1;
}
