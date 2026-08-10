// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 ASFireWire Project

#include "amdtp_tx_encoder.hpp"

#include <cmath>
#include <cstring>

namespace legacyaudio {
namespace {

namespace IEC61883 = ASFW::Protocols::Audio::IEC61883;

// CIP FDF for AM824 = the SFC code (IEC 61883-6; amdtp-am824.c passes the
// sfc through as fdf). 48 kHz = 2, 44.1 kHz = 1.
uint8_t SfcForRate(uint32_t rateHz) {
    return rateHz == 44100 ? 0x01 : 0x02;
}

// Big-endian quadlet store, byte-wise: endian-proof on both PPC and x86
// without pulling byte-order headers into the hot path.
void StoreBE32(uint8_t* dest, uint32_t value) {
    dest[0] = static_cast<uint8_t>(value >> 24);
    dest[1] = static_cast<uint8_t>(value >> 16);
    dest[2] = static_cast<uint8_t>(value >> 8);
    dest[3] = static_cast<uint8_t>(value);
}

// AM824 MBLA quadlet: [0x40 label][24-bit sample MSB-first] -- the same
// layout ASFWDriver/Audio/Wire/AM824/AM824Encoder.hpp encodes (not included
// here: its <DriverKit/IOLib.h> byte-order dependency would break this
// file's any-host buildability, which `make check` relies on).
constexpr uint8_t kAm824LabelMbla = 0x40;

void StoreAm824Sample(uint8_t* dest, int32_t pcm24) {
    StoreBE32(dest, (static_cast<uint32_t>(kAm824LabelMbla) << 24) |
                        (static_cast<uint32_t>(pcm24) & 0x00FFFFFFu));
}

// compute_syt, amdtp-stream.c:1004-1013: fold the transfer delay into the
// offset, carry whole cycles into the 4-bit cycle field.
uint16_t ComputeSyt(uint32_t sytOffset, uint32_t absCycle, uint32_t transferDelay) {
    const uint32_t total = sytOffset + transferDelay;
    return static_cast<uint16_t>((((absCycle + total / kTicksPerCycle) & 0xFu) << 12) |
                                 (total % kTicksPerCycle));
}

} // namespace

// ------------------------------------------------------------- SytSequence

bool SytSequence::Configure(uint32_t rateHz) {
    // Initial state per amdtp_stream_start (amdtp-stream.c:1746-1757):
    // CIP_SFC_48000 -> syt_offset_state 1024 (the constant per-cycle
    // carry-in for the 48k family: 24576000*8/48000 - 3072), CIP_SFC_44100
    // -> phase 67 of the 147-step fractional machine. last_syt_offset
    // starts at TICKS_PER_CYCLE (:1771), which makes cycle 0 a data packet
    // at offset 0 for the 48k family.
    if (rateHz == 48000) {
        base44100_ = false;
        initialState_ = 1024;
    } else if (rateHz == 44100) {
        base44100_ = true;
        initialState_ = 67;
    } else {
        return false;
    }
    Reset();
    return true;
}

void SytSequence::Reset() {
    last_ = kTicksPerCycle;
    state_ = initialState_;
}

bool SytSequence::Next(uint32_t* outSytOffset) {
    // calculate_syt_offset, amdtp-stream.c:410-446, verbatim logic.
    uint32_t sytOffset;
    if (last_ < kTicksPerCycle) {
        if (!base44100_) {
            sytOffset = last_ + state_;
        } else {
            uint32_t phase = state_;
            const uint32_t index = phase % 13;
            sytOffset = last_;
            sytOffset += 1386 + (((index != 0 && (index & 3) == 0) || phase == 146) ? 1 : 0);
            if (++phase >= 147) {
                phase = 0;
            }
            state_ = phase;
        }
    } else {
        sytOffset = last_ - kTicksPerCycle;
    }
    last_ = sytOffset;

    if (sytOffset >= kTicksPerCycle) {
        return false; // empty cycle (blocking mode: no data this cycle)
    }
    if (outSytOffset != nullptr) {
        *outSytOffset = sytOffset;
    }
    return true;
}

bool SytSequence::AtInitialState() const {
    return last_ == kTicksPerCycle && state_ == initialState_;
}

// ---------------------------------------------------------- AmdtpTxEncoder

bool AmdtpTxEncoder::Configure(const EncoderConfig& config, std::string& error) {
    if (config.rateHz != 48000 && config.rateHz != 44100) {
        error = "unsupported rate (48000 and 44100 only in M2.5)";
        return false;
    }
    if (config.pcmChannels == 0 || config.pcmChannels > 32) {
        error = "implausible PCM channel count";
        return false;
    }
    if (config.toneAmplitude < 0.0 || config.toneAmplitude > 1.0) {
        error = "tone amplitude must be within 0..1";
        return false;
    }
    config_ = config;

    // One MPX-MIDI quadlet per data block covers 8 MIDI ports
    // (amdtp-am824.c: midi_channels = DIV_ROUND_UP(midi_ports, 8)).
    const uint32_t midiQuadlets = (config.midiPorts + 7u) / 8u;
    dbs_ = config.pcmChannels + midiQuadlets;
    if (dbs_ == 0 || dbs_ > 0xFF) {
        error = "DBS out of range";
        return false;
    }

    // Blocking-mode transfer delay, amdtp-stream.c:29,288-292:
    // TRANSFER_DELAY_TICKS(0x2e00) - TICKS_PER_CYCLE + one SYT_INTERVAL of
    // ticks. 12800 ticks at 48k, 13162 at 44.1k.
    transferDelayTicks_ = 0x2e00u - kTicksPerCycle +
                          (kTicksPerSecond / config.rateHz) * SytInterval() +
                          ((kTicksPerSecond % config.rateHz) * SytInterval()) / config.rateHz;

    IEC61883::CipHeaderConfig cipConfig{};
    cipConfig.sid = static_cast<uint8_t>(config.sid & 0x3F);
    cipConfig.dbs = static_cast<uint8_t>(dbs_);
    cipConfig.fn = 0;
    cipConfig.qpc = 0;
    cipConfig.sph = false;
    cipConfig.fmt = 0x10; // AM824
    cipConfig.fdf = SfcForRate(config.rateHz);
    cipConfig.noDataFdf = 0xFF;
    cip_.Configure(cipConfig);

    if (!syt_.Configure(config.rateHz)) {
        error = "SYT sequence rejected the rate";
        return false;
    }
    tonePhaseStep_ = 2.0 * 3.14159265358979323846 *
                     static_cast<double>(config.toneHz) / static_cast<double>(config.rateHz);
    ResetStream();
    return true;
}

bool AmdtpTxEncoder::BuildSlotPattern(uint32_t ringSlots,
                                      std::vector<uint32_t>& outSlotBytes,
                                      std::string& error) const {
    if (ringSlots == 0) {
        error = "ringSlots is zero";
        return false;
    }
    SytSequence probe = syt_;
    probe.Reset();
    outSlotBytes.assign(ringSlots, 0);
    for (uint32_t i = 0; i < ringSlots; ++i) {
        outSlotBytes[i] = probe.Next(nullptr) ? DataPacketBytes() : EmptyPacketBytes();
    }
    if (!probe.AtInitialState()) {
        error = "ring length is not a whole number of cadence periods -- a baked "
                "ring of this size would drift (48 kHz needs a multiple of 4, "
                "44.1 kHz a multiple of 640)";
        return false;
    }
    return true;
}

void AmdtpTxEncoder::ResetStream() {
    syt_.Reset();
    dbc_.Reset(0);
    tonePhase_ = 0.0;
}

void AmdtpTxEncoder::WriteTone(uint8_t* dest) {
    // SYT_INTERVAL frames x pcm channels of MBLA quadlets, identical tone on
    // every channel, then the MPX-MIDI no-data quadlet(s) (label 0x80) when
    // the stream carries MIDI positions.
    const uint32_t midiQuadlets = dbs_ - config_.pcmChannels;
    for (uint32_t frame = 0; frame < SytInterval(); ++frame) {
        const double sample = config_.toneAmplitude * std::sin(tonePhase_);
        tonePhase_ += tonePhaseStep_;
        if (tonePhase_ > 2.0 * 3.14159265358979323846) {
            tonePhase_ -= 2.0 * 3.14159265358979323846;
        }
        const int32_t pcm24 = static_cast<int32_t>(sample * 8388607.0);
        for (uint32_t ch = 0; ch < config_.pcmChannels; ++ch) {
            StoreAm824Sample(dest, pcm24);
            dest += 4;
        }
        for (uint32_t m = 0; m < midiQuadlets; ++m) {
            StoreBE32(dest, 0x80000000u); // MPX-MIDI, no data this block
            dest += 4;
        }
    }
}

uint32_t AmdtpTxEncoder::EncodeNextCycle(uint8_t* payload, uint32_t absCycle) {
    uint32_t sytOffset = 0;
    const bool carriesData = syt_.Next(&sytOffset);

    if (!carriesData) {
        const IEC61883::CipHeaderWords words =
            cip_.BuildNoData(dbc_.ValueForNextPacket());
        StoreBE32(payload + 0, words.q0);
        StoreBE32(payload + 4, words.q1);
        return EmptyPacketBytes();
    }

    const uint16_t syt = (absCycle == kCycleUnknown)
                             ? static_cast<uint16_t>(kSytNoInfo)
                             : ComputeSyt(sytOffset, absCycle, transferDelayTicks_);
    const IEC61883::CipHeaderWords words =
        cip_.BuildData(dbc_.ValueForNextPacket(), syt);
    StoreBE32(payload + 0, words.q0);
    StoreBE32(payload + 4, words.q1);
    WriteTone(payload + kCipHeaderBytes);
    dbc_.AdvanceDataBlocks(static_cast<uint8_t>(SytInterval()));
    return DataPacketBytes();
}

} // namespace legacyaudio
