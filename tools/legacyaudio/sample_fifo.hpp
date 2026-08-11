// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 ASFireWire Project
//
// sample_fifo.hpp -- the RT-safe producer seam (BUILD_PLAN.md "M2.6 plan",
// decisions 4 and 7). A single-producer / single-consumer lock-free ring of
// interleaved 24-bit-in-int32 frames: the decoding thread (file_producer, and
// in M2.8 the CoreAudio daemon) pushes; the RT filler pulls through
// FifoSource, which is an ISampleSource like any other.
//
// Two constraints shape the implementation, both from the 32-bit PPC target:
//
//  * indices are uint32_t and free-running, so the ring capacity is rounded up
//    to a power of two and positions come from `index & mask` -- `index %
//    capacity` would jump discontinuously when the index wraps past 2^32
//    unless the capacity happened to divide it;
//  * no 64-bit atomics anywhere. std::atomic<uint64_t> is not lock-free on
//    32-bit PPC, so libstdc++ would take a mutex -- on the RT filler thread.
//    uint32_t frame counters are lock-free everywhere and still cover ~24 h
//    of 48 kHz audio.

#ifndef ASFW_LEGACYAUDIO_SAMPLE_FIFO_HPP
#define ASFW_LEGACYAUDIO_SAMPLE_FIFO_HPP

#include "sample_source.hpp"

#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

namespace legacyaudio {

class SampleFifo {
  public:
    SampleFifo();

    /// Allocates the ring. `capacityFrames` is rounded UP to a power of two;
    /// CapacityFrames() reports what was actually allocated. Call once, before
    /// either thread touches the FIFO.
    [[nodiscard]] bool Configure(uint32_t channels, uint32_t capacityFrames, std::string& error);

    [[nodiscard]] uint32_t Channels() const { return channels_; }
    [[nodiscard]] uint32_t CapacityFrames() const { return capacity_; }

    /// Producer side. Push() writes as much as fits and returns how many
    /// frames it took (0 when full); src holds frames * Channels() int32s.
    [[nodiscard]] uint32_t WriteSpaceFrames() const;
    uint32_t Push(const int32_t* src, uint32_t frames);
    /// Producer: no further frames will ever be pushed. Reclassifies the
    /// consumer's shortfall from underrun to end-of-stream tail.
    void MarkEndOfStream();

    /// Consumer side (RT filler). Pop() takes as much as is available and
    /// returns how many frames it got; never blocks.
    [[nodiscard]] uint32_t ReadableFrames() const;
    uint32_t Pop(int32_t* dest, uint32_t frames);

    [[nodiscard]] bool EndOfStream() const;
    /// End-of-stream reached AND everything pushed has been consumed. Reads
    /// the flag before the write index deliberately: the producer sets the
    /// flag after its last release-store, so an acquire-load of the flag that
    /// sees true guarantees the final write index is visible too.
    [[nodiscard]] bool Drained() const;

    [[nodiscard]] uint32_t PushedFrames() const;
    [[nodiscard]] uint32_t PoppedFrames() const;

    /// Not thread-safe: only while both sides are stopped.
    void Reset();

  private:
    std::vector<int32_t> buffer_;
    uint32_t channels_;
    uint32_t capacity_;
    uint32_t mask_;

    std::atomic<uint32_t> write_;
    std::atomic<uint32_t> read_;
    std::atomic<uint32_t> endOfStream_;
    std::atomic<uint32_t> pushed_;
    std::atomic<uint32_t> popped_;
};

/// Consumer-side adapter: an ISampleSource over a SampleFifo that accounts for
/// what it could not deliver. A shortfall before end-of-stream is an underrun
/// (the encoder emits AM824 silence for it and the run is not clean); a
/// shortfall after end-of-stream is just the tail of the last file and is
/// counted separately so a normal end of playback does not read as a fault.
class FifoSource : public ISampleSource {
  public:
    explicit FifoSource(SampleFifo& fifo);

    [[nodiscard]] uint32_t Channels() const override { return fifo_.Channels(); }
    uint32_t Pull(int32_t* dest, uint32_t frames) override;

    [[nodiscard]] uint32_t UnderrunFrames() const;
    /// Contiguous runs of underrunning Pull()s, so one long stall reads as one
    /// event rather than thousands.
    [[nodiscard]] uint32_t UnderrunEvents() const;
    [[nodiscard]] uint32_t TailFrames() const;

  private:
    SampleFifo& fifo_;
    std::atomic<uint32_t> underrunFrames_;
    std::atomic<uint32_t> underrunEvents_;
    std::atomic<uint32_t> tailFrames_;
    bool wasShort_;
};

} // namespace legacyaudio

#endif // ASFW_LEGACYAUDIO_SAMPLE_FIFO_HPP
