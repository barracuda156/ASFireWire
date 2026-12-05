// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 ASFireWire Project

#include "replay_planner.hpp"

namespace asfwhal {

ISlotReshaper::~ISlotReshaper() {}

ReplayPlanner::ReplayPlanner() {}

bool ReplayPlanner::Configure(const Config& config, std::string& error) {
    if (config.ringSlots == 0 || config.dataBytes == 0 || config.emptyBytes == 0) {
        error = "replay planner: bad geometry";
        return false;
    }
    config_ = config;
    leadSlots_ = config.leadSlots != 0 ? config.leadSlots : config.ringSlots / 2;
    if (leadSlots_ == 0 || leadSlots_ >= config.ringSlots) {
        error = "replay planner: lead must be within (0, ringSlots)";
        return false;
    }
    primeEntries_ = config.primeEntries != 0 ? config.primeEntries : config.ringSlots;
    if (!ideal_.Configure(config.wireRateHz)) {
        error = "replay planner: wire rate rejected by the SYT machine";
        return false;
    }
    cache_.Configure(config.cacheEntries);
    if (primeEntries_ >= cache_.Capacity()) {
        error = "replay planner: prime threshold exceeds the cache";
        return false;
    }
    plan_.assign(config.ringSlots, 0u);
    encodedData_.assign(config.ringSlots, 0u);
    dclBytes_.assign(config.ringSlots, config.emptyBytes);
    pendingIndices_.reserve(config.ringSlots);
    stats_ = ReplayStats{};
    return true;
}

void ReplayPlanner::SegmentStart(const std::vector<uint32_t>& bakedBytes) {
    // Lap 0 = the baked pattern, from a fresh ideal machine (the encoder
    // does the same for its prefill; BuildSlotPattern proved closure).
    ideal_.Reset();
    for (uint32_t i = 0; i < config_.ringSlots; ++i) {
        uint32_t syt = 0;
        const bool data = ideal_.Next(&syt);
        __atomic_store_n(&plan_[i], (data ? 0x80000000u : 0u) | (syt & 0xFFFFu),
                         __ATOMIC_RELAXED);
        dclBytes_[i] = i < bakedBytes.size() ? bakedBytes[i] : config_.emptyBytes;
        __atomic_store_n(&encodedData_[i], data ? 1u : 0u, __ATOMIC_RELAXED);
    }
    planCursor_ = config_.ringSlots; // lap 0 planned (consumed by the prefill)
    applyCursor_ = 0;
    pendingIndices_.clear();
    stats_.replaying = false;
    segmentActive_ = true;
}

void ReplayPlanner::SegmentStop() { segmentActive_ = false; }

bool ReplayPlanner::PushDeviceEntry(const ReplayEntry& entry) {
    const bool ok = cache_.Push(entry);
    if (!ok) {
        stats_.cacheDrops = cache_.Dropped();
    }
    return ok;
}

bool ReplayPlanner::NextCycle(uint32_t slot, uint32_t* outSytOffset) {
    const uint32_t p = __atomic_load_n(&plan_[slot], __ATOMIC_RELAXED);
    if (outSytOffset != nullptr) {
        *outSytOffset = p & 0xFFFFu;
    }
    return (p & 0x80000000u) != 0;
}

void ReplayPlanner::Encoded(uint32_t slot, bool carriesData) {
    __atomic_store_n(&encodedData_[slot], carriesData ? 1u : 0u, __ATOMIC_RELAXED);
}

void ReplayPlanner::PlanOne(uint32_t slot) {
    bool data = false;
    uint32_t syt = 0;
    if (!stats_.replaying && cache_.Count() >= primeEntries_) {
        stats_.replaying = true; // Linux: content starts once the cache is half full
    }
    if (stats_.replaying) {
        ReplayEntry e;
        if (cache_.Pop(e)) {
            data = e.dataBlocks != 0;
            // Blocking mode replays blocking mode: a data packet is always
            // SYT_INTERVAL blocks. A device packet with a different block
            // count is still "data" here; the observer counts the mismatch.
            if (data && e.sytOffset == kReplayNoInfo) {
                // Device gave no presentation time: keep our own machine's
                // offset for a smooth SYT, cadence from the device.
                uint32_t ideal = 0;
                (void)ideal_.Next(&ideal);
                syt = ideal;
            } else {
                syt = e.sytOffset;
                (void)ideal_.Next(nullptr); // keep the fallback machine stepping
            }
        } else {
            data = ideal_.Next(&syt);
            ++stats_.fallback;
        }
    } else {
        data = ideal_.Next(&syt);
    }
    __atomic_store_n(&plan_[slot], (data ? 0x80000000u : 0u) | (syt & 0xFFFFu),
                     __ATOMIC_RELAXED);
}

void ReplayPlanner::Service(ISlotReshaper& ring, uint64_t fillerRefills) {
    if (!segmentActive_) {
        return;
    }
    const uint32_t ringSlots = config_.ringSlots;
    const uint32_t fill = cache_.Count();
    if (fill > stats_.cacheHighWater) {
        stats_.cacheHighWater = fill;
    }

    // -- apply: every slot the filler passed since the last call --
    pendingIndices_.clear();
    while (applyCursor_ != fillerRefills) {
        const uint32_t slot = static_cast<uint32_t>(applyCursor_ % ringSlots);
        const uint32_t want = __atomic_load_n(&encodedData_[slot], __ATOMIC_RELAXED) != 0
                                  ? config_.dataBytes
                                  : config_.emptyBytes;
        if (fillerRefills - applyCursor_ > ringSlots) {
            // The filler has already refilled this slot again: the shape we
            // are about to apply reached the DCL after its transmission.
            ++stats_.late;
        }
        if (dclBytes_[slot] != want) {
            if (ring.SetSlotBytes(slot, want)) {
                dclBytes_[slot] = want;
                pendingIndices_.push_back(slot);
                ++stats_.flips;
            } else {
                ++stats_.notifyErrors;
            }
        }
        ++applyCursor_;
    }
    if (!pendingIndices_.empty()) {
        std::string error;
        if (!ring.CommitSlots(pendingIndices_.data(),
                                 static_cast<uint32_t>(pendingIndices_.size()), error)) {
            ++stats_.notifyErrors;
        }
    }

    // -- plan: keep leadSlots_ planned beyond the filler --
    if (planCursor_ < fillerRefills) {
        // The run loop stalled longer than the lead: the filler consumed
        // plan entries left over from a lap ago. Those cycles are gone;
        // consume the device entries they would have replayed so the
        // one-entry-per-cycle relation holds, and resume ahead of the
        // filler. Counted -- a real-time fault on the run loop, not a
        // stream fault.
        const uint32_t skipped = static_cast<uint32_t>(fillerRefills - planCursor_);
        ReplayEntry e;
        for (uint32_t i = 0; i < skipped && cache_.Pop(e); ++i) {
        }
        stats_.stalePlans += skipped;
        planCursor_ = fillerRefills;
    }
    while (planCursor_ - fillerRefills < leadSlots_) {
        PlanOne(static_cast<uint32_t>(planCursor_ % ringSlots));
        ++planCursor_;
    }
}

} // namespace asfwhal
