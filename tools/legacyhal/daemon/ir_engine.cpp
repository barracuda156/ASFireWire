// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 ASFireWire Project

#include "ir_engine.hpp"

#include <cstring>

namespace asfwhal {
namespace {

constexpr uint32_t ReadBe32(const uint8_t* p) {
    return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) | static_cast<uint32_t>(p[3]);
}

/// AM824 MBLA quadlet -> 24-bit signed sample right-justified in int32
/// (the seam convention; AM824Encoder's inverse: label byte dropped, 24-bit
/// two's complement sign-extended).
constexpr int32_t Am824ToPcm24(uint32_t quadlet) {
    const uint32_t v = quadlet & 0x00FFFFFFu;
    return (v & 0x00800000u) != 0 ? static_cast<int32_t>(v | 0xFF000000u)
                                  : static_cast<int32_t>(v);
}

constexpr uint32_t StampCycle(uint32_t stamp) { return (stamp >> 12) & 0x1FFFu; }

} // namespace

IrEngine::IrEngine() { std::memset(decodeBuffer_, 0, sizeof(decodeBuffer_)); }

void IrEngine::Configure(const Config& config) {
    cfg_ = config;
    inputSynced_ = false;
}

void IrEngine::Configure(uint32_t expectedChannel, uint32_t expectedDbs) {
    observer_.Configure(expectedChannel, expectedDbs);
}

void IrEngine::BeginSegment() {
    observer_.BeginSegment();
    inputSynced_ = false;
}

void IrEngine::ConsumeSlot(const uint8_t* slotData, uint32_t capacityBytes, uint32_t stamp) {
    // The observer keeps the B1 counters and the recent ring; the parse is
    // repeated here because it does not expose the packet (cheap: two
    // quadlets).
    observer_.ConsumeSlot(slotData, capacityBytes, stamp);
    if (slotData == nullptr) {
        return;
    }
    uint32_t header = 0;
    __builtin_memcpy(&header, slotData, sizeof(header));
    const legacyaudio::IsochHeaderView isoch = legacyaudio::ParseIsochHeader(header);
    if (isoch.dataLengthBytes > capacityBytes) {
        return; // truncated: counted by the observer, never parsed
    }
    legacyaudio::CipView cip{};
    if (!legacyaudio::ParseCip(slotData + 4, isoch.dataLengthBytes, cip)) {
        return;
    }

    // -- replay cache (cache_seq, amdtp-stream.c:506-529) --
    if (cfg_.planner != nullptr) {
        ReplayEntry e;
        e.dataBlocks = cip.dataBlocks;
        if (cip.dataBlocks != 0 && cip.syt != legacyaudio::kIrSytNoInfo) {
            e.sytOffset =
                ComputeReplaySytOffset(cip.syt, StampCycle(stamp), cfg_.transferDelayTicks);
        } else {
            e.sytOffset = kReplayNoInfo;
        }
        (void)cfg_.planner->PushDeviceEntry(e);
    }

    // -- capture --
    if (cip.dataBlocks != 0 && cfg_.input != nullptr && cfg_.input->Enabled() &&
        cfg_.pullClock != nullptr) {
        DecodeAndWrite(slotData + 4 + 8, cip.dataBlocks, cip.dbs);
    }
}

void IrEngine::DecodeAndWrite(const uint8_t* body, uint32_t blocks, uint32_t dbs) {
    const uint32_t channels = cfg_.input->Channels();
    const uint32_t pcmPerBlock = cfg_.txAudio * (cfg_.dualWire ? 2u : 1u);
    if (channels == 0 || channels > 32 || pcmPerBlock > dbs || cfg_.txAudio != channels) {
        return;
    }
    const uint32_t framesPerBlock = cfg_.dualWire ? 2u : 1u;
    uint32_t frames = blocks * framesPerBlock;
    if (frames > 64) {
        frames = 64;
        blocks = frames / framesPerBlock;
    }
    int32_t* out = decodeBuffer_;
    const uint8_t* q = body;
    for (uint32_t b = 0; b < blocks; ++b) {
        if (!cfg_.dualWire) {
            for (uint32_t ch = 0; ch < channels; ++ch) {
                out[ch] = Am824ToPcm24(ReadBe32(q));
                q += 4;
            }
            out += channels;
        } else {
            // Dual-wire block = [ch0_A, ch0_B, ch1_A, ch1_B, ...] (dice-stream.c:
            // 185-189): two successive frames of every channel, channel-major.
            int32_t* frameA = out;
            int32_t* frameB = out + channels;
            for (uint32_t ch = 0; ch < channels; ++ch) {
                frameA[ch] = Am824ToPcm24(ReadBe32(q));
                frameB[ch] = Am824ToPcm24(ReadBe32(q + 4));
                q += 8;
            }
            out += 2u * channels;
        }
        q += 4u * (dbs - pcmPerBlock); // MIDI / extra quadlets
    }

    // Label in the pull-clock domain: E + inLead, resynced on drift.
    const int64_t want = cfg_.pullClock->Cursor() + static_cast<int64_t>(cfg_.inLead);
    const int64_t drift = inputCursor_ - want;
    if (!inputSynced_ || drift > static_cast<int64_t>(cfg_.resyncTolerance) ||
        drift < -static_cast<int64_t>(cfg_.resyncTolerance)) {
        inputCursor_ = want;
        if (inputSynced_) {
            resyncs_ = resyncs_ + 1;
        }
        inputSynced_ = true;
    }
    cfg_.input->Write(decodeBuffer_, frames, inputCursor_);
    inputCursor_ += frames;
    captureFrames_ = captureFrames_ + frames;
}

} // namespace asfwhal
