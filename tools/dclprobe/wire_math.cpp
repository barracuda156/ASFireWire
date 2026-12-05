// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 ASFireWire Project

#include "wire_math.hpp"

#include <cstring>

namespace dclprobe {
namespace {

uint32_t Gcd(uint32_t a, uint32_t b) {
    while (b != 0) {
        const uint32_t t = a % b;
        a = b;
        b = t;
    }
    return a;
}

} // namespace

IsochConfig::IsochConfig()
    : sampleRateHz(48000),
      channels(2),
      framesPerDataPacket(0), // derive from the rate

      ringPackets(0),
      groupPackets(6),
      ownFullHeader(false),
      bigEndianHeaders(false),
      enableCallbacks(true),
      branchEveryDcl(false),
      dumpProgram(false),
      callbackEveryDcl(false),
      selfUpdateList(false),
      noUserHeader(false),
      minimalProgram(false),
      startOnSecond(false),
      avsShape(false),
      dclFlags(false),
      remotePort(false),
      noOpen(false),
      pumpBeforeStart(false),
      speedCode(0xFFFFFFFFu) {}

uint32_t DefaultFramesPerDataPacket(uint32_t sampleRateHz) {
    // amdtp_syt_intervals[], Linux amdtp-stream.c:138-147.
    if (sampleRateHz > 96000) {
        return 32; // 176.4 / 192 kHz
    }
    if (sampleRateHz > 48000) {
        return 16; // 88.2 / 96 kHz
    }
    return 8; // 32 / 44.1 / 48 kHz
}

uint32_t EffectiveFramesPerDataPacket(const IsochConfig& config) {
    if (config.framesPerDataPacket != 0) {
        return config.framesPerDataPacket;
    }
    return DefaultFramesPerDataPacket(config.sampleRateHz);
}

Cadence ComputeCadence(const IsochConfig& config) {
    Cadence cadence;
    cadence.valid = false;
    cadence.periodPackets = 0;
    cadence.dataPacketsPerPeriod = 0;
    cadence.framesPerPeriod = 0;

    const uint32_t framesPerPacket = EffectiveFramesPerDataPacket(config);
    if (framesPerPacket == 0 || config.sampleRateHz == 0) {
        return cadence;
    }

    // Bresenham over frames: accumulate sampleRate per cycle and emit a data
    // packet whenever a whole packet's worth of frames has accrued.
    //
    //   threshold = framesPerDataPacket * 8000   (frames per packet, scaled)
    //   step      = sampleRateHz                 (frames per cycle,  scaled)
    //
    // The accumulator returns to zero after threshold/gcd(step, threshold)
    // cycles, which is the exact repeat length of the data/empty pattern.
    const uint32_t threshold = framesPerPacket * kCyclesPerSecond;

    // One isochronous cycle carries at most one packet. If a cycle's worth of
    // frames exceeds a packet's capacity the cadence is inexpressible -- which
    // is why SYT_INTERVAL grows with the rate rather than the packet count.
    if (config.sampleRateHz > threshold) {
        return cadence;
    }

    const uint32_t divisor = Gcd(config.sampleRateHz, threshold);
    cadence.valid = true;
    cadence.periodPackets = threshold / divisor;
    cadence.dataPacketsPerPeriod = config.sampleRateHz / divisor;
    cadence.framesPerPeriod = cadence.dataPacketsPerPeriod * framesPerPacket;
    return cadence;
}

bool SlotCarriesData(const IsochConfig& config, uint32_t index) {
    const Cadence cadence = ComputeCadence(config);
    if (!cadence.valid) {
        return false;
    }
    const uint32_t framesPerPacket = EffectiveFramesPerDataPacket(config);
    const uint32_t threshold = framesPerPacket * kCyclesPerSecond;

    // Replay the accumulator to `index`. The period is bounded (640 packets at
    // 44.1 kHz), so fold the index first to keep this cheap and exact.
    const uint32_t folded = index % cadence.periodPackets;

    uint64_t accumulator = 0;
    bool isData = false;
    for (uint32_t i = 0; i <= folded; ++i) {
        accumulator += config.sampleRateHz;
        isData = (accumulator >= threshold);
        if (isData) {
            accumulator -= threshold;
        }
    }
    return isData;
}

uint32_t SlotPayloadBytes(const IsochConfig& config, uint32_t index) {
    if (!SlotCarriesData(config, index)) {
        return kCipHeaderBytes;
    }
    return kCipHeaderBytes +
           EffectiveFramesPerDataPacket(config) * config.channels * kBytesPerSample;
}

TimestampDecodings DecodeTimestamp(uint32_t raw) {
    TimestampDecodings d;
    // OHCI descriptor timeStamp: 3-bit seconds, 13-bit cycle count.
    d.ohciSeconds3 = (raw >> 13) & 0x7u;
    d.ohciCycleCount = raw & 0x1FFFu;
    // Full CYCLE_TIMER register layout (matches ASFW Common/TimingUtils.hpp).
    d.fullSeconds = (raw & 0xFE000000u) >> 25;
    d.fullCycle = (raw & 0x01FFF000u) >> 12;
    d.fullOffset = raw & 0x00000FFFu;
    return d;
}

uint64_t MulDivU64(uint64_t value, uint32_t mul, uint32_t div) {
    // (q * div + r) * mul / div == q * mul + r * mul / div, and r * mul < 2^64.
    const uint64_t q = value / div;
    const uint64_t r = value % div;
    return q * mul + (r * mul) / div;
}

int64_t ScaleTimebaseDelta(int64_t deltaAbs, uint32_t numer, uint32_t denom) {
    if (denom == 0) {
        return 0;
    }
    const bool negative = deltaAbs < 0;
    const uint64_t magnitude =
        negative ? static_cast<uint64_t>(-deltaAbs) : static_cast<uint64_t>(deltaAbs);
    const uint64_t nanos = MulDivU64(magnitude, numer, denom);
    return negative ? -static_cast<int64_t>(nanos) : static_cast<int64_t>(nanos);
}

uint32_t ByteSwap32(uint32_t value) {
    return ((value & 0x000000FFu) << 24) | ((value & 0x0000FF00u) << 8) |
           ((value & 0x00FF0000u) >> 8) | ((value & 0xFF000000u) >> 24);
}

bool HostIsLittleEndian() {
    const uint32_t probe = 1;
    unsigned char first = 0;
    std::memcpy(&first, &probe, 1);
    return first == 1;
}

uint32_t EncodeHeaderWord(uint32_t value, bool bigEndian) {
    const bool hostIsBig = !HostIsLittleEndian();
    if (bigEndian == hostIsBig) {
        return value; // requested order already matches host order
    }
    return ByteSwap32(value);
}

void BuildHeaderMask(const IsochConfig& config, uint32_t outMask[2]) {
    // SY + TAG only, matching the known-good client
    // (UniversalTransmitter.cpp:811-813: mask = 0x0000C00F / 0x00000000, "All
    // bits in this header quad are auto-set!"). The engine owns tcode, channel,
    // speed and data_length. Claiming tcode + data_length as well (the previous
    // default) is now the ownFullHeader deviation only.
    uint32_t mask0 = kHdrTagMask | kHdrSyMask;
    uint32_t mask1 = 0;
    if (config.ownFullHeader) {
        mask0 |= kHdrSpdMask | kHdrChannelMask | kHdrTcodeMask;
        mask1 = 0xFFFF0000u; // data_length
    }
    outMask[0] = mask0;
    outMask[1] = mask1;
}

void BuildHeaderWords(const IsochConfig& config, uint32_t payloadBytes,
                      uint32_t outWords[2]) {
    // AVS writes header[0] = (tag << 14) | sy and never touches header[1]
    // (UniversalTransmitter.cpp:811). sy is 0 here.
    uint32_t word0 = kTagCipStandard << 14;
    uint32_t word1 = 0;
    if (config.ownFullHeader) {
        word0 |= (kSpdS400 << 16) | (kTcodeIsochData << 4);
        word1 = (payloadBytes & 0xFFFFu) << 16;
    }
    outWords[0] = word0;
    outWords[1] = word1;
}

} // namespace dclprobe
