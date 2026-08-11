// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 ASFireWire Project
//
// sample_source.hpp -- the pull seam between whatever produces audio and the
// AMDTP encoder's hot path (BUILD_PLAN.md "M2.6 plan", decisions 2-3).
//
// M2.6 has two implementations: ToneSource (the M2.5 test tone, moved out of
// the encoder unchanged) and FifoSource (sample_fifo.hpp, fed by a decoding
// producer thread). M2.8 adds a third -- the CoreAudio daemon's client ring --
// and changes nothing else, which is the whole point of putting the seam here.

#ifndef ASFW_LEGACYAUDIO_SAMPLE_SOURCE_HPP
#define ASFW_LEGACYAUDIO_SAMPLE_SOURCE_HPP

#include <cstdint>
#include <string>

namespace legacyaudio {

/// Sample convention on this seam: 24-bit signed, RIGHT-justified in int32
/// (-8388608..8388607), interleaved by frame. That is exactly what AM824 MBLA
/// carries; Linux narrows the same way one step earlier
/// ((*src >> 8) | 0x40000000, amdtp-am824.c:167-172).
class ISampleSource {
  public:
    virtual ~ISampleSource();

    /// Frames handed over per Pull() call are interleaved at this width; the
    /// encoder checks it against the device's PCM channel count once.
    [[nodiscard]] virtual uint32_t Channels() const = 0;

    /// Fill up to `frames` frames at `dest` (frames * Channels() int32s) and
    /// return how many were actually provided. Returning fewer is legal and
    /// means underrun: the encoder fills the remainder with AM824 silence
    /// rather than stalling or shortening the packet, matching Linux's
    /// no-substream behavior (write_pcm_silence, amdtp-am824.c:209-220,362).
    ///
    /// Runs on the RT filler thread: no allocation, no locks, no I/O.
    virtual uint32_t Pull(int32_t* dest, uint32_t frames) = 0;
};

/// The M2.5 bring-up tone: one sine, identical on every channel. Content is
/// unchanged from the encoder-internal generator it replaces, so the flagless
/// tone path stays the proven M2.5 path.
class ToneSource : public ISampleSource {
  public:
    ToneSource();

    /// amplitude is a linear full-scale fraction (0.1 = -20 dBFS).
    [[nodiscard]] bool Configure(uint32_t channels, uint32_t rateHz, uint32_t toneHz,
                                 double amplitude, std::string& error);
    void Reset();

    [[nodiscard]] uint32_t Channels() const override { return channels_; }
    uint32_t Pull(int32_t* dest, uint32_t frames) override;

  private:
    uint32_t channels_;
    double phase_;
    double phaseStep_;
    double amplitude_;
};

} // namespace legacyaudio

#endif // ASFW_LEGACYAUDIO_SAMPLE_SOURCE_HPP
