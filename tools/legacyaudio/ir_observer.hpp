// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 ASFireWire Project
//
// ir_observer.hpp -- content-side observation of a DICE device's TX (device
// -> host) AMDTP stream for the M2.8-B1 probe rung. Parses each received
// slot (captured isoch header quadlet + big-endian CIP payload) and keeps
// RT-safe counters: packet classes, DBC continuity, SYT validity, data-block
// accumulation (the device's sample clock made countable) and consumption
// burstiness. This is the seed of the M2.8 daemon's replay cache + clock
// observer; B1 only records.
//
// Threading: ConsumeSlot/TickBegin/TickEnd run on the RT filler thread -- no
// allocation, no locks, no I/O. Counters are volatile uint32_t with a single
// writer; the run-loop thread reads them racily for the heartbeat (same
// contract as FillerContext's counters). The recent-packet ring is written
// RT and must only be read after the RT thread stopped.
//
// Layer note: this is content knowledge (CIP), so it lives tool-side, NOT in
// Isoch/Legacy -- the ring below it stays payload-opaque (CLAUDE.md layer
// rule).

#pragma once

#include "ir_sink.hpp"

#include <cstdint>

namespace legacyaudio {

/// Captured isoch header quadlet, host byte order (the kernel stores it
/// swapped; UniversalReceiver.cpp:1009 precedent). Wire layout, OHCI 8.7.2 /
/// IEEE 1394 isoch block header: [31:16]=data_length [15:14]=tag
/// [13:8]=channel [7:4]=tcode(0xA) [3:0]=sy.
struct IsochHeaderView {
    uint32_t dataLengthBytes{0};
    uint32_t tag{0};
    uint32_t channel{0};
    uint32_t sy{0};
};

[[nodiscard]] constexpr IsochHeaderView ParseIsochHeader(uint32_t header) {
    IsochHeaderView v{};
    v.dataLengthBytes = (header >> 16) & 0xFFFFu;
    v.tag = (header >> 14) & 0x3u;
    v.channel = (header >> 8) & 0x3Fu;
    v.sy = header & 0xFu;
    return v;
}

/// Parsed two-quadlet CIP header + derived block count. Layout per IEC
/// 61883-1 (identical to CipHeader.cpp's builder, round-tripped by the host
/// check): Q0 [31:30]=00 [29:24]=SID [23:16]=DBS [15:14]=FN [13:11]=QPC
/// [10]=SPH [7:0]=DBC; Q1 [31:30]=10(EOH) [29:24]=FMT [23:16]=FDF [15:0]=SYT.
struct CipView {
    uint8_t sid{0};
    uint8_t dbs{0};
    uint8_t fn{0};
    uint8_t qpc{0};
    bool sph{false};
    uint8_t dbc{0};
    uint8_t fmt{0};
    uint8_t fdf{0};
    uint16_t syt{0};
    uint32_t dataBlocks{0}; ///< (payloadBytes - 8) / (dbs * 4); 0 for CIP-only
};

/// Parses `payloadBytes` of big-endian wire payload starting at the CIP
/// header. Returns false (and leaves `out` unspecified) for anything that is
/// not a well-formed two-quadlet CIP data/no-data packet: short payload, bad
/// EOH bits, zero DBS with a nonempty body, or a body that is not a whole
/// number of data blocks.
[[nodiscard]] bool ParseCip(const uint8_t* payload, uint32_t payloadBytes, CipView& out);

constexpr uint16_t kIrSytNoInfo = 0xFFFF;
constexpr uint32_t kIrRecentEntries = 32;

/// One recent-packet record for the end-of-run report.
struct IrRecent {
    uint32_t stamp{0}; ///< arrival CYCLE_TIMER (slot timestamp)
    uint16_t syt{0};
    uint8_t dbc{0};
    uint8_t fdf{0};
    uint16_t lengthBytes{0};
    uint16_t blocks{0};
};

class IrObserver : public IIrSink {
  public:
    IrObserver() = default;

    /// Session-scoped setup. `expectedChannel` gates a mismatch counter (the
    /// DMA already filters by channel; a mismatch means a wiring bug).
    /// `expectedDbs` is the wire DBS the TX layout predicts (audio *
    /// (dualWire ? 2 : 1) + midi quadlets); 0 = don't check.
    void Configure(uint32_t expectedChannel, uint32_t expectedDbs) override;

    /// Resets per-segment continuity (NOT the accumulated counters) --
    /// call before each segment's ring starts.
    void BeginSegment() override;

    /// RT: consume one receive slot. `slotData` = captured header quadlet +
    /// payload (NuDclRxRing::SlotData), `capacityBytes` = the ring's payload
    /// capacity, `stamp` = the slot's timestamp.
    void ConsumeSlot(const uint8_t* slotData, uint32_t capacityBytes, uint32_t stamp) override;

    /// RT: bracket one filler tick to measure consumption burstiness.
    void TickBegin() override { tickConsumed_ = 0; }
    void TickEnd() override {
        if (tickConsumed_ > maxBurst_) {
            maxBurst_ = tickConsumed_;
        }
    }

    [[nodiscard]] const IrObserver& Stats() const override { return *this; }

    // ---- counters (single RT writer; racy reads are fine) ----
    volatile uint32_t packets_{0};
    volatile uint32_t dataPackets_{0};
    volatile uint32_t emptyPackets_{0};   ///< CIP-only (8-byte payload)
    volatile uint32_t badPackets_{0};     ///< malformed CIP / impossible length
    volatile uint32_t oversized_{0};      ///< data_length exceeded slot capacity
    volatile uint32_t wrongChannel_{0};
    volatile uint32_t wrongDbs_{0};       ///< DBS != expected (counted once per packet)
    volatile uint32_t dbcBreaks_{0};      ///< data-packet DBC != previous data DBC + blocks
    volatile uint32_t sytValid_{0};       ///< data packets with SYT != NO_INFO
    volatile uint32_t sytNoInfo_{0};      ///< data packets with SYT == NO_INFO
    volatile uint32_t blocksAccum_{0};    ///< running data-block count (wraps; use deltas)
    volatile uint32_t maxBurst_{0};       ///< max slots consumed in one tick

    // ---- recent-packet ring (read only after the RT thread stopped) ----
    [[nodiscard]] const IrRecent* Recent() const { return recent_; }
    [[nodiscard]] uint32_t RecentCount() const {
        return recentTotal_ < kIrRecentEntries ? recentTotal_ : kIrRecentEntries;
    }
    /// Index of the OLDEST valid entry in Recent() (walk kIrRecentEntries
    /// forward, modulo).
    [[nodiscard]] uint32_t RecentStart() const {
        return recentTotal_ < kIrRecentEntries ? 0 : recentTotal_ % kIrRecentEntries;
    }

  private:
    uint32_t expectedChannel_{0xFFFFFFFFu};
    uint32_t expectedDbs_{0};
    bool haveLastData_{false};
    uint8_t lastDataDbc_{0};
    uint32_t lastDataBlocks_{0};
    uint32_t tickConsumed_{0};
    uint32_t recentTotal_{0};
    IrRecent recent_[kIrRecentEntries];
};

} // namespace legacyaudio
