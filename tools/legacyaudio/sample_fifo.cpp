// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 ASFireWire Project

#include "sample_fifo.hpp"

#include <cstring>

namespace legacyaudio {
namespace {

uint32_t RoundUpPowerOfTwo(uint32_t value) {
    uint32_t result = 1;
    while (result < value) {
        result <<= 1;
    }
    return result;
}

} // namespace

SampleFifo::SampleFifo()
    : channels_(0), capacity_(0), mask_(0), write_(0), read_(0), endOfStream_(0), pushed_(0),
      popped_(0) {}

bool SampleFifo::Configure(uint32_t channels, uint32_t capacityFrames, std::string& error) {
    if (channels == 0 || channels > 32) {
        error = "implausible channel count for the sample FIFO";
        return false;
    }
    if (capacityFrames == 0) {
        error = "sample FIFO capacity is zero";
        return false;
    }
    // Power of two so `index & mask` stays continuous when the free-running
    // uint32 indices wrap; the ceiling keeps buffer_ well under any 32-bit
    // size_t limit (2^24 frames x 32 channels x 4 bytes = 2 GiB).
    if (capacityFrames > (1u << 24)) {
        error = "sample FIFO capacity is implausibly large";
        return false;
    }
    capacity_ = RoundUpPowerOfTwo(capacityFrames);
    mask_ = capacity_ - 1;
    channels_ = channels;
    buffer_.assign(static_cast<std::size_t>(capacity_) * channels_, 0);
    Reset();
    return true;
}

uint32_t SampleFifo::WriteSpaceFrames() const {
    const uint32_t w = write_.load(std::memory_order_relaxed);
    const uint32_t r = read_.load(std::memory_order_acquire);
    return capacity_ - (w - r);
}

uint32_t SampleFifo::Push(const int32_t* src, uint32_t frames) {
    const uint32_t w = write_.load(std::memory_order_relaxed);
    const uint32_t r = read_.load(std::memory_order_acquire);
    const uint32_t space = capacity_ - (w - r);
    if (frames > space) {
        frames = space;
    }
    if (frames == 0) {
        return 0;
    }

    const uint32_t pos = w & mask_;
    const uint32_t firstFrames = (frames < capacity_ - pos) ? frames : capacity_ - pos;
    std::memcpy(&buffer_[static_cast<std::size_t>(pos) * channels_], src,
                static_cast<std::size_t>(firstFrames) * channels_ * sizeof(int32_t));
    if (frames > firstFrames) {
        std::memcpy(&buffer_[0], src + static_cast<std::size_t>(firstFrames) * channels_,
                    static_cast<std::size_t>(frames - firstFrames) * channels_ * sizeof(int32_t));
    }

    write_.store(w + frames, std::memory_order_release);
    pushed_.store(pushed_.load(std::memory_order_relaxed) + frames, std::memory_order_relaxed);
    return frames;
}

void SampleFifo::MarkEndOfStream() { endOfStream_.store(1, std::memory_order_release); }

uint32_t SampleFifo::ReadableFrames() const {
    const uint32_t w = write_.load(std::memory_order_acquire);
    const uint32_t r = read_.load(std::memory_order_relaxed);
    return w - r;
}

uint32_t SampleFifo::Pop(int32_t* dest, uint32_t frames) {
    const uint32_t r = read_.load(std::memory_order_relaxed);
    const uint32_t w = write_.load(std::memory_order_acquire);
    const uint32_t available = w - r;
    if (frames > available) {
        frames = available;
    }
    if (frames == 0) {
        return 0;
    }

    const uint32_t pos = r & mask_;
    const uint32_t firstFrames = (frames < capacity_ - pos) ? frames : capacity_ - pos;
    std::memcpy(dest, &buffer_[static_cast<std::size_t>(pos) * channels_],
                static_cast<std::size_t>(firstFrames) * channels_ * sizeof(int32_t));
    if (frames > firstFrames) {
        std::memcpy(dest + static_cast<std::size_t>(firstFrames) * channels_, &buffer_[0],
                    static_cast<std::size_t>(frames - firstFrames) * channels_ * sizeof(int32_t));
    }

    read_.store(r + frames, std::memory_order_release);
    popped_.store(popped_.load(std::memory_order_relaxed) + frames, std::memory_order_relaxed);
    return frames;
}

bool SampleFifo::EndOfStream() const { return endOfStream_.load(std::memory_order_acquire) != 0; }

bool SampleFifo::Drained() const {
    // Flag first, then the indices -- see the header's note on the ordering.
    if (!EndOfStream()) {
        return false;
    }
    return ReadableFrames() == 0;
}

uint32_t SampleFifo::PushedFrames() const { return pushed_.load(std::memory_order_relaxed); }

uint32_t SampleFifo::PoppedFrames() const { return popped_.load(std::memory_order_relaxed); }

void SampleFifo::Reset() {
    write_.store(0, std::memory_order_relaxed);
    read_.store(0, std::memory_order_relaxed);
    endOfStream_.store(0, std::memory_order_relaxed);
    pushed_.store(0, std::memory_order_relaxed);
    popped_.store(0, std::memory_order_relaxed);
}

// ---------------------------------------------------------------- FifoSource

FifoSource::FifoSource(SampleFifo& fifo)
    : fifo_(fifo), underrunFrames_(0), underrunEvents_(0), tailFrames_(0), wasShort_(false) {}

uint32_t FifoSource::Pull(int32_t* dest, uint32_t frames) {
    const uint32_t got = fifo_.Pop(dest, frames);
    const uint32_t missing = frames - got;
    if (missing != 0) {
        // EOS is read AFTER the pop: if the producer finished between the two,
        // the shortfall really is the tail, and misclassifying the other way
        // would report a fault at the end of every normal playback.
        if (fifo_.EndOfStream()) {
            tailFrames_.store(tailFrames_.load(std::memory_order_relaxed) + missing,
                              std::memory_order_relaxed);
        } else {
            underrunFrames_.store(underrunFrames_.load(std::memory_order_relaxed) + missing,
                                  std::memory_order_relaxed);
            if (!wasShort_) {
                underrunEvents_.store(underrunEvents_.load(std::memory_order_relaxed) + 1,
                                      std::memory_order_relaxed);
            }
        }
    }
    wasShort_ = (missing != 0);
    return got;
}

uint32_t FifoSource::UnderrunFrames() const {
    return underrunFrames_.load(std::memory_order_relaxed);
}

uint32_t FifoSource::UnderrunEvents() const {
    return underrunEvents_.load(std::memory_order_relaxed);
}

uint32_t FifoSource::TailFrames() const { return tailFrames_.load(std::memory_order_relaxed); }

} // namespace legacyaudio
