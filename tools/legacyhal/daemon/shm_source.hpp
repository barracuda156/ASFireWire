// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 ASFireWire Project
//
// shm_source.hpp -- the daemon's end of the shared-memory rings (BUILD_PLAN.md
// "M2.8 plan", decision 7). ShmOutputSource is the third ISampleSource the
// M2.6 seam was designed for (sample_source.hpp:9-10): the encoder pulls
// frames from the HAL's output ring exactly as it pulls from the file FIFO.
// ShmInputWriter is the capture side (decision 13). Platform-free: both work
// on any int32 buffer, the daemon points them into the mapped segment.
//
// Output ring discipline: every frame pulled is zeroed after the read, so a
// client that stops writing (StopIO, death) leaves silence behind and a
// stale region can never replay a ring lap later. The pull cursor is the
// HAL's sample-time domain (the "pull clock"); it starts at 0 when the
// source is first bound and runs monotonically across segments.

#pragma once

#include "../../legacyaudio/sample_source.hpp"
#include "../shared/asfw_hal_shm.h"

#include <cstdint>

namespace asfwhal {

class ShmOutputSource : public legacyaudio::ISampleSource {
  public:
    ShmOutputSource();

    /// @param ring       interleaved int32 frames, ringFrames * channels
    /// @param control    the control page (io_active / client write cursor
    ///                   are read for underrun accounting); may be null
    void Configure(int32_t* ring, uint32_t ringFrames, uint32_t channels,
                   volatile asfw_hal_control* control);

    [[nodiscard]] uint32_t Channels() const override { return channels_; }
    uint32_t Pull(int32_t* dest, uint32_t frames) override;

    /// The pull cursor (frames pulled since first bind). RT thread only;
    /// the run loop learns it through the TX clock samples.
    [[nodiscard]] int64_t Cursor() const { return cursor_; }

    /// Frames pulled while a client had IO running but had not written
    /// them yet (racy counter).
    [[nodiscard]] uint32_t UnderrunFrames() const { return underrunFrames_; }

  private:
    int32_t* ring_{nullptr};
    uint32_t ringFrames_{0};
    uint32_t mask_{0};
    uint32_t channels_{0};
    volatile asfw_hal_control* control_{nullptr};
    int64_t cursor_{0};
    volatile uint32_t underrunFrames_{0};
};

class ShmInputWriter {
  public:
    ShmInputWriter();

    void Configure(int32_t* ring, uint32_t ringFrames, uint32_t channels);

    [[nodiscard]] uint32_t Channels() const { return channels_; }
    [[nodiscard]] bool Enabled() const { return ring_ != nullptr && channels_ != 0; }

    /// Writes `frames` interleaved frames at sample time `at` (wrap-aware).
    void Write(const int32_t* src, uint32_t frames, int64_t at);

  private:
    int32_t* ring_{nullptr};
    uint32_t ringFrames_{0};
    uint32_t mask_{0};
    uint32_t channels_{0};
};

} // namespace asfwhal
