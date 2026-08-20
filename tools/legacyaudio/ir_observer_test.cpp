// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 ASFireWire Project
//
// ir_observer_test.cpp -- host check for the M2.8-B1 IR observer: the CIP
// parser round-trips through the SAME builder the TX path transmits with
// (CipHeaderBuilder), plus observer classification/continuity vectors.
// Platform-free; runs anywhere (`make check`).

#include "ir_observer.hpp"

#include "../../ASFWDriver/Audio/Wire/IEC61883/CipHeader.hpp"

#include <cstdio>
#include <cstring>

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

// Host-order isoch header quadlet as the kernel stores it (data_length |
// tag | channel | tcode | sy).
uint32_t MakeIsochHeader(uint32_t lengthBytes, uint32_t tag, uint32_t channel,
                         uint32_t sy) {
    return (lengthBytes << 16) | (tag << 14) | (channel << 8) | (0xAu << 4) | sy;
}

// One receive slot as NuDclRxRing lays it out: host-order header quadlet,
// then big-endian payload.
struct Slot {
    uint8_t bytes[4 + 300];
};

void FillSlot(Slot& slot, uint32_t channel, const ASFW::Protocols::Audio::IEC61883::CipHeaderWords& cip,
              uint32_t bodyBytes) {
    const uint32_t payloadBytes = 8 + bodyBytes;
    std::memset(slot.bytes, 0, sizeof(slot.bytes));
    const uint32_t header = MakeIsochHeader(payloadBytes, 1, channel, 0);
    std::memcpy(slot.bytes, &header, 4);
    StoreBe32(slot.bytes + 4, cip.q0);
    StoreBe32(slot.bytes + 8, cip.q1);
    // Body content is irrelevant to the observer; leave zeros.
}

void TestIsochHeaderParse() {
    const legacyaudio::IsochHeaderView v =
        legacyaudio::ParseIsochHeader(MakeIsochHeader(136, 1, 37, 0));
    CHECK(v.dataLengthBytes == 136);
    CHECK(v.tag == 1);
    CHECK(v.channel == 37);
    CHECK(v.sy == 0);
}

void TestCipRoundTrip() {
    using namespace ASFW::Protocols::Audio::IEC61883;
    CipHeaderConfig cfg;
    cfg.sid = 0x21;
    cfg.dbs = 2;
    cfg.fmt = 0x10;
    cfg.fdf = 0x04; // 96k SFC
    CipHeaderBuilder builder(cfg);

    uint8_t payload[8 + 2 * 4 * 16];
    const CipHeaderWords data = builder.BuildData(0x30, 0x1234);
    StoreBe32(payload, data.q0);
    StoreBe32(payload + 4, data.q1);
    std::memset(payload + 8, 0, sizeof(payload) - 8);

    legacyaudio::CipView view{};
    CHECK(legacyaudio::ParseCip(payload, sizeof(payload), view));
    CHECK(view.sid == 0x21);
    CHECK(view.dbs == 2);
    CHECK(view.fn == 0);
    CHECK(view.qpc == 0);
    CHECK(!view.sph);
    CHECK(view.dbc == 0x30);
    CHECK(view.fmt == 0x10);
    CHECK(view.fdf == 0x04);
    CHECK(view.syt == 0x1234);
    CHECK(view.dataBlocks == 16);

    // No-data packet: CIP-only, FDF 0xFF, SYT NO_INFO, zero blocks.
    const CipHeaderWords nodata = builder.BuildNoData(0x30);
    uint8_t empty[8];
    StoreBe32(empty, nodata.q0);
    StoreBe32(empty + 4, nodata.q1);
    legacyaudio::CipView emptyView{};
    CHECK(legacyaudio::ParseCip(empty, sizeof(empty), emptyView));
    CHECK(emptyView.dataBlocks == 0);
    CHECK(emptyView.fdf == 0xFF);
    CHECK(emptyView.syt == legacyaudio::kIrSytNoInfo);

    // Malformed: wrong EOH pattern in q1.
    uint8_t bad[8];
    StoreBe32(bad, data.q0);
    StoreBe32(bad + 4, data.q1 & 0x3FFFFFFFu);
    legacyaudio::CipView badView{};
    CHECK(!legacyaudio::ParseCip(bad, sizeof(bad), badView));

    // Ragged body: not a whole number of blocks.
    CHECK(!legacyaudio::ParseCip(payload, 8 + 5, badView));

    // Short buffer.
    CHECK(!legacyaudio::ParseCip(payload, 7, badView));
}

void TestObserverClassification() {
    using namespace ASFW::Protocols::Audio::IEC61883;
    CipHeaderConfig cfg;
    cfg.sid = 1;
    cfg.dbs = 2;
    cfg.fdf = 0x02; // 48k
    CipHeaderBuilder builder(cfg);

    legacyaudio::IrObserver obs;
    obs.Configure(37, 2);
    obs.BeginSegment();

    Slot slot{};
    const uint32_t capacity = sizeof(slot.bytes) - 4;

    // Data, data (continuous), empty, data (continuous across the empty),
    // data (DBC break).
    obs.TickBegin();
    FillSlot(slot, 37, builder.BuildData(0x00, 0x0100), 2 * 4 * 8);
    obs.ConsumeSlot(slot.bytes, capacity, 0x1000);
    FillSlot(slot, 37, builder.BuildData(0x08, 0x0200), 2 * 4 * 8);
    obs.ConsumeSlot(slot.bytes, capacity, 0x2000);
    FillSlot(slot, 37, builder.BuildNoData(0x10), 0);
    obs.ConsumeSlot(slot.bytes, capacity, 0x3000);
    FillSlot(slot, 37, builder.BuildData(0x10, 0x0300), 2 * 4 * 8);
    obs.ConsumeSlot(slot.bytes, capacity, 0x4000);
    FillSlot(slot, 37, builder.BuildData(0x20, 0x0400), 2 * 4 * 8); // expected 0x18
    obs.ConsumeSlot(slot.bytes, capacity, 0x5000);
    obs.TickEnd();

    CHECK(obs.packets_ == 5);
    CHECK(obs.dataPackets_ == 4);
    CHECK(obs.emptyPackets_ == 1);
    CHECK(obs.badPackets_ == 0);
    CHECK(obs.dbcBreaks_ == 1);
    CHECK(obs.sytValid_ == 4);
    CHECK(obs.sytNoInfo_ == 0);
    CHECK(obs.blocksAccum_ == 32);
    CHECK(obs.maxBurst_ == 5);
    CHECK(obs.wrongChannel_ == 0);
    CHECK(obs.wrongDbs_ == 0);

    // Wrong channel + oversized + NO_INFO SYT on a data packet.
    obs.TickBegin();
    FillSlot(slot, 12, builder.BuildData(0x28, 0x0500), 2 * 4 * 8);
    obs.ConsumeSlot(slot.bytes, capacity, 0x6000);
    CHECK(obs.wrongChannel_ == 1);

    FillSlot(slot, 37, builder.BuildData(0x30, 0x0600), 2 * 4 * 8);
    obs.ConsumeSlot(slot.bytes, 40 /* tiny capacity */, 0x7000);
    CHECK(obs.oversized_ == 1);
    CHECK(obs.badPackets_ == 1);

    FillSlot(slot, 37, builder.BuildData(0x38, legacyaudio::kIrSytNoInfo), 2 * 4 * 8);
    obs.ConsumeSlot(slot.bytes, capacity, 0x8000);
    obs.TickEnd();
    CHECK(obs.sytNoInfo_ == 1);
    CHECK(obs.maxBurst_ == 5); // burst of 3 did not beat the earlier 5

    // Recent ring: oversized packets record nothing CIP-derived but no entry
    // either (return before the record) -- newest entry is the NO_INFO one.
    CHECK(obs.RecentCount() >= 1);
    const legacyaudio::IrRecent& newest =
        obs.Recent()[(obs.RecentStart() + obs.RecentCount() - 1) % legacyaudio::kIrRecentEntries];
    CHECK(newest.syt == legacyaudio::kIrSytNoInfo);
    CHECK(newest.blocks == 8); // 64-byte body at DBS 2 = 8 data blocks
    CHECK(newest.stamp == 0x8000);
}

void TestSegmentReset() {
    using namespace ASFW::Protocols::Audio::IEC61883;
    CipHeaderConfig cfg;
    cfg.dbs = 2;
    CipHeaderBuilder builder(cfg);

    legacyaudio::IrObserver obs;
    obs.Configure(5, 0);
    obs.BeginSegment();

    Slot slot{};
    const uint32_t capacity = sizeof(slot.bytes) - 4;
    FillSlot(slot, 5, builder.BuildData(0x00, 0x100), 2 * 4 * 8);
    obs.ConsumeSlot(slot.bytes, capacity, 1);

    // A new segment must not count the DBC discontinuity across the gap.
    obs.BeginSegment();
    FillSlot(slot, 5, builder.BuildData(0x40, 0x200), 2 * 4 * 8);
    obs.ConsumeSlot(slot.bytes, capacity, 2);
    CHECK(obs.dbcBreaks_ == 0);
}

} // namespace

int main() {
    TestIsochHeaderParse();
    TestCipRoundTrip();
    TestObserverClassification();
    TestSegmentReset();
    if (gFailures == 0) {
        std::printf("ir_observer_test: all checks passed\n");
        return 0;
    }
    std::printf("ir_observer_test: %d FAILURE(S)\n", gFailures);
    return 1;
}
