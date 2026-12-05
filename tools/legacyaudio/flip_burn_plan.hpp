// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 ASFireWire Project
//
// flip_burn_plan.hpp -- `legacyaudio --flip-burn`: a kernel/ring burn-down
// of NuDclTxRing's runtime reshape (BUILD_PLAN.md "M2.8-R"). Every slot
// changes shape on every lap, so every branch in the ring is re-pointed once
// per lap by kFWNuDCLModifyJumpNotification. The stream is nonsense as audio
// and runs with the device disabled (--no-enable is implied).

#pragma once

#include "audio_session.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace legacyaudio {

class FlipBurnPlan : public session::ITxPlan {
  public:
    struct Stats {
        uint32_t flips{0};
        uint32_t commitErrors{0};
        uint32_t late{0}; ///< flips applied more than a lap after the refill
        std::string lastError;
    };

    void SegmentStart(ASFW::Isoch::Legacy::NuDclTxRing& ring,
                      const std::vector<uint32_t>& bakedBytes, uint32_t dataBytes,
                      uint32_t emptyBytes) override;
    bool NextCycle(uint32_t slot, uint32_t absCycle, uint32_t* outSytOffset) override;
    void Encoded(uint32_t slot, uint32_t absCycle, uint32_t stamp, bool carriesData,
                 uint32_t sytOffset) override;
    void Service(ASFW::Isoch::Legacy::NuDclTxRing& ring, uint32_t fillerCursor,
                 uint32_t fillerRefills) override;
    void SegmentStop() override;

    [[nodiscard]] const Stats& GetStats() const { return stats_; }

  private:
    std::vector<uint32_t> encodedData_; ///< RT writer, run-loop reader (relaxed atomics)
    std::vector<uint32_t> dclBytes_;    ///< run-loop only
    std::vector<uint32_t> pending_;
    uint32_t dataBytes_{0};
    uint32_t emptyBytes_{0};
    uint32_t applyCursor_{0};
    bool active_{false};
    Stats stats_;
};

} // namespace legacyaudio
