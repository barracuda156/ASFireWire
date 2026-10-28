// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 ASFireWire Project

#include "amdtp_tx_encoder.hpp"

#include <cstring>

namespace legacyaudio {
namespace {

namespace IEC61883 = ASFW::Protocols::Audio::IEC61883;

// CIP FDF for AM824 = the SFC code (IEC 61883-6; amdtp-am824.c:94 passes the
// sfc through as fdf). Full table per amdtp-stream.c:149-156. Under dual-wire
// this is called with the halved *wire* rate, matching Linux (dice-stream.c
// halves the rate before amdtp_am824_set_parameters).
uint8_t SfcForRate(uint32_t rateHz) {
    switch (rateHz) {
    case 32000: return 0x00;
    case 44100: return 0x01;
    case 48000: return 0x02;
    case 88200: return 0x03;
    case 96000: return 0x04;
    case 176400: return 0x05;
    case 192000: return 0x06;
    default: return 0xFF; // unreachable: Configure gates the rate first
    }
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

bool SytSequence::Configure(uint32_t wireRateHz) {
    // Initial state per amdtp_stream_start (amdtp-stream.c:1746-1757):
    // the 48k family -> syt_offset_state 1024 (the constant per-cycle
    // carry-in: ticks_per_packet - ticks_per_cycle = 24576000*8/48000 - 3072,
    // and identically 24576000*16/96000 - 3072), the 44.1k family -> phase 67
    // of the 147-step fractional machine (whose increments encode
    // 24576000*8/44100 - 3072 == 24576000*16/88200 - 3072). last_syt_offset
    // starts at TICKS_PER_CYCLE (:1771), which makes cycle 0 a data packet
    // at offset 0 for the 48k family. Linux keys the same machine off
    // cip_sfc_is_base_44100 alone (calculate_syt_offset :416), so 88.2k and
    // 96k reuse the proven constants verbatim.
    if (wireRateHz == 48000 || wireRateHz == 96000) {
        base44100_ = false;
        initialState_ = 1024;
    } else if (wireRateHz == 44100 || wireRateHz == 88200) {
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

AmdtpTxEncoder::AmdtpTxEncoder() {}

bool AmdtpTxEncoder::Configure(const EncoderConfig& config, std::string& error) {
    switch (config.rateHz) {
    case 44100:
    case 48000:
    case 88200:
    case 96000:
    case 176400:
    case 192000:
        break;
    default:
        error = "unsupported rate (44100/48000/88200/96000/176400/192000)";
        return false;
    }
    if (config.pcmChannels == 0 || config.pcmChannels > kMaxPcmChannels) {
        error = "implausible PCM channel count";
        return false;
    }
    config_ = config;

    // DICE dual-wire (dice-stream.c:163-195, on for all non-M-Audio/Avid
    // DICE incl. Weiss): above 96 kHz the AMDTP stream runs at half the PCM
    // rate with two PCM frames per data block. SYT_INTERVAL follows the
    // *wire* SFC (amdtp-stream.c:138-146) -- 16 for both 2x and dual-wired
    // 4x; 32 never appears on a DICE wire.
    dualWire_ = config.rateHz > 96000;
    wireRateHz_ = dualWire_ ? config.rateHz / 2u : config.rateHz;
    sytInterval_ = wireRateHz_ > 48000 ? 16u : 8u;
    framesPerPacket_ = sytInterval_ * (dualWire_ ? 2u : 1u);

    // One MPX-MIDI quadlet per data block covers 8 MIDI ports
    // (amdtp-am824.c: midi_channels = DIV_ROUND_UP(midi_ports, 8)). Under
    // dual-wire the PCM channels double per block (dice-stream.c:174), the
    // MIDI quadlet count does not.
    const uint32_t midiQuadlets = (config.midiPorts + 7u) / 8u;
    dbs_ = config.pcmChannels * (dualWire_ ? 2u : 1u) + midiQuadlets;
    if (dbs_ == 0 || dbs_ > 0xFF) {
        error = "DBS out of range";
        return false;
    }

    // Blocking-mode transfer delay, amdtp-stream.c:29,288-292, computed at
    // the wire rate exactly as Linux does (dice-stream.c halves the rate
    // before amdtp_am824_set_parameters). 12800 ticks for the 48k family,
    // 13162 for the 44.1k family -- identical within each family since
    // interval/rate cancels.
    transferDelayTicks_ = 0x2e00u - kTicksPerCycle +
                          (kTicksPerSecond / wireRateHz_) * SytInterval() +
                          ((kTicksPerSecond % wireRateHz_) * SytInterval()) / wireRateHz_;

    IEC61883::CipHeaderConfig cipConfig{};
    cipConfig.sid = static_cast<uint8_t>(config.sid & 0x3F);
    cipConfig.dbs = static_cast<uint8_t>(dbs_);
    cipConfig.fn = 0;
    cipConfig.qpc = 0;
    cipConfig.sph = false;
    cipConfig.fmt = 0x10; // AM824
    cipConfig.fdf = SfcForRate(wireRateHz_); // wire SFC: halved under dual-wire
    cipConfig.noDataFdf = 0xFF;
    cip_.Configure(cipConfig);

    if (!syt_.Configure(wireRateHz_)) {
        error = "SYT sequence rejected the rate";
        return false;
    }
    ResetStream();
    return true;
}

bool AmdtpTxEncoder::SetSource(ISampleSource* source, std::string& error) {
    if (source != nullptr && source->Channels() != config_.pcmChannels) {
        error = "sample source width does not match the stream's PCM channel count";
        return false;
    }
    source_.store(source, std::memory_order_release);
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
                "ring of this size would drift (the 48k family needs a multiple "
                "of 4, the 44.1k family a multiple of 640)";
        return false;
    }
    return true;
}

void AmdtpTxEncoder::ResetStream() {
    syt_.Reset();
    dbc_.Reset(0);
}

void AmdtpTxEncoder::WriteFrames(uint8_t* dest) {
    const uint32_t frames = framesPerPacket_; // PCM frames, 2x blocks under dual-wire
    const uint32_t channels = config_.pcmChannels;

    ISampleSource* source = source_.load(std::memory_order_acquire);
    const uint32_t got = (source != nullptr) ? source->Pull(pullBuffer_, frames) : 0;
    if (got < frames) {
        // Whatever the source could not supply is silence -- AM824 MBLA zeros,
        // the same thing Linux transmits when no PCM substream is running
        // (write_pcm_silence, amdtp-am824.c:209-220). A data packet always
        // carries exactly SYT_INTERVAL data blocks in blocking mode, so
        // shortening or skipping it is not an option.
        std::memset(&pullBuffer_[static_cast<std::size_t>(got) * channels], 0,
                    static_cast<std::size_t>(frames - got) * channels * sizeof(int32_t));
    }

    const uint32_t midiQuadlets = dbs_ - channels * (dualWire_ ? 2u : 1u);
    if (!dualWire_) {
        // SYT_INTERVAL frames x pcm channels of MBLA quadlets, then the
        // MPX-MIDI no-data quadlet(s) (label 0x80) when the stream carries
        // MIDI positions.
        const int32_t* sample = pullBuffer_;
        for (uint32_t frame = 0; frame < frames; ++frame) {
            for (uint32_t ch = 0; ch < channels; ++ch) {
                StoreAm824Sample(dest, *sample++);
                dest += 4;
            }
            for (uint32_t m = 0; m < midiQuadlets; ++m) {
                StoreBE32(dest, 0x80000000u); // MPX-MIDI, no data this block
                dest += 4;
            }
        }
    } else {
        // Dual-wire: each data block carries two successive PCM frames of
        // every channel, channel-major pairs -- block = [ch0_A, ch0_B, ch1_A,
        // ch1_B, ...] per dice-stream.c:185-189 (position i*2 = channel i
        // frame A, i*2+1 = frame B).
        for (uint32_t block = 0; block < sytInterval_; ++block) {
            const int32_t* frameA = &pullBuffer_[static_cast<std::size_t>(2 * block) * channels];
            const int32_t* frameB = frameA + channels;
            for (uint32_t ch = 0; ch < channels; ++ch) {
                StoreAm824Sample(dest, frameA[ch]);
                dest += 4;
                StoreAm824Sample(dest, frameB[ch]);
                dest += 4;
            }
            for (uint32_t m = 0; m < midiQuadlets; ++m) {
                StoreBE32(dest, 0x80000000u); // MPX-MIDI, no data this block
                dest += 4;
            }
        }
    }
}

uint32_t AmdtpTxEncoder::EncodeNextCycle(uint8_t* payload, uint32_t absCycle) {
    uint32_t sytOffset = 0;
    const bool carriesData = syt_.Next(&sytOffset);
    return EncodeCycleExplicit(payload, absCycle, carriesData, sytOffset);
}

uint32_t AmdtpTxEncoder::EncodeCycleExplicit(uint8_t* payload, uint32_t absCycle,
                                             bool carriesData, uint32_t sytOffset) {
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
    WriteFrames(payload + kCipHeaderBytes);
    dbc_.AdvanceDataBlocks(static_cast<uint8_t>(SytInterval()));
    return DataPacketBytes();
}

} // namespace legacyaudio
