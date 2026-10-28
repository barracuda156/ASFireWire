// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 ASFireWire Project

#include "shm_source.hpp"

#include <cstring>

namespace asfwhal {

ShmOutputSource::ShmOutputSource() {}

void ShmOutputSource::Configure(int32_t* ring, uint32_t ringFrames, uint32_t channels,
                                volatile asfw_hal_control* control) {
    ring_ = ring;
    ringFrames_ = ringFrames;
    mask_ = ringFrames - 1u;
    channels_ = channels;
    control_ = control;
}

uint32_t ShmOutputSource::Pull(int32_t* dest, uint32_t frames) {
    if (ring_ == nullptr || frames == 0) {
        return 0;
    }
    // Underrun accounting: a client with IO running must have written
    // every frame we pull (it writes out_safety frames ahead). The client's
    // write cursor is published racily as a low word; int32 arithmetic on
    // the low words is wrap-safe for the ring-sized distances involved.
    if (control_ != nullptr && control_->io_active != 0) {
        const uint32_t clientLo = control_->client_write_lo;
        const uint32_t needLo = static_cast<uint32_t>(cursor_ + frames);
        if (static_cast<int32_t>(clientLo - needLo) < 0) {
            underrunFrames_ = underrunFrames_ + frames;
        }
    }
    uint32_t done = 0;
    while (done < frames) {
        const uint32_t pos = static_cast<uint32_t>(cursor_ + done) & mask_;
        uint32_t run = frames - done;
        if (run > ringFrames_ - pos) {
            run = ringFrames_ - pos;
        }
        int32_t* src = ring_ + static_cast<std::size_t>(pos) * channels_;
        const std::size_t bytes = static_cast<std::size_t>(run) * channels_ * sizeof(int32_t);
        std::memcpy(dest + static_cast<std::size_t>(done) * channels_, src, bytes);
        std::memset(src, 0, bytes);
        done += run;
    }
    cursor_ += frames;
    return frames;
}

ShmInputWriter::ShmInputWriter() {}

void ShmInputWriter::Configure(int32_t* ring, uint32_t ringFrames, uint32_t channels) {
    ring_ = ring;
    ringFrames_ = ringFrames;
    mask_ = ringFrames - 1u;
    channels_ = channels;
}

void ShmInputWriter::Write(const int32_t* src, uint32_t frames, int64_t at) {
    if (ring_ == nullptr || frames == 0) {
        return;
    }
    uint32_t done = 0;
    while (done < frames) {
        const uint32_t pos = static_cast<uint32_t>(at + done) & mask_;
        uint32_t run = frames - done;
        if (run > ringFrames_ - pos) {
            run = ringFrames_ - pos;
        }
        std::memcpy(ring_ + static_cast<std::size_t>(pos) * channels_,
                    src + static_cast<std::size_t>(done) * channels_,
                    static_cast<std::size_t>(run) * channels_ * sizeof(int32_t));
        done += run;
    }
}

} // namespace asfwhal
