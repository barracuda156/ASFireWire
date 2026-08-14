// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 ASFireWire Project
//
// encoder_test.cpp -- host checks for amdtp_tx_encoder (`make check`).
// Platform-free: builds and runs on any OS (the DriverKit include inside
// AM824Encoder.hpp resolves via the vendored tests/mocks tree, exactly as the
// CMake host tests do). Every expected value is derived from the Linux
// reference the encoder ports (amdtp-stream.c / amdtp-am824.c), not from the
// encoder itself.

#include "amdtp_tx_encoder.hpp"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace {

int failures = 0;

#define CHECK(cond)                                                             \
    do {                                                                        \
        if (!(cond)) {                                                          \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);         \
            ++failures;                                                         \
        }                                                                       \
    } while (0)

uint32_t LoadBE32(const uint8_t* p) {
    return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) | static_cast<uint32_t>(p[3]);
}

// Unfold a CIP SYT field (4-bit cycle | 12-bit offset) into absolute ticks
// given the absolute cycle the packet transmits in, so consecutive data
// packets' presentation deltas can be compared exactly.
uint64_t SytToAbsoluteTicks(uint16_t syt, uint32_t absCycle) {
    const uint32_t sytCycle = (syt >> 12) & 0xF;
    const uint32_t offset = syt & 0xFFF;
    // The presentation cycle is >= the transmit cycle; recover the smallest
    // absolute cycle whose low 4 bits match.
    uint32_t cycle = (absCycle & ~0xFu) | sytCycle;
    if (cycle < absCycle) {
        cycle += 16;
    }
    return static_cast<uint64_t>(cycle) * legacyaudio::kTicksPerCycle + offset;
}

void Test48kPattern() {
    legacyaudio::AmdtpTxEncoder enc;
    legacyaudio::EncoderConfig cfg;
    cfg.rateHz = 48000;
    std::string error;
    CHECK(enc.Configure(cfg, error));

    std::vector<uint32_t> pattern;
    CHECK(enc.BuildSlotPattern(64, pattern, error));
    CHECK(pattern.size() == 64);

    // Blocking 48k from the Linux initial state (last=3072, state=1024):
    // D D D E repeating -- 3 data per 4 cycles, 48 data per 64.
    uint32_t dataCount = 0;
    for (uint32_t i = 0; i < 64; ++i) {
        const bool isData = pattern[i] == enc.DataPacketBytes();
        const bool expectData = (i % 4) != 3;
        CHECK(isData == expectData);
        dataCount += isData ? 1 : 0;
    }
    CHECK(dataCount == 48);
    CHECK(enc.DataPacketBytes() == 8 + 8 * 2 * 4); // CIP + 8 frames x 2ch
    CHECK(enc.EmptyPacketBytes() == 8);

    // A 64-slot ring is 16 whole cadence periods; 63 is not.
    std::vector<uint32_t> bad;
    CHECK(!enc.BuildSlotPattern(63, bad, error));
}

void Test48kStream() {
    legacyaudio::AmdtpTxEncoder enc;
    legacyaudio::EncoderConfig cfg;
    cfg.rateHz = 48000;
    cfg.sid = 5;
    std::string error;
    CHECK(enc.Configure(cfg, error));
    enc.ResetStream();

    uint8_t payload[256];
    uint64_t lastPresentation = 0;
    bool havePresentation = false;
    uint8_t expectedDbc = 0;
    uint32_t dataSeen = 0;

    for (uint32_t cycle = 0; cycle < 4000; ++cycle) {
        const uint32_t bytes = enc.EncodeNextCycle(payload, cycle & 0x1FFF);
        const uint32_t q0 = LoadBE32(payload);
        const uint32_t q1 = LoadBE32(payload + 4);

        CHECK(((q0 >> 24) & 0x3F) == 5);   // SID
        CHECK(((q0 >> 16) & 0xFF) == 2);   // DBS = 2 quadlets (stereo, no MIDI)
        CHECK(((q1 >> 24) & 0x3F) == 0x10); // FMT = AM824
        CHECK((q0 & 0xFF) == expectedDbc); // empty carries next data's DBC

        if (bytes == enc.DataPacketBytes()) {
            CHECK(((q1 >> 16) & 0xFF) == 0x02); // FDF = SFC 48k
            const uint16_t syt = static_cast<uint16_t>(q1 & 0xFFFF);
            CHECK(syt != 0xFFFF);
            const uint64_t presentation = SytToAbsoluteTicks(syt, cycle & 0x1FFF);
            if (havePresentation) {
                // Exactly 8 frames at 48 kHz = 4096 ticks between data
                // packets (amdtp-stream.c: TICKS_PER_SECOND*8/48000).
                CHECK(presentation - lastPresentation == 4096);
            }
            lastPresentation = presentation;
            havePresentation = true;
            expectedDbc = static_cast<uint8_t>(expectedDbc + 8);
            // AM824 label on the first sample quadlet.
            CHECK(payload[8] == 0x40);
            ++dataSeen;
        } else {
            CHECK(bytes == enc.EmptyPacketBytes());
            CHECK(((q1 >> 16) & 0xFF) == 0xFF);      // FDF no-data
            CHECK((q1 & 0xFFFF) == 0xFFFF);           // SYT no-info
        }
    }
    CHECK(dataSeen == 3000); // 3 of 4
}

void Test441Pattern() {
    legacyaudio::AmdtpTxEncoder enc;
    legacyaudio::EncoderConfig cfg;
    cfg.rateHz = 44100;
    std::string error;
    CHECK(enc.Configure(cfg, error));

    // The 44.1 kHz cadence closes only at 640 cycles (80 ms): 441 data + 199
    // empty. 64 must be rejected by the closure check.
    std::vector<uint32_t> pattern;
    CHECK(enc.BuildSlotPattern(640, pattern, error));
    uint32_t dataCount = 0;
    for (uint32_t bytes : pattern) {
        dataCount += (bytes == enc.DataPacketBytes()) ? 1 : 0;
    }
    CHECK(dataCount == 441);

    std::vector<uint32_t> bad;
    CHECK(!enc.BuildSlotPattern(64, bad, error));
}

void Test441Stream() {
    legacyaudio::AmdtpTxEncoder enc;
    legacyaudio::EncoderConfig cfg;
    cfg.rateHz = 44100;
    std::string error;
    CHECK(enc.Configure(cfg, error));
    enc.ResetStream();

    // Over exactly one 640-cycle lap: per-data-packet presentation deltas are
    // 4458 or 4459 ticks (the 147-step fractional machine,
    // amdtp-stream.c:418-438), and the deltas over the lap sum to exactly
    // 640 cycles of ticks -- the machine loses nothing to rounding.
    uint8_t payload[256];
    uint64_t firstPresentation = 0;
    uint64_t lastPresentation = 0;
    uint32_t dataSeen = 0;

    for (uint32_t cycle = 0; cycle < 640; ++cycle) {
        const uint32_t bytes = enc.EncodeNextCycle(payload, cycle);
        if (bytes != enc.DataPacketBytes()) {
            continue;
        }
        const uint32_t q1 = LoadBE32(payload + 4);
        CHECK(((q1 >> 16) & 0xFF) == 0x01); // FDF = SFC 44.1k
        const uint64_t presentation =
            SytToAbsoluteTicks(static_cast<uint16_t>(q1 & 0xFFFF), cycle);
        if (dataSeen == 0) {
            firstPresentation = presentation;
        } else {
            const uint64_t delta = presentation - lastPresentation;
            CHECK(delta == 4458 || delta == 4459);
        }
        lastPresentation = presentation;
        ++dataSeen;
    }
    CHECK(dataSeen == 441);
    // 440 deltas plus the wrap delta back to first+lap must tile the lap:
    // total advance over 441 packets == 640 * 3072 ticks exactly.
    const uint64_t lapTicks = 640ull * legacyaudio::kTicksPerCycle;
    const uint64_t wrapDelta = (firstPresentation + lapTicks) - lastPresentation;
    CHECK(wrapDelta == 4458 || wrapDelta == 4459);
}

void TestMidiQuadlet() {
    legacyaudio::AmdtpTxEncoder enc;
    legacyaudio::EncoderConfig cfg;
    cfg.rateHz = 48000;
    cfg.pcmChannels = 2;
    cfg.midiPorts = 1;
    std::string error;
    CHECK(enc.Configure(cfg, error));
    CHECK(enc.DataBlockQuadlets() == 3); // 2 PCM + 1 MPX-MIDI
    CHECK(enc.DataPacketBytes() == 8 + 8 * 3 * 4);

    enc.ResetStream();
    uint8_t payload[256];
    const uint32_t bytes = enc.EncodeNextCycle(payload, 0);
    CHECK(bytes == enc.DataPacketBytes());
    // Frame 0: two PCM quadlets then the MIDI no-data quadlet (label 0x80).
    CHECK(payload[8] == 0x40);
    CHECK(payload[12] == 0x40);
    CHECK(payload[16] == 0x80);
    CHECK(payload[17] == 0 && payload[18] == 0 && payload[19] == 0);
}

/// Hands out a fixed number of frames of a known ramp and then runs dry --
/// the encoder must silence the shortfall rather than shorten the packet.
class RampSource : public legacyaudio::ISampleSource {
  public:
    RampSource(uint32_t channels, uint32_t frameLimit)
        : channels_(channels), remaining_(frameLimit), next_(1) {}

    uint32_t Channels() const override { return channels_; }

    uint32_t Pull(int32_t* dest, uint32_t frames) override {
        const uint32_t give = (frames < remaining_) ? frames : remaining_;
        for (uint32_t frame = 0; frame < give; ++frame) {
            for (uint32_t ch = 0; ch < channels_; ++ch) {
                *dest++ = next_;
            }
            ++next_;
        }
        remaining_ -= give;
        return give;
    }

  private:
    uint32_t channels_;
    uint32_t remaining_;
    int32_t next_;
};

void TestSourceSeam() {
    legacyaudio::AmdtpTxEncoder enc;
    legacyaudio::EncoderConfig cfg;
    cfg.rateHz = 48000;
    cfg.pcmChannels = 2;
    std::string error;
    CHECK(enc.Configure(cfg, error));

    uint8_t payload[256];

    // No source bound: every sample quadlet is AM824 MBLA silence, which is
    // what Linux transmits with no PCM substream running (write_pcm_silence,
    // amdtp-am824.c:209-220) -- label 0x40 over a zero sample.
    enc.ResetStream();
    CHECK(enc.EncodeNextCycle(payload, 0) == enc.DataPacketBytes());
    for (uint32_t q = 0; q < 8 * 2; ++q) {
        CHECK(LoadBE32(payload + 8 + q * 4) == 0x40000000u);
    }

    // A source that runs dry mid-packet: the frames it supplied are carried
    // verbatim, the rest are silence, and the packet keeps its full length --
    // blocking mode has no shorter data packet to fall back to.
    RampSource ramp(2, 3);
    CHECK(enc.SetSource(&ramp, error));
    enc.ResetStream();
    CHECK(enc.EncodeNextCycle(payload, 0) == enc.DataPacketBytes());
    for (uint32_t frame = 0; frame < 8; ++frame) {
        const uint32_t expected =
            (frame < 3) ? (0x40000000u | (frame + 1)) : 0x40000000u;
        CHECK(LoadBE32(payload + 8 + (frame * 2 + 0) * 4) == expected);
        CHECK(LoadBE32(payload + 8 + (frame * 2 + 1) * 4) == expected);
    }

    // Negative samples keep their 24-bit two's-complement bits under the label.
    class NegativeSource : public legacyaudio::ISampleSource {
      public:
        uint32_t Channels() const override { return 2; }
        uint32_t Pull(int32_t* dest, uint32_t frames) override {
            for (uint32_t i = 0; i < frames * 2; ++i) {
                dest[i] = -1;
            }
            return frames;
        }
    } negative;
    CHECK(enc.SetSource(&negative, error));
    enc.ResetStream();
    CHECK(enc.EncodeNextCycle(payload, 0) == enc.DataPacketBytes());
    CHECK(LoadBE32(payload + 8) == 0x40FFFFFFu);

    // A source of the wrong width is refused rather than silently misread.
    RampSource wrongWidth(4, 100);
    error.clear();
    CHECK(!enc.SetSource(&wrongWidth, error));
    CHECK(!error.empty());
}

// ---- M2.7: full rate matrix (88.2/96/176.4/192k, DICE dual-wire) ----

void TestHighRateParams() {
    struct Case {
        uint32_t rateHz;
        uint32_t wireRate;
        bool dualWire;
        uint32_t sytInterval;
        uint32_t framesPerPacket;
        uint32_t dbs;
        uint32_t dataBytes;
        uint8_t fdf;
    };
    // Wire truth: dual-wire above 96k halves the AMDTP rate and doubles the
    // quadlets per block (dice-stream.c:163-195); SYT_INTERVAL follows the
    // wire SFC (amdtp-stream.c:138-146); FDF carries the wire SFC
    // (amdtp-am824.c:94). SYT_INTERVAL 32 never appears on a DICE wire.
    const Case cases[] = {
        {44100, 44100, false, 8, 8, 2, 8 + 8 * 2 * 4, 0x01},
        {48000, 48000, false, 8, 8, 2, 8 + 8 * 2 * 4, 0x02},
        {88200, 88200, false, 16, 16, 2, 8 + 16 * 2 * 4, 0x03},
        {96000, 96000, false, 16, 16, 2, 8 + 16 * 2 * 4, 0x04},
        {176400, 88200, true, 16, 32, 4, 8 + 16 * 4 * 4, 0x03},
        {192000, 96000, true, 16, 32, 4, 8 + 16 * 4 * 4, 0x04},
    };
    for (const Case& c : cases) {
        legacyaudio::AmdtpTxEncoder enc;
        legacyaudio::EncoderConfig cfg;
        cfg.rateHz = c.rateHz;
        std::string error;
        CHECK(enc.Configure(cfg, error));
        CHECK(enc.WireRateHz() == c.wireRate);
        CHECK(enc.DualWire() == c.dualWire);
        CHECK(enc.SytInterval() == c.sytInterval);
        CHECK(enc.FramesPerPacket() == c.framesPerPacket);
        CHECK(enc.DataBlockQuadlets() == c.dbs);
        CHECK(enc.DataPacketBytes() == c.dataBytes);

        uint8_t payload[512];
        enc.ResetStream();
        CHECK(enc.EncodeNextCycle(payload, 0) == enc.DataPacketBytes());
        const uint32_t q1 = LoadBE32(payload + 4);
        CHECK(((q1 >> 16) & 0xFF) == c.fdf);
    }

    legacyaudio::AmdtpTxEncoder enc;
    legacyaudio::EncoderConfig cfg;
    cfg.rateHz = 32000; // capped out on the INT202 and not in the rate set
    std::string error;
    CHECK(!enc.Configure(cfg, error));
}

// The rate-matrix gift: ticks per data packet at 88.2k/SYT16 equal
// 44.1k/SYT8 and at 96k/SYT16 equal 48k/SYT8, so each new rate's data/empty
// cadence must be *identical* to its family's proven one, and the closure
// moduli (640 / multiple-of-4) carry over.
void TestFamilyPatternIdentity() {
    struct Pair {
        uint32_t provenRate;
        uint32_t newRate;
        uint32_t ringSlots;
        uint32_t badSlots; // a length the closure check must reject
    };
    const Pair pairs[] = {
        {44100, 88200, 640, 64},
        {44100, 176400, 640, 64},
        {48000, 96000, 64, 63},
        {48000, 192000, 64, 63},
    };
    for (const Pair& p : pairs) {
        legacyaudio::AmdtpTxEncoder proven;
        legacyaudio::AmdtpTxEncoder fresh;
        legacyaudio::EncoderConfig cfg;
        std::string error;
        cfg.rateHz = p.provenRate;
        CHECK(proven.Configure(cfg, error));
        cfg.rateHz = p.newRate;
        CHECK(fresh.Configure(cfg, error));

        std::vector<uint32_t> provenPattern;
        std::vector<uint32_t> freshPattern;
        CHECK(proven.BuildSlotPattern(p.ringSlots, provenPattern, error));
        CHECK(fresh.BuildSlotPattern(p.ringSlots, freshPattern, error));
        CHECK(provenPattern.size() == freshPattern.size());
        for (uint32_t i = 0; i < provenPattern.size(); ++i) {
            const bool provenData = provenPattern[i] == proven.DataPacketBytes();
            const bool freshData = freshPattern[i] == fresh.DataPacketBytes();
            CHECK(provenData == freshData);
        }

        std::vector<uint32_t> bad;
        CHECK(!fresh.BuildSlotPattern(p.badSlots, bad, error));
    }
}

void TestHighRateStream96k() {
    legacyaudio::AmdtpTxEncoder enc;
    legacyaudio::EncoderConfig cfg;
    cfg.rateHz = 96000;
    std::string error;
    CHECK(enc.Configure(cfg, error));
    enc.ResetStream();

    uint8_t payload[512];
    uint64_t lastPresentation = 0;
    bool havePresentation = false;
    uint8_t expectedDbc = 0;
    uint32_t dataSeen = 0;

    for (uint32_t cycle = 0; cycle < 4000; ++cycle) {
        const uint32_t bytes = enc.EncodeNextCycle(payload, cycle & 0x1FFF);
        const uint32_t q0 = LoadBE32(payload);
        const uint32_t q1 = LoadBE32(payload + 4);
        CHECK(((q0 >> 16) & 0xFF) == 2); // DBS = 2 quadlets (stereo, no MIDI)
        CHECK((q0 & 0xFF) == expectedDbc);

        if (bytes == enc.DataPacketBytes()) {
            CHECK(((q1 >> 16) & 0xFF) == 0x04); // FDF = SFC 96k
            const uint16_t syt = static_cast<uint16_t>(q1 & 0xFFFF);
            CHECK(syt != 0xFFFF);
            const uint64_t presentation = SytToAbsoluteTicks(syt, cycle & 0x1FFF);
            if (havePresentation) {
                // 16 frames at 96 kHz = 4096 ticks -- the same delta as
                // 8 frames at 48 kHz (the family identity).
                CHECK(presentation - lastPresentation == 4096);
            }
            lastPresentation = presentation;
            havePresentation = true;
            expectedDbc = static_cast<uint8_t>(expectedDbc + 16);
            ++dataSeen;
        } else {
            CHECK(bytes == enc.EmptyPacketBytes());
        }
    }
    CHECK(dataSeen == 3000); // 3 of 4, identical to 48k
}

void TestHighRateStream882k() {
    legacyaudio::AmdtpTxEncoder enc;
    legacyaudio::EncoderConfig cfg;
    cfg.rateHz = 88200;
    std::string error;
    CHECK(enc.Configure(cfg, error));
    enc.ResetStream();

    uint8_t payload[512];
    uint64_t firstPresentation = 0;
    uint64_t lastPresentation = 0;
    uint32_t dataSeen = 0;

    for (uint32_t cycle = 0; cycle < 640; ++cycle) {
        const uint32_t bytes = enc.EncodeNextCycle(payload, cycle);
        if (bytes != enc.DataPacketBytes()) {
            continue;
        }
        const uint32_t q1 = LoadBE32(payload + 4);
        CHECK(((q1 >> 16) & 0xFF) == 0x03); // FDF = SFC 88.2k
        const uint64_t presentation =
            SytToAbsoluteTicks(static_cast<uint16_t>(q1 & 0xFFFF), cycle);
        if (dataSeen == 0) {
            firstPresentation = presentation;
        } else {
            const uint64_t delta = presentation - lastPresentation;
            // 16 frames at 88.2 kHz: the same 4458/4459 fractional ladder as
            // 8 frames at 44.1 kHz.
            CHECK(delta == 4458 || delta == 4459);
        }
        lastPresentation = presentation;
        ++dataSeen;
    }
    CHECK(dataSeen == 441);
    const uint64_t lapTicks = 640ull * legacyaudio::kTicksPerCycle;
    const uint64_t wrapDelta = (firstPresentation + lapTicks) - lastPresentation;
    CHECK(wrapDelta == 4458 || wrapDelta == 4459);
}

/// Distinct value per (frame, channel) so the dual-wire interleave is
/// byte-checkable: sample = (channel+1) << 16 | (frame index + 1).
class GridSource : public legacyaudio::ISampleSource {
  public:
    GridSource(uint32_t channels, uint32_t frameLimit)
        : channels_(channels), remaining_(frameLimit) {}

    uint32_t Channels() const override { return channels_; }

    uint32_t Pull(int32_t* dest, uint32_t frames) override {
        const uint32_t give = (frames < remaining_) ? frames : remaining_;
        for (uint32_t frame = 0; frame < give; ++frame) {
            ++nextFrame_;
            for (uint32_t ch = 0; ch < channels_; ++ch) {
                *dest++ = static_cast<int32_t>(((ch + 1u) << 16) | nextFrame_);
            }
        }
        remaining_ -= give;
        return give;
    }

  private:
    uint32_t channels_;
    uint32_t remaining_;
    uint32_t nextFrame_{0};
};

void TestDualWireLayout() {
    legacyaudio::AmdtpTxEncoder enc;
    legacyaudio::EncoderConfig cfg;
    cfg.rateHz = 192000;
    cfg.pcmChannels = 2;
    std::string error;
    CHECK(enc.Configure(cfg, error));

    GridSource grid(2, 1000);
    CHECK(enc.SetSource(&grid, error));
    enc.ResetStream();

    uint8_t payload[512];
    CHECK(enc.EncodeNextCycle(payload, 0) == enc.DataPacketBytes());

    // Block b carries PCM frames 2b and 2b+1 in channel-major pairs
    // (dice-stream.c:185-189): [ch0_A, ch0_B, ch1_A, ch1_B].
    for (uint32_t block = 0; block < 16; ++block) {
        const uint8_t* q = payload + 8 + block * 4 * 4;
        const uint32_t frameA = 2 * block + 1; // GridSource counts from 1
        const uint32_t frameB = 2 * block + 2;
        CHECK(LoadBE32(q + 0) == (0x40000000u | (1u << 16) | frameA)); // ch0_A
        CHECK(LoadBE32(q + 4) == (0x40000000u | (1u << 16) | frameB)); // ch0_B
        CHECK(LoadBE32(q + 8) == (0x40000000u | (2u << 16) | frameA)); // ch1_A
        CHECK(LoadBE32(q + 12) == (0x40000000u | (2u << 16) | frameB)); // ch1_B
    }

    // DBC advances by SYT_INTERVAL data *blocks* (16), not PCM frames (32).
    const uint32_t bytes2 = enc.EncodeNextCycle(payload, 1);
    const uint32_t q0 = LoadBE32(payload);
    if (bytes2 == enc.DataPacketBytes()) {
        CHECK((q0 & 0xFF) == 16);
    }

    // A dry source mid-packet silences whole *frames* while keeping the
    // dual-wire pair layout: with 3 frames left, block 0 = [f1, f2] real,
    // block 1 = [f3, silence], block 2+ all silence.
    legacyaudio::AmdtpTxEncoder enc2;
    CHECK(enc2.Configure(cfg, error));
    GridSource dry(2, 3);
    CHECK(enc2.SetSource(&dry, error));
    enc2.ResetStream();
    CHECK(enc2.EncodeNextCycle(payload, 0) == enc2.DataPacketBytes());
    const uint8_t* b0 = payload + 8;
    CHECK(LoadBE32(b0 + 0) == (0x40000000u | (1u << 16) | 1u));
    CHECK(LoadBE32(b0 + 4) == (0x40000000u | (1u << 16) | 2u));
    const uint8_t* b1 = payload + 8 + 16;
    CHECK(LoadBE32(b1 + 0) == (0x40000000u | (1u << 16) | 3u));
    CHECK(LoadBE32(b1 + 4) == 0x40000000u); // frame 4: silence
    CHECK(LoadBE32(b1 + 8) == (0x40000000u | (2u << 16) | 3u));
    CHECK(LoadBE32(b1 + 12) == 0x40000000u);
    const uint8_t* b2 = payload + 8 + 32;
    for (uint32_t q = 0; q < 4; ++q) {
        CHECK(LoadBE32(b2 + q * 4) == 0x40000000u);
    }
}

void TestToneSource() {
    legacyaudio::ToneSource tone;
    std::string error;
    CHECK(tone.Configure(2, 48000, 12000, 0.5, error)); // 4 samples per period
    CHECK(tone.Channels() == 2);

    int32_t frames[8];
    CHECK(tone.Pull(frames, 4) == 4);
    // sin(0), sin(pi/2), sin(pi), sin(3pi/2) scaled by 0.5 full scale, and the
    // same value on every channel.
    CHECK(frames[0] == 0);
    CHECK(frames[1] == 0);
    CHECK(frames[2] == static_cast<int32_t>(0.5 * 8388607.0));
    CHECK(frames[3] == frames[2]);
    CHECK(frames[6] < 0);

    CHECK(!tone.Configure(2, 48000, 1000, 1.5, error)); // amplitude out of range
    CHECK(!tone.Configure(0, 48000, 1000, 0.5, error)); // no channels
}

} // namespace

int main() {
    Test48kPattern();
    Test48kStream();
    Test441Pattern();
    Test441Stream();
    TestMidiQuadlet();
    TestSourceSeam();
    TestHighRateParams();
    TestFamilyPatternIdentity();
    TestHighRateStream96k();
    TestHighRateStream882k();
    TestDualWireLayout();
    TestToneSource();
    if (failures == 0) {
        std::printf("encoder_test: all checks passed\n");
        return 0;
    }
    std::printf("encoder_test: %d check(s) FAILED\n", failures);
    return 1;
}
