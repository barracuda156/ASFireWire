// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 ASFireWire Project
//
// replay_planner.hpp -- the TX cadence slaved to the device's own TX stream
// (BUILD_PLAN.md "M2.8 plan", decision 3; Linux "media clock recovery",
// amdtp-stream.c:506-558 cache_seq/pool_replayed_seq, priming :1588-1630,
// dice enables it with replay=true/on_the_fly=false, dice-stream.c:453).
//
// Mechanism, per received device-TX packet (the IR engine, RT thread):
// cache (syt_offset, data_blocks) -- syt_offset rebased to the packet's
// arrival cycle minus the transfer delay exactly like compute_syt_offset
// (amdtp-stream.c:469-487), SYT_NO_INFO cached as-is. Per host-TX cycle
// (planned here, run-loop thread, half a ring lap ahead of the DMA): pop the
// next cache entry and replay it verbatim -- data iff data_blocks != 0, SYT
// from the cached offset -- so over any window the host sends exactly as
// many data packets as the device did: the host paces at the device's
// clock with no control loop. Until the cache holds `primeEntries` the plan
// is the encoder's ideal SYT machine (the proven M2.5 cadence); Linux
// transmits skip packets until primed, we transmit the ideal cadence and
// accept one cadence-phase step at the switch (documented in the M2.8-C
// output section).
//
// Shapes: a replayed cycle may want a different slot shape (data/empty)
// than the slot's DCL currently has. The filler encodes the planned shape
// (ITxPlan::NextCycle) and records it (Encoded); Service() then reshapes
// every slot the filler passed since the last call (SetSlotBytes + one
// CommitSlots batch: a branch change on the slot's predecessor, never a DCL
// re-import) -- after the DMA passed the slot this lap, before it comes
// around again. The planner keeps a half-lap lead, so the run loop has
// ~40 ms (640-slot ring) to apply each lap's changes; a late apply is
// counted (one wrong-length packet on the wire), never fatal.
//
// Platform-free: the ring operations are abstracted (ISlotReshaper) so the
// planner runs under `make check` with synthetic device cadences.

#pragma once

#include "spsc_ring.hpp"

#include "../../legacyaudio/amdtp_tx_encoder.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace asfwhal {

/// One cached device-TX packet (Linux seq_desc): syt_offset in ticks
/// relative to the arrival cycle minus transfer delay (0..16 cycles), or
/// kSytNoInfo; data blocks (0 = empty packet).
struct ReplayEntry {
    uint32_t sytOffset{0};
    uint32_t dataBlocks{0};
};

constexpr uint32_t kReplayNoInfo = 0xFFFFu;

/// compute_syt_offset, amdtp-stream.c:469-487, verbatim logic: unfold the
/// 4-bit SYT cycle against the arrival cycle's low 4 bits, convert to ticks,
/// subtract the transfer delay (wrapping by the 16-cycle SYT modulus).
[[nodiscard]] constexpr uint32_t ComputeReplaySytOffset(uint32_t syt, uint32_t arrivalCycle,
                                                        uint32_t transferDelayTicks) {
    const uint32_t cycleLo = (arrivalCycle % 8000u) & 0x0Fu;
    uint32_t sytCycleLo = (syt & 0xF000u) >> 12;
    if (sytCycleLo < cycleLo) {
        sytCycleLo += 16u;
    }
    sytCycleLo -= cycleLo;
    uint32_t offset = sytCycleLo * 3072u + (syt & 0x0FFFu);
    if (offset < transferDelayTicks) {
        offset += 16u * 3072u;
    }
    return offset - transferDelayTicks;
}

/// What the planner needs from the TX ring (NuDclTxRing in production).
class ISlotReshaper {
  public:
    virtual ~ISlotReshaper();
    virtual bool SetSlotBytes(uint32_t index, uint32_t bytes) = 0;
    virtual bool CommitSlots(const uint32_t* indices, uint32_t count, std::string& error) = 0;
};

struct ReplayStats {
    uint32_t flips{0};         ///< slot reshapes applied
    uint32_t late{0};          ///< reshapes applied after the DMA passed the slot again
    uint32_t fallback{0};      ///< cycles planned from the ideal machine after the switch
    uint32_t notifyErrors{0};
    uint32_t stalePlans{0};    ///< refills the filler made from a lap-old plan (run loop stalled > lead)
    uint32_t cacheDrops{0};    ///< device packets dropped because the cache was full
    uint32_t cacheHighWater{0};
    bool replaying{false};     ///< switched from the ideal cadence to replay
};

class ReplayPlanner {
  public:
    ReplayPlanner();

    struct Config {
        uint32_t ringSlots{640};
        uint32_t dataBytes{0};
        uint32_t emptyBytes{8};
        uint32_t wireRateHz{48000}; ///< for the ideal machine (dual-wire: halved)
        uint32_t sytInterval{8};    ///< data blocks per data packet (shape guard)
        uint32_t leadSlots{0};      ///< 0 = ringSlots / 2
        uint32_t primeEntries{0};   ///< 0 = ringSlots
        uint32_t cacheEntries{4096};
    };

    /// Session-scoped: sizes the cache and the plan arrays.
    [[nodiscard]] bool Configure(const Config& config, std::string& error);

    /// Segment-scoped: resets the ideal machine and plans lap 0 as the
    /// baked pattern (the prefill reads it), keeps the cache as is.
    void SegmentStart(const std::vector<uint32_t>& bakedBytes);
    void SegmentStop();

    // ---- RT side (IR engine) ----
    /// The replay cache producer. Returns false when the cache is full.
    bool PushDeviceEntry(const ReplayEntry& entry);

    // ---- RT side (filler) ----
    /// Reads the plan for `slot`'s next transmission (true = data).
    [[nodiscard]] bool NextCycle(uint32_t slot, uint32_t* outSytOffset);
    /// Records what the filler encoded into `slot` (for the apply step).
    void Encoded(uint32_t slot, bool carriesData);

    // ---- run-loop side ----
    /// `fillerRefills` = absolute refill count (slots the filler has passed
    /// since the segment's prefill; 64-bit -- a 32-bit count wraps after six
    /// days and 2^32 is not a multiple of the ring length). Applies shapes
    /// for passed slots and plans ahead.
    void Service(ISlotReshaper& ring, uint64_t fillerRefills);

    [[nodiscard]] const ReplayStats& Stats() const { return stats_; }
    [[nodiscard]] uint32_t CacheCount() const { return cache_.Count(); }
    [[nodiscard]] uint32_t PlannedAhead(uint64_t fillerRefills) const {
        return static_cast<uint32_t>(planCursor_ - fillerRefills);
    }
    [[nodiscard]] const Config& GetConfig() const { return config_; }

  private:
    void PlanOne(uint32_t slot);

    Config config_;
    uint32_t leadSlots_{0};
    uint32_t primeEntries_{0};
    SpscRing<ReplayEntry> cache_;
    legacyaudio::SytSequence ideal_;

    // Per slot: planned cadence for the slot's NEXT refill (bit 31 = data,
    // low 16 = syt offset), written by the run loop, read by the filler --
    // relaxed atomic builtins (gcc 4.7+/clang; no std::atomic_ref, which the
    // 10.15 libc++ lacks), one 32-bit word so a read never tears.
    std::vector<uint32_t> plan_;
    // Per slot: 1 if the filler's last refill encoded a data packet
    // (RT writer, run-loop reader).
    std::vector<uint32_t> encodedData_;
    // Per slot: the shape the DCL currently has (run-loop only).
    std::vector<uint32_t> dclBytes_;
    std::vector<uint32_t> pendingIndices_;

    uint64_t planCursor_{0};  ///< absolute refill index planned up to (exclusive)
    uint64_t applyCursor_{0}; ///< absolute refill index applied up to (exclusive)
    ReplayStats stats_;
    bool segmentActive_{false};
};

} // namespace asfwhal
