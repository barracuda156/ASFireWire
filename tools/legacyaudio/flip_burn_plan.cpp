// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 ASFireWire Project

#include "flip_burn_plan.hpp"

#include "amdtp_tx_encoder.hpp"

namespace legacyaudio {

void FlipBurnPlan::SegmentStart(ASFW::Isoch::Legacy::NuDclTxRing& /*ring*/,
                                const std::vector<uint32_t>& bakedBytes, uint32_t dataBytes,
                                uint32_t emptyBytes) {
    dataBytes_ = dataBytes;
    emptyBytes_ = emptyBytes;
    dclBytes_ = bakedBytes;
    encodedData_.assign(bakedBytes.size(), 0u);
    for (std::size_t i = 0; i < bakedBytes.size(); ++i) {
        encodedData_[i] = bakedBytes[i] == dataBytes ? 1u : 0u;
    }
    pending_.clear();
    pending_.reserve(bakedBytes.size());
    applyCursor_ = 0;
    active_ = true;
}

bool FlipBurnPlan::NextCycle(uint32_t slot, uint32_t absCycle, uint32_t* outSytOffset) {
    if (outSytOffset != nullptr) {
        *outSytOffset = 0;
    }
    const bool last = __atomic_load_n(&encodedData_[slot], __ATOMIC_RELAXED) != 0;
    // Prefill keeps the baked shape; every refill after it inverts the slot.
    return absCycle == AmdtpTxEncoder::kCycleUnknown ? last : !last;
}

void FlipBurnPlan::Encoded(uint32_t slot, uint32_t /*absCycle*/, uint32_t /*stamp*/,
                           bool carriesData, uint32_t /*sytOffset*/) {
    __atomic_store_n(&encodedData_[slot], carriesData ? 1u : 0u, __ATOMIC_RELAXED);
}

void FlipBurnPlan::Service(ASFW::Isoch::Legacy::NuDclTxRing& ring, uint32_t /*fillerCursor*/,
                           uint32_t fillerRefills) {
    if (!active_) {
        return;
    }
    const uint32_t ringSlots = static_cast<uint32_t>(dclBytes_.size());
    pending_.clear();
    while (applyCursor_ != fillerRefills) {
        const uint32_t slot = applyCursor_ % ringSlots;
        const uint32_t want =
            __atomic_load_n(&encodedData_[slot], __ATOMIC_RELAXED) != 0 ? dataBytes_ : emptyBytes_;
        if (fillerRefills - applyCursor_ > ringSlots) {
            ++stats_.late;
        }
        if (dclBytes_[slot] != want) {
            if (ring.SetSlotBytes(slot, want)) {
                dclBytes_[slot] = want;
                pending_.push_back(slot);
                ++stats_.flips;
            } else {
                ++stats_.commitErrors;
            }
        }
        ++applyCursor_;
    }
    if (!pending_.empty() &&
        !ring.CommitSlots(pending_.data(), static_cast<uint32_t>(pending_.size()),
                          stats_.lastError)) {
        ++stats_.commitErrors;
    }
}

void FlipBurnPlan::SegmentStop() { active_ = false; }

} // namespace legacyaudio
