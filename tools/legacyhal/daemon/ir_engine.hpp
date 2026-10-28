// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 ASFireWire Project
//
// ir_engine.hpp -- the daemon's consumer of the device's TX stream
// (IIrSink, RT thread). On top of the B1 observer (counters, parse) it:
//   * feeds the replay cache (decision 3): one (syt_offset, data_blocks)
//     entry per received packet, syt rebased like Linux's compute_syt_offset
//     with the arrival cycle from the slot stamp and our transfer delay;
//   * decodes AM824 payloads into the HAL input ring (decision 13), undoing
//     the DICE dual-wire pairing above 96 kHz (the device TX dual-wires too,
//     dice-stream.c:155-195), labelled in the pull-clock sample-time domain
//     (shm_source.hpp): input frame = E + inLead, resynced whenever it
//     drifts from the pull cursor by more than a tolerance.
// Platform-free.

#pragma once

#include "replay_planner.hpp"
#include "shm_source.hpp"

#include "../../legacyaudio/ir_observer.hpp"
#include "../../legacyaudio/ir_sink.hpp"

#include <cstdint>

namespace asfwhal {

class IrEngine : public legacyaudio::IIrSink {
  public:
    IrEngine();

    struct Config {
        ReplayPlanner* planner{nullptr};
        uint32_t transferDelayTicks{0};
        bool dualWire{false};
        uint32_t txAudio{0}; ///< device TX PCM channels (layout register)
        uint32_t txMidi{0};
        ShmInputWriter* input{nullptr};         ///< null = no capture
        const ShmOutputSource* pullClock{nullptr}; ///< the sample-time domain
        uint32_t inLead{0};                      ///< frames: input label = E + inLead
        uint32_t resyncTolerance{64};            ///< frames
    };
    void Configure(const Config& config);

    // IIrSink
    void Configure(uint32_t expectedChannel, uint32_t expectedDbs) override;
    void BeginSegment() override;
    void TickBegin() override { observer_.TickBegin(); }
    void TickEnd() override { observer_.TickEnd(); }
    void ConsumeSlot(const uint8_t* slotData, uint32_t capacityBytes, uint32_t stamp) override;
    [[nodiscard]] const legacyaudio::IrObserver& Stats() const override { return observer_; }

    [[nodiscard]] uint32_t CaptureResyncs() const { return resyncs_; }
    [[nodiscard]] uint32_t CaptureFrames() const { return captureFrames_; }

  private:
    void DecodeAndWrite(const uint8_t* body, uint32_t blocks, uint32_t dbs);

    legacyaudio::IrObserver observer_;
    Config cfg_;
    bool inputSynced_{false};
    int64_t inputCursor_{0};
    volatile uint32_t resyncs_{0};
    volatile uint32_t captureFrames_{0};
    int32_t decodeBuffer_[64 * 32]; ///< up to 32 frames x 32 channels per packet
};

} // namespace asfwhal
