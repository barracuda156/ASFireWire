// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 ASFireWire Project
//
// wire_math_test.cpp — Host checks for the platform-free half of dclprobe.
//
// Runs anywhere (no IOKit, no Mach), so the cadence arithmetic can be verified
// on the machine the port is planned on rather than only on target hardware.
//   make check

#include "wire_math.hpp"

#include <cstdio>
#include <cstdlib>

using namespace dclprobe;

namespace {

int gFailures = 0;

void Check(bool condition, const char* what) {
    if (condition) {
        std::printf("  ok    %s\n", what);
    } else {
        std::printf("  FAIL  %s\n", what);
        ++gFailures;
    }
}

void CheckEq(unsigned long actual, unsigned long expected, const char* what) {
    if (actual == expected) {
        std::printf("  ok    %s (%lu)\n", what, actual);
    } else {
        std::printf("  FAIL  %s: got %lu, expected %lu\n", what, actual, expected);
        ++gFailures;
    }
}

IsochConfig MakeConfig(uint32_t rate, uint32_t channels) {
    IsochConfig c;
    c.sampleRateHz = rate;
    c.channels = channels;
    return c;
}

/// Average frames per cycle over one cadence period must equal rate/8000
/// exactly, or the stream drifts against the device clock.
void CheckAverageRate(uint32_t rate, uint32_t expectedPeriod) {
    const IsochConfig config = MakeConfig(rate, 2);
    const Cadence cadence = ComputeCadence(config);

    char label[128];
    snprintf(label, sizeof(label), "%lu Hz: cadence is expressible",
                  static_cast<unsigned long>(rate));
    Check(cadence.valid, label);
    if (!cadence.valid) {
        return;
    }

    snprintf(label, sizeof(label), "%lu Hz: period packets",
                  static_cast<unsigned long>(rate));
    CheckEq(cadence.periodPackets, expectedPeriod, label);

    uint32_t dataPackets = 0;
    for (uint32_t i = 0; i < cadence.periodPackets; ++i) {
        if (SlotCarriesData(config, i)) {
            ++dataPackets;
        }
    }
    const uint32_t frames = dataPackets * EffectiveFramesPerDataPacket(config);

    snprintf(label, sizeof(label), "%lu Hz: data packets per period",
                  static_cast<unsigned long>(rate));
    CheckEq(dataPackets, cadence.dataPacketsPerPeriod, label);

    // frames / periodPackets == rate / 8000, cross-multiplied to stay integral.
    snprintf(label, sizeof(label), "%lu Hz: exact average frame rate",
                  static_cast<unsigned long>(rate));
    Check(static_cast<uint64_t>(frames) * kCyclesPerSecond ==
              static_cast<uint64_t>(rate) * cadence.periodPackets,
          label);
}

} // namespace

int main() {
    std::printf("dclprobe wire_math checks\n\n");

    std::printf("48 kHz cadence:\n");
    {
        const IsochConfig config = MakeConfig(48000, 2);
        const Cadence cadence = ComputeCadence(config);
        CheckEq(cadence.periodPackets, 4, "period packets");
        CheckEq(cadence.dataPacketsPerPeriod, 3, "data packets per period");
        CheckEq(cadence.framesPerPeriod, 24, "frames per period");

        // The classic AMDTP blocking-mode block: one empty then three data.
        Check(!SlotCarriesData(config, 0), "slot 0 is empty");
        Check(SlotCarriesData(config, 1), "slot 1 carries data");
        Check(SlotCarriesData(config, 2), "slot 2 carries data");
        Check(SlotCarriesData(config, 3), "slot 3 carries data");
        Check(!SlotCarriesData(config, 4), "slot 4 repeats the period");

        CheckEq(SlotPayloadBytes(config, 0), 8, "empty packet payload bytes");
        CheckEq(SlotPayloadBytes(config, 1), 8 + 8 * 2 * 4,
                "data packet payload bytes (2ch)");
    }

    std::printf("\n44.1 kHz cadence:\n");
    {
        const IsochConfig config = MakeConfig(44100, 2);
        const Cadence cadence = ComputeCadence(config);
        // gcd(44100, 64000) = 100, so the pattern repeats every 640 packets.
        // That is 80 ms -- far longer than ASFW's current 48-packet TX ring,
        // and the reason a baked ring must be sized from the cadence.
        CheckEq(cadence.periodPackets, 640, "period packets");
        CheckEq(cadence.dataPacketsPerPeriod, 441, "data packets per period");
        CheckEq(cadence.framesPerPeriod, 3528, "frames per period");
    }

    std::printf("\nSYT_INTERVAL table (Linux amdtp-stream.c:138-147):\n");
    CheckEq(DefaultFramesPerDataPacket(32000), 8, "32 kHz");
    CheckEq(DefaultFramesPerDataPacket(44100), 8, "44.1 kHz");
    CheckEq(DefaultFramesPerDataPacket(48000), 8, "48 kHz");
    CheckEq(DefaultFramesPerDataPacket(88200), 16, "88.2 kHz");
    CheckEq(DefaultFramesPerDataPacket(96000), 16, "96 kHz");
    CheckEq(DefaultFramesPerDataPacket(176400), 32, "176.4 kHz");
    CheckEq(DefaultFramesPerDataPacket(192000), 32, "192 kHz");

    std::printf("\nexact average frame rate across rates:\n");
    // The 44.1 kHz family needs a 640-packet (80 ms) ring for a fully baked
    // cadence; the 48 kHz family needs only 4 packets.
    CheckAverageRate(32000, 2);
    CheckAverageRate(44100, 640);
    CheckAverageRate(48000, 4);
    CheckAverageRate(88200, 640);
    CheckAverageRate(96000, 4);
    CheckAverageRate(176400, 640);
    CheckAverageRate(192000, 4);

    std::printf("\ninexpressible cadence is rejected, not silently wrong:\n");
    {
        // 96 kHz with an 8-frame packet needs 12 frames per cycle: impossible.
        IsochConfig bad = MakeConfig(96000, 2);
        bad.framesPerDataPacket = 8;
        Check(!ComputeCadence(bad).valid, "96 kHz @ 8 frames/packet rejected");

        IsochConfig good = MakeConfig(96000, 2);
        good.framesPerDataPacket = 16;
        Check(ComputeCadence(good).valid, "96 kHz @ 16 frames/packet accepted");
    }

    std::printf("\nheader construction:\n");
    {
        const IsochConfig config = MakeConfig(48000, 2);
        uint32_t mask[2];
        BuildHeaderMask(config, mask);
        // Default matches the known-good AVS client: SY + TAG only, everything
        // else -- tcode, channel, speed, data_length -- left to the DCL engine
        // (UniversalTransmitter.cpp:811-813).
        CheckEq(mask[0], 0x0000C00Ful, "default mask is SY+TAG only (AVS)");
        CheckEq(mask[1], 0x00000000ul, "default leaves data_length to engine");

        IsochConfig owned = config;
        owned.ownFullHeader = true;
        BuildHeaderMask(owned, mask);
        CheckEq(mask[0], 0x0007FFFFul, "own-header mask claims spd+chan+tcode");
        CheckEq(mask[1], 0xFFFF0000ul, "own-header mask claims data_length");

        uint32_t words[2];
        BuildHeaderWords(config, 72, words);
        // tag=1 at [15:14]; sy=0; nothing else is ours to write.
        CheckEq(words[0], 0x00004000ul, "header word 0 (tag only)");
        CheckEq(words[1], 0x00000000ul, "header word 1 untouched by default");

        BuildHeaderWords(owned, 72, words);
        // tcode=0xA at [7:4], S400 speed at [18:16], data_length at [31:16].
        CheckEq(words[0], 0x000240A0ul, "own-header word 0 adds speed+tcode");
        CheckEq(words[1], 0x00480000ul, "own-header word 1 (data_length=72)");
    }

    std::printf("\nendian helpers:\n");
    {
        CheckEq(ByteSwap32(0x12345678ul), 0x78563412ul, "byte swap");
        Check(EncodeHeaderWord(0x11223344u, !HostIsLittleEndian()) == 0x11223344u,
              "host-order request is a no-op");
        Check(EncodeHeaderWord(0x11223344u, HostIsLittleEndian()) == 0x44332211u,
              "opposite-order request swaps");
    }

    std::printf("\ntimestamp decoding:\n");
    {
        // 0xABCD = 1010 1011 1100 1101
        const TimestampDecodings d = DecodeTimestamp(0x0000ABCDu);
        CheckEq(d.ohciSeconds3, (0xABCDu >> 13) & 0x7u, "OHCI seconds field");
        CheckEq(d.ohciCycleCount, 0xABCDu & 0x1FFFu, "OHCI cycle count field");

        const TimestampDecodings f = DecodeTimestamp(0xFFFFFFFFu);
        CheckEq(f.fullSeconds, 0x7Ful, "CYCLE_TIMER seconds width");
        CheckEq(f.fullCycle, 0x1FFFul, "CYCLE_TIMER cycle width");
        CheckEq(f.fullOffset, 0x0FFFul, "CYCLE_TIMER offset width");
    }

    std::printf("\nmach timebase scaling (PowerPC overflow regression):\n");
    {
        // x86: timebase is 1/1, abs == ns.
        CheckEq(static_cast<unsigned long>(ScaleTimebaseDelta(750000, 1, 1)),
                750000ul, "1/1 timebase is identity");

        // PowerPC G5-ish: ns = abs * 1e9 / 33333333, i.e. ~30 ns per tick.
        // 25000 ticks is one 750 us service period.
        const uint32_t numer = 1000000000u, denom = 33333333u;
        CheckEq(static_cast<unsigned long>(ScaleTimebaseDelta(25000, numer, denom)),
                750000ul, "PPC timebase: 25000 ticks == 750 us");
        Check(ScaleTimebaseDelta(-25000, numer, denom) == -750000,
              "negative delta is symmetric");

        // The bug this guards: converting raw mach_absolute_time() values and
        // subtracting afterwards. abs * 1e9 wraps uint64 every 2^64/1e9 ticks
        // (~553 s of uptime at 33.33 MHz), and a delta straddling a wrap point
        // yields nonsense. Reproduced below with an uptime that straddles one.
        const uint64_t deadlineAbs = 18446719074ull; // just under a wrap
        const uint64_t nowAbs = deadlineAbs + 25000ull;
        const int64_t viaRawConvert =
            static_cast<int64_t>((nowAbs * numer) / denom) -
            static_cast<int64_t>((deadlineAbs * numer) / denom);
        Check(viaRawConvert != 750000,
              "raw-timestamp conversion really is broken here (sanity)");
        Check(ScaleTimebaseDelta(static_cast<int64_t>(nowAbs) -
                                     static_cast<int64_t>(deadlineAbs),
                                 numer, denom) == 750000,
              "delta-first conversion survives the wrap");

        // Long intervals (a daemon's uptime): the G4's 1e9/41500882 timebase
        // wraps a plain 64-bit multiply after ~444 s in both directions.
        const uint32_t g4Denom = 41500882u;
        const uint64_t hourAbs = 3600ull * g4Denom;
        Check(ScaleTimebaseDelta(static_cast<int64_t>(hourAbs), numer, g4Denom) ==
                  3600ll * 1000000000ll,
              "one hour of G4 ticks is 3600e9 ns");
        Check(MulDivU64(3600ull * 1000000000ull, g4Denom, numer) == hourAbs,
              "3600e9 ns is one hour of G4 ticks");
        Check(MulDivU64(0xFFFFFFFFFFFFFFFFull, 1u, 1u) == 0xFFFFFFFFFFFFFFFFull,
              "identity scaling keeps the full range");
    }

    std::printf("\n%s (%d failure%s)\n", gFailures == 0 ? "PASS" : "FAIL",
                gFailures, gFailures == 1 ? "" : "s");
    return gFailures == 0 ? 0 : 1;
}
