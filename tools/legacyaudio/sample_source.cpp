// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 ASFireWire Project

#include "sample_source.hpp"

#include <cmath>

namespace legacyaudio {
namespace {

const double kTwoPi = 6.283185307179586476925286766559;

/// Full-scale positive value of a 24-bit signed sample.
const double kFullScale24 = 8388607.0;

} // namespace

ISampleSource::~ISampleSource() {}

ToneSource::ToneSource() : channels_(0), phase_(0.0), phaseStep_(0.0), amplitude_(0.0) {}

bool ToneSource::Configure(uint32_t channels, uint32_t rateHz, uint32_t toneHz, double amplitude,
                           std::string& error) {
    if (channels == 0 || channels > 32) {
        error = "implausible channel count for the tone source";
        return false;
    }
    if (rateHz == 0) {
        error = "tone source needs a nonzero sample rate";
        return false;
    }
    if (amplitude < 0.0 || amplitude > 1.0) {
        error = "tone amplitude must be within 0..1";
        return false;
    }
    channels_ = channels;
    amplitude_ = amplitude;
    phaseStep_ = kTwoPi * static_cast<double>(toneHz) / static_cast<double>(rateHz);
    Reset();
    return true;
}

void ToneSource::Reset() { phase_ = 0.0; }

uint32_t ToneSource::Pull(int32_t* dest, uint32_t frames) {
    for (uint32_t frame = 0; frame < frames; ++frame) {
        const int32_t sample =
            static_cast<int32_t>(amplitude_ * std::sin(phase_) * kFullScale24);
        phase_ += phaseStep_;
        if (phase_ > kTwoPi) {
            phase_ -= kTwoPi;
        }
        for (uint32_t ch = 0; ch < channels_; ++ch) {
            *dest++ = sample;
        }
    }
    return frames;
}

} // namespace legacyaudio
