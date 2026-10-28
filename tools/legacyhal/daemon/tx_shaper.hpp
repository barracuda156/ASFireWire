// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 ASFireWire Project
//
// tx_shaper.hpp -- the daemon's ITxPlan: the replay planner wired to the
// live NuDclTxRing, plus the TX clock feed (one (frame, presentation ticks)
// sample per data packet, decision 6's DLL-b input, derived from the slot's
// own stamp: cycle it just transmitted in + ring lap = cycle the new payload
// transmits in; + replayed SYT offset + transfer delay = presentation).

#pragma once

#include "replay_planner.hpp"
#include "shm_source.hpp"
#include "spsc_ring.hpp"

#include "../../legacyaudio/audio_session.hpp"

#include <cstdint>

namespace asfwhal {

struct TxClockSample {
    int64_t frame{0};          ///< first frame carried by the packet (pull-clock domain)
    uint32_t presentTicks32{0}; ///< presentation time, ticks mod 128 s
};

class TxShaper : public legacyaudio::session::ITxPlan {
  public:
    TxShaper();

    /// Session-scoped. `source` supplies the pull cursor (RT thread, same
    /// thread as Encoded()); `transferDelayTicks` from the encoder.
    void Configure(ReplayPlanner* planner, const ShmOutputSource* source,
                   uint32_t transferDelayTicks, uint32_t framesPerPacket);

    // ITxPlan
    void SegmentStart(ASFW::Isoch::Legacy::NuDclTxRing& ring,
                      const std::vector<uint32_t>& bakedBytes, uint32_t dataBytes,
                      uint32_t emptyBytes) override;
    bool NextCycle(uint32_t slot, uint32_t absCycle, uint32_t* outSytOffset) override;
    void Encoded(uint32_t slot, uint32_t absCycle, uint32_t stamp, bool carriesData,
                 uint32_t sytOffset) override;
    void Service(ASFW::Isoch::Legacy::NuDclTxRing& ring, uint32_t fillerCursor,
                 uint32_t fillerRefills) override;
    void SegmentStop() override;

    /// Run-loop consumer of the TX clock samples.
    SpscRing<TxClockSample>& ClockSamples() { return clock_; }

  private:
    ReplayPlanner* planner_{nullptr};
    const ShmOutputSource* source_{nullptr};
    uint32_t transferDelayTicks_{0};
    uint32_t framesPerPacket_{8};
    uint32_t ringSlots_{0};
    int64_t lastCursor_{-1};
    SpscRing<TxClockSample> clock_;
};

} // namespace asfwhal
