// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 ASFireWire Project
//
// source_test.cpp -- host checks for the M2.6 producer seam (`make check`):
// container parsing (pcm_file), the SPSC FIFO and its underrun/tail
// accounting (sample_fifo), and the decoding producer end to end
// (file_producer). Platform-free apart from POSIX threads and mkstemp, so it
// runs on any host -- and on both legacy targets, where it is the only
// verification available without hardware.
//
// Containers are built byte by byte here rather than read from fixtures, so
// the expectations come from the format specifications (RIFF/WAVE, AIFF-1.3)
// instead of from whatever the parser happens to do.

#include "file_producer.hpp"
#include "pcm_file.hpp"
#include "sample_fifo.hpp"

#include <pthread.h>
#include <sched.h>
#include <unistd.h>

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace {

int failures = 0;

#define CHECK(cond)                                                                                \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                            \
            ++failures;                                                                            \
        }                                                                                          \
    } while (0)

// ------------------------------------------------------------ byte emitters

void PutTag(std::vector<uint8_t>& out, const char* tag) {
    for (int i = 0; i < 4; ++i) {
        out.push_back(static_cast<uint8_t>(tag[i]));
    }
}

void PutLE16(std::vector<uint8_t>& out, uint16_t value) {
    out.push_back(static_cast<uint8_t>(value & 0xFF));
    out.push_back(static_cast<uint8_t>(value >> 8));
}

void PutLE32(std::vector<uint8_t>& out, uint32_t value) {
    for (int i = 0; i < 4; ++i) {
        out.push_back(static_cast<uint8_t>((value >> (8 * i)) & 0xFF));
    }
}

void PutBE16(std::vector<uint8_t>& out, uint16_t value) {
    out.push_back(static_cast<uint8_t>(value >> 8));
    out.push_back(static_cast<uint8_t>(value & 0xFF));
}

void PutBE32(std::vector<uint8_t>& out, uint32_t value) {
    for (int i = 3; i >= 0; --i) {
        out.push_back(static_cast<uint8_t>((value >> (8 * i)) & 0xFF));
    }
}

/// 80-bit IEEE extended, written independently of the decoder under test:
/// value = mantissa * 2^(exponent - 16383 - 63) with the integer bit explicit.
void PutExtended80(std::vector<uint8_t>& out, double value) {
    int exponent = 0;
    const double m = std::frexp(value, &exponent); // value = m * 2^exponent, 0.5 <= m < 1
    const uint64_t mantissa = static_cast<uint64_t>(std::ldexp(m, 64));
    PutBE16(out, static_cast<uint16_t>(exponent + 16382));
    for (int i = 7; i >= 0; --i) {
        out.push_back(static_cast<uint8_t>((mantissa >> (8 * i)) & 0xFF));
    }
}

void PutSample16(std::vector<uint8_t>& out, int32_t value, bool littleEndian) {
    const uint16_t raw = static_cast<uint16_t>(value & 0xFFFF);
    if (littleEndian) {
        PutLE16(out, raw);
    } else {
        PutBE16(out, raw);
    }
}

void PutSample24(std::vector<uint8_t>& out, int32_t value, bool littleEndian) {
    const uint32_t raw = static_cast<uint32_t>(value) & 0x00FFFFFFu;
    if (littleEndian) {
        out.push_back(static_cast<uint8_t>(raw & 0xFF));
        out.push_back(static_cast<uint8_t>((raw >> 8) & 0xFF));
        out.push_back(static_cast<uint8_t>((raw >> 16) & 0xFF));
    } else {
        out.push_back(static_cast<uint8_t>((raw >> 16) & 0xFF));
        out.push_back(static_cast<uint8_t>((raw >> 8) & 0xFF));
        out.push_back(static_cast<uint8_t>(raw & 0xFF));
    }
}

// ---------------------------------------------------------- container builds

const uint8_t kPcmSubFormatGuid[16] = {0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10, 0x00,
                                       0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71};

struct WavSpec {
    uint16_t formatTag{1};
    uint16_t channels{2};
    uint32_t rateHz{48000};
    uint16_t bits{16};
    uint32_t subFormat{1}; ///< only for WAVE_FORMAT_EXTENSIBLE
    bool omitFmt{false};
    bool omitData{false};
};

std::vector<uint8_t> BuildWav(const WavSpec& spec, const std::vector<uint8_t>& samples) {
    std::vector<uint8_t> fmt;
    PutLE16(fmt, spec.formatTag);
    PutLE16(fmt, spec.channels);
    PutLE32(fmt, spec.rateHz);
    PutLE32(fmt, spec.rateHz * spec.channels * (spec.bits / 8u)); // byte rate
    PutLE16(fmt, static_cast<uint16_t>(spec.channels * (spec.bits / 8u)));
    PutLE16(fmt, spec.bits);
    if (spec.formatTag == 0xFFFE) {
        PutLE16(fmt, 22); // cbSize
        PutLE16(fmt, spec.bits);
        PutLE32(fmt, 3); // channel mask
        std::vector<uint8_t> guid(kPcmSubFormatGuid, kPcmSubFormatGuid + 16);
        guid[0] = static_cast<uint8_t>(spec.subFormat & 0xFF);
        for (std::size_t i = 0; i < guid.size(); ++i) {
            fmt.push_back(guid[i]);
        }
    }

    std::vector<uint8_t> body;
    PutTag(body, "WAVE");
    if (!spec.omitFmt) {
        PutTag(body, "fmt ");
        PutLE32(body, static_cast<uint32_t>(fmt.size()));
        body.insert(body.end(), fmt.begin(), fmt.end());
    }
    // An unknown chunk between fmt and data: the walker must skip it.
    PutTag(body, "LIST");
    PutLE32(body, 5);
    for (int i = 0; i < 5; ++i) {
        body.push_back(0x2A);
    }
    body.push_back(0x00); // pad to even
    if (!spec.omitData) {
        PutTag(body, "data");
        PutLE32(body, static_cast<uint32_t>(samples.size()));
        body.insert(body.end(), samples.begin(), samples.end());
    }

    std::vector<uint8_t> out;
    PutTag(out, "RIFF");
    PutLE32(out, static_cast<uint32_t>(body.size()));
    out.insert(out.end(), body.begin(), body.end());
    return out;
}

struct AiffSpec {
    bool aifc{false};
    const char* compression{"NONE"};
    uint16_t channels{2};
    double rateHz{44100.0};
    uint16_t bits{16};
    uint32_t declaredFrames{0}; ///< 0 = derive from the sample bytes
    uint32_t ssndSkip{0};
};

std::vector<uint8_t> BuildAiff(const AiffSpec& spec, const std::vector<uint8_t>& samples) {
    const uint32_t frameBytes = spec.channels * (spec.bits / 8u);
    const uint32_t frames = (spec.declaredFrames != 0)
                                ? spec.declaredFrames
                                : static_cast<uint32_t>(samples.size() / frameBytes);

    std::vector<uint8_t> comm;
    PutBE16(comm, spec.channels);
    PutBE32(comm, frames);
    PutBE16(comm, spec.bits);
    PutExtended80(comm, spec.rateHz);
    if (spec.aifc) {
        PutTag(comm, spec.compression);
        comm.push_back(0); // empty pstring name
        comm.push_back(0); // pad
    }

    std::vector<uint8_t> ssnd;
    PutBE32(ssnd, spec.ssndSkip);
    PutBE32(ssnd, 0); // blockSize
    for (uint32_t i = 0; i < spec.ssndSkip; ++i) {
        ssnd.push_back(0);
    }
    ssnd.insert(ssnd.end(), samples.begin(), samples.end());

    std::vector<uint8_t> body;
    PutTag(body, spec.aifc ? "AIFC" : "AIFF");
    PutTag(body, "COMM");
    PutBE32(body, static_cast<uint32_t>(comm.size()));
    body.insert(body.end(), comm.begin(), comm.end());
    if ((comm.size() & 1u) != 0) {
        body.push_back(0);
    }
    PutTag(body, "SSND");
    PutBE32(body, static_cast<uint32_t>(ssnd.size()));
    body.insert(body.end(), ssnd.begin(), ssnd.end());

    std::vector<uint8_t> out;
    PutTag(out, "FORM");
    PutBE32(out, static_cast<uint32_t>(body.size()));
    out.insert(out.end(), body.begin(), body.end());
    return out;
}

bool Mentions(const std::string& text, const char* needle) {
    return text.find(needle) != std::string::npos;
}

// ------------------------------------------------------------------- checks

void TestExtended80() {
    // Golden encodings from the AIFF specification's own examples.
    const uint8_t k44100[10] = {0x40, 0x0E, 0xAC, 0x44, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
    const uint8_t k48000[10] = {0x40, 0x0E, 0xBB, 0x80, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
    const uint8_t k96000[10] = {0x40, 0x0F, 0xBB, 0x80, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
    const uint8_t kZero[10] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    const uint8_t kInf[10] = {0x7F, 0xFF, 0x80, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
    CHECK(legacyaudio::DecodeExtended80(k44100) == 44100.0);
    CHECK(legacyaudio::DecodeExtended80(k48000) == 48000.0);
    CHECK(legacyaudio::DecodeExtended80(k96000) == 96000.0);
    CHECK(legacyaudio::DecodeExtended80(kZero) == 0.0);
    CHECK(legacyaudio::DecodeExtended80(kInf) == 0.0);

    // ...and the test's own writer agrees with them, so the AIFF builds below
    // carry real sample rates.
    std::vector<uint8_t> written;
    PutExtended80(written, 44100.0);
    CHECK(written.size() == 10 && std::memcmp(&written[0], k44100, 10) == 0);
}

void TestWav16() {
    std::vector<uint8_t> samples;
    const int32_t values[8] = {0, 1, -1, 32767, -32768, 1234, -1234, 256};
    for (int i = 0; i < 8; ++i) {
        PutSample16(samples, values[i], true);
    }
    WavSpec spec; // stereo 48k 16-bit: 4 frames
    const std::vector<uint8_t> wav = BuildWav(spec, samples);

    legacyaudio::MemoryByteReader reader(&wav[0], wav.size());
    legacyaudio::PcmFileReader parser;
    std::string error;
    CHECK(parser.Open(reader, error));
    CHECK(parser.Format().rateHz == 48000);
    CHECK(parser.Format().channels == 2);
    CHECK(parser.Format().bitsPerSample == 16);
    CHECK(parser.Format().littleEndian);
    CHECK(parser.Format().frameCount == 4);
    CHECK(std::string(parser.Format().container) == "WAV");

    int32_t decoded[8];
    CHECK(parser.ReadFrames(decoded, 4, error) == 4);
    for (int i = 0; i < 8; ++i) {
        // 16-bit scales into the seam's 24-bit convention by <<8.
        CHECK(decoded[i] == values[i] * 256);
    }
    CHECK(parser.AtEnd());
    CHECK(parser.ReadFrames(decoded, 4, error) == 0);
    parser.Rewind();
    CHECK(parser.ReadFrames(decoded, 1, error) == 1);
    CHECK(decoded[0] == 0 && decoded[1] == 256);
}

void TestWav24() {
    std::vector<uint8_t> samples;
    const int32_t values[6] = {0, 1, -1, 8388607, -8388608, -2};
    for (int i = 0; i < 6; ++i) {
        PutSample24(samples, values[i], true);
    }
    WavSpec spec;
    spec.bits = 24;
    spec.channels = 3;
    spec.rateHz = 44100;
    const std::vector<uint8_t> wav = BuildWav(spec, samples);

    legacyaudio::MemoryByteReader reader(&wav[0], wav.size());
    legacyaudio::PcmFileReader parser;
    std::string error;
    CHECK(parser.Open(reader, error));
    CHECK(parser.Format().rateHz == 44100);
    CHECK(parser.Format().channels == 3);
    CHECK(parser.Format().bitsPerSample == 24);
    CHECK(parser.Format().frameCount == 2);

    int32_t decoded[6];
    CHECK(parser.ReadFrames(decoded, 2, error) == 2);
    for (int i = 0; i < 6; ++i) {
        CHECK(decoded[i] == values[i]); // sign extension out of 24 bits
    }
}

void TestWavExtensible() {
    std::vector<uint8_t> samples;
    for (int i = 0; i < 4; ++i) {
        PutSample16(samples, static_cast<int16_t>(100 * i), true);
    }
    WavSpec spec;
    spec.formatTag = 0xFFFE;
    const std::vector<uint8_t> wav = BuildWav(spec, samples);

    legacyaudio::MemoryByteReader reader(&wav[0], wav.size());
    legacyaudio::PcmFileReader parser;
    std::string error;
    CHECK(parser.Open(reader, error));
    CHECK(parser.Format().channels == 2 && parser.Format().bitsPerSample == 16);

    // Same container, float SubFormat: refused, and the message says why.
    WavSpec floatSpec = spec;
    floatSpec.subFormat = 3;
    const std::vector<uint8_t> floatWav = BuildWav(floatSpec, samples);
    legacyaudio::MemoryByteReader floatReader(&floatWav[0], floatWav.size());
    legacyaudio::PcmFileReader floatParser;
    error.clear();
    CHECK(!floatParser.Open(floatReader, error));
    CHECK(Mentions(error, "float"));
}

void TestWavRefusals() {
    std::vector<uint8_t> samples(64, 0);
    std::string error;

    {   // IEEE float
        WavSpec spec;
        spec.formatTag = 3;
        spec.bits = 32;
        const std::vector<uint8_t> wav = BuildWav(spec, samples);
        legacyaudio::MemoryByteReader reader(&wav[0], wav.size());
        legacyaudio::PcmFileReader parser;
        CHECK(!parser.Open(reader, error));
        CHECK(Mentions(error, "float"));
    }
    {   // 32-bit integer PCM: out of scope, and named as such
        WavSpec spec;
        spec.bits = 32;
        const std::vector<uint8_t> wav = BuildWav(spec, samples);
        legacyaudio::MemoryByteReader reader(&wav[0], wav.size());
        legacyaudio::PcmFileReader parser;
        error.clear();
        CHECK(!parser.Open(reader, error));
        CHECK(Mentions(error, "32-bit"));
    }
    {   // 8-bit
        WavSpec spec;
        spec.bits = 8;
        const std::vector<uint8_t> wav = BuildWav(spec, samples);
        legacyaudio::MemoryByteReader reader(&wav[0], wav.size());
        legacyaudio::PcmFileReader parser;
        error.clear();
        CHECK(!parser.Open(reader, error));
        CHECK(Mentions(error, "8-bit"));
    }
    {   // no 'data'
        WavSpec spec;
        spec.omitData = true;
        const std::vector<uint8_t> wav = BuildWav(spec, samples);
        legacyaudio::MemoryByteReader reader(&wav[0], wav.size());
        legacyaudio::PcmFileReader parser;
        error.clear();
        CHECK(!parser.Open(reader, error));
        CHECK(Mentions(error, "data"));
    }
    {   // no 'fmt '
        WavSpec spec;
        spec.omitFmt = true;
        const std::vector<uint8_t> wav = BuildWav(spec, samples);
        legacyaudio::MemoryByteReader reader(&wav[0], wav.size());
        legacyaudio::PcmFileReader parser;
        error.clear();
        CHECK(!parser.Open(reader, error));
        CHECK(Mentions(error, "fmt"));
    }
    {   // RF64 and plain garbage
        std::vector<uint8_t> rf64;
        PutTag(rf64, "RF64");
        PutLE32(rf64, 100);
        PutTag(rf64, "WAVE");
        rf64.resize(64, 0);
        legacyaudio::MemoryByteReader reader(&rf64[0], rf64.size());
        legacyaudio::PcmFileReader parser;
        error.clear();
        CHECK(!parser.Open(reader, error));
        CHECK(Mentions(error, "RF64"));

        std::vector<uint8_t> junk(64, 0x5A);
        legacyaudio::MemoryByteReader junkReader(&junk[0], junk.size());
        legacyaudio::PcmFileReader junkParser;
        error.clear();
        CHECK(!junkParser.Open(junkReader, error));
        CHECK(Mentions(error, "container"));

        std::vector<uint8_t> tiny(4, 0);
        legacyaudio::MemoryByteReader tinyReader(&tiny[0], tiny.size());
        legacyaudio::PcmFileReader tinyParser;
        error.clear();
        CHECK(!tinyParser.Open(tinyReader, error));
    }
}

void TestAiffBigEndian() {
    std::vector<uint8_t> samples;
    const int32_t values[6] = {0, 1, -1, 32767, -32768, 4660};
    for (int i = 0; i < 6; ++i) {
        PutSample16(samples, values[i], false);
    }
    AiffSpec spec; // stereo 44.1k 16-bit AIFF: 3 frames
    const std::vector<uint8_t> aiff = BuildAiff(spec, samples);

    legacyaudio::MemoryByteReader reader(&aiff[0], aiff.size());
    legacyaudio::PcmFileReader parser;
    std::string error;
    CHECK(parser.Open(reader, error));
    CHECK(parser.Format().rateHz == 44100);
    CHECK(parser.Format().channels == 2);
    CHECK(parser.Format().bitsPerSample == 16);
    CHECK(!parser.Format().littleEndian);
    CHECK(parser.Format().frameCount == 3);
    CHECK(std::string(parser.Format().container) == "AIFF");

    int32_t decoded[6];
    CHECK(parser.ReadFrames(decoded, 3, error) == 3);
    for (int i = 0; i < 6; ++i) {
        CHECK(decoded[i] == values[i] * 256);
    }

    // 24-bit big-endian, and an SSND that carries the optional alignment skip.
    std::vector<uint8_t> wide;
    const int32_t wideValues[4] = {8388607, -8388608, -1, 1};
    for (int i = 0; i < 4; ++i) {
        PutSample24(wide, wideValues[i], false);
    }
    AiffSpec wideSpec;
    wideSpec.bits = 24;
    wideSpec.ssndSkip = 6;
    const std::vector<uint8_t> wideAiff = BuildAiff(wideSpec, wide);
    legacyaudio::MemoryByteReader wideReader(&wideAiff[0], wideAiff.size());
    legacyaudio::PcmFileReader wideParser;
    error.clear();
    CHECK(wideParser.Open(wideReader, error));
    CHECK(wideParser.Format().frameCount == 2);
    int32_t wideDecoded[4];
    CHECK(wideParser.ReadFrames(wideDecoded, 2, error) == 2);
    for (int i = 0; i < 4; ++i) {
        CHECK(wideDecoded[i] == wideValues[i]);
    }
}

void TestAifcFlavors() {
    std::vector<uint8_t> le;
    std::vector<uint8_t> be;
    const int32_t values[4] = {1000, -1000, 32767, -32768};
    for (int i = 0; i < 4; ++i) {
        PutSample16(le, values[i], true);
        PutSample16(be, values[i], false);
    }

    AiffSpec sowt;
    sowt.aifc = true;
    sowt.compression = "sowt";
    const std::vector<uint8_t> sowtFile = BuildAiff(sowt, le);
    legacyaudio::MemoryByteReader sowtReader(&sowtFile[0], sowtFile.size());
    legacyaudio::PcmFileReader sowtParser;
    std::string error;
    CHECK(sowtParser.Open(sowtReader, error));
    CHECK(sowtParser.Format().littleEndian); // 'sowt' is byte-swapped PCM
    CHECK(std::string(sowtParser.Format().container) == "AIFF-C");
    int32_t decoded[4];
    CHECK(sowtParser.ReadFrames(decoded, 2, error) == 2);
    for (int i = 0; i < 4; ++i) {
        CHECK(decoded[i] == values[i] * 256);
    }

    AiffSpec twos;
    twos.aifc = true;
    twos.compression = "twos";
    const std::vector<uint8_t> twosFile = BuildAiff(twos, be);
    legacyaudio::MemoryByteReader twosReader(&twosFile[0], twosFile.size());
    legacyaudio::PcmFileReader twosParser;
    error.clear();
    CHECK(twosParser.Open(twosReader, error));
    CHECK(!twosParser.Format().littleEndian);

    AiffSpec ima4;
    ima4.aifc = true;
    ima4.compression = "ima4";
    const std::vector<uint8_t> ima4File = BuildAiff(ima4, be);
    legacyaudio::MemoryByteReader ima4Reader(&ima4File[0], ima4File.size());
    legacyaudio::PcmFileReader ima4Parser;
    error.clear();
    CHECK(!ima4Parser.Open(ima4Reader, error));
    CHECK(Mentions(error, "ima4"));
}

void TestAiffTruncatedSound() {
    // COMM claims 100 frames, SSND carries 3: never read past what is there.
    std::vector<uint8_t> samples;
    for (int i = 0; i < 6; ++i) {
        PutSample16(samples, static_cast<int16_t>(i), false);
    }
    AiffSpec spec;
    spec.declaredFrames = 100;
    const std::vector<uint8_t> aiff = BuildAiff(spec, samples);

    legacyaudio::MemoryByteReader reader(&aiff[0], aiff.size());
    legacyaudio::PcmFileReader parser;
    std::string error;
    CHECK(parser.Open(reader, error));
    CHECK(parser.Format().frameCount == 3);
}

void TestFifoBasics() {
    legacyaudio::SampleFifo fifo;
    std::string error;
    CHECK(fifo.Configure(2, 1000, error));
    CHECK(fifo.CapacityFrames() == 1024); // rounded up to a power of two
    CHECK(fifo.WriteSpaceFrames() == 1024);
    CHECK(fifo.ReadableFrames() == 0);
    CHECK(!fifo.EndOfStream());
    CHECK(!fifo.Drained());

    std::vector<int32_t> in(2048);
    for (std::size_t i = 0; i < in.size(); ++i) {
        in[i] = static_cast<int32_t>(i);
    }
    CHECK(fifo.Push(&in[0], 100) == 100);
    CHECK(fifo.ReadableFrames() == 100);
    CHECK(fifo.WriteSpaceFrames() == 924);

    std::vector<int32_t> out(2048, -1);
    CHECK(fifo.Pop(&out[0], 40) == 40);
    for (int i = 0; i < 80; ++i) {
        CHECK(out[i] == i);
    }
    CHECK(fifo.ReadableFrames() == 60);

    // Overfill: Push takes what fits and reports it.
    CHECK(fifo.Push(&in[0], 1024) == 964);
    CHECK(fifo.WriteSpaceFrames() == 0);
    CHECK(fifo.Push(&in[0], 1) == 0);

    CHECK(fifo.PushedFrames() == 1064);
    CHECK(fifo.PoppedFrames() == 40);

    fifo.MarkEndOfStream();
    CHECK(fifo.EndOfStream());
    CHECK(!fifo.Drained()); // still 1024 frames to consume
    while (fifo.ReadableFrames() != 0) {
        (void)fifo.Pop(&out[0], 256);
    }
    CHECK(fifo.Drained());
}

void TestFifoWrapIntegrity() {
    // Odd chunk sizes over many laps: every frame must come out exactly once,
    // in order, across all the ring wraps.
    legacyaudio::SampleFifo fifo;
    std::string error;
    CHECK(fifo.Configure(2, 64, error));

    int32_t nextIn = 0;
    int32_t nextOut = 0;
    std::vector<int32_t> in(128);
    std::vector<int32_t> out(128);
    bool ok = true;
    for (int round = 0; round < 5000 && ok; ++round) {
        const uint32_t wantPush = static_cast<uint32_t>(1 + (round % 37));
        const uint32_t space = fifo.WriteSpaceFrames();
        const uint32_t push = (wantPush < space) ? wantPush : space;
        for (uint32_t f = 0; f < push; ++f) {
            in[f * 2 + 0] = nextIn;
            in[f * 2 + 1] = -nextIn;
            ++nextIn;
        }
        ok = ok && (fifo.Push(&in[0], push) == push);

        const uint32_t wantPop = static_cast<uint32_t>(1 + (round % 23));
        const uint32_t got = fifo.Pop(&out[0], wantPop);
        for (uint32_t f = 0; f < got; ++f) {
            ok = ok && (out[f * 2 + 0] == nextOut) && (out[f * 2 + 1] == -nextOut);
            ++nextOut;
        }
    }
    CHECK(ok);
    CHECK(nextOut > 20000); // the loop really did wrap the ring many times
    CHECK(fifo.PoppedFrames() == static_cast<uint32_t>(nextOut));
}

void TestFifoSourceAccounting() {
    legacyaudio::SampleFifo fifo;
    std::string error;
    CHECK(fifo.Configure(2, 16, error));
    legacyaudio::FifoSource source(fifo);
    CHECK(source.Channels() == 2);

    std::vector<int32_t> in(64, 7);
    CHECK(fifo.Push(&in[0], 8) == 8);

    int32_t out[64];
    CHECK(source.Pull(out, 8) == 8);
    CHECK(source.UnderrunFrames() == 0);

    // Starved before end-of-stream: an underrun, and one event for the run.
    CHECK(source.Pull(out, 8) == 0);
    CHECK(source.Pull(out, 8) == 0);
    CHECK(source.UnderrunFrames() == 16);
    CHECK(source.UnderrunEvents() == 1);

    // A served pull ends the run; the next starvation is a second event.
    CHECK(fifo.Push(&in[0], 4) == 4);
    CHECK(source.Pull(out, 4) == 4);
    CHECK(source.Pull(out, 8) == 0);
    CHECK(source.UnderrunEvents() == 2);
    CHECK(source.UnderrunFrames() == 24);

    // After end-of-stream the shortfall is tail, not fault.
    fifo.MarkEndOfStream();
    CHECK(source.Pull(out, 8) == 0);
    CHECK(source.TailFrames() == 8);
    CHECK(source.UnderrunFrames() == 24);
}

struct StressContext {
    legacyaudio::SampleFifo* fifo;
    uint32_t totalFrames;
};

void* StressProducer(void* raw) {
    StressContext* ctx = static_cast<StressContext*>(raw);
    std::vector<int32_t> chunk(2 * 256);
    uint32_t produced = 0;
    while (produced < ctx->totalFrames) {
        const uint32_t want = (ctx->totalFrames - produced < 256) ? ctx->totalFrames - produced
                                                                 : 256;
        for (uint32_t f = 0; f < want; ++f) {
            chunk[f * 2 + 0] = static_cast<int32_t>(produced + f);
            chunk[f * 2 + 1] = -static_cast<int32_t>(produced + f);
        }
        uint32_t offset = 0;
        while (offset < want) {
            const uint32_t pushed = ctx->fifo->Push(&chunk[offset * 2], want - offset);
            offset += pushed;
            if (pushed == 0) {
                sched_yield();
            }
        }
        produced += want;
    }
    ctx->fifo->MarkEndOfStream();
    return nullptr;
}

void TestFifoThreaded() {
    legacyaudio::SampleFifo fifo;
    std::string error;
    CHECK(fifo.Configure(2, 512, error));

    StressContext ctx;
    ctx.fifo = &fifo;
    ctx.totalFrames = 200000;

    pthread_t thread;
    CHECK(pthread_create(&thread, nullptr, &StressProducer, &ctx) == 0);

    std::vector<int32_t> out(2 * 128);
    uint32_t consumed = 0;
    bool ordered = true;
    while (!fifo.Drained()) {
        const uint32_t got = fifo.Pop(&out[0], 128);
        for (uint32_t f = 0; f < got; ++f) {
            ordered = ordered && out[f * 2 + 0] == static_cast<int32_t>(consumed + f) &&
                      out[f * 2 + 1] == -static_cast<int32_t>(consumed + f);
        }
        consumed += got;
        if (got == 0) {
            sched_yield();
        }
    }
    (void)pthread_join(thread, nullptr);
    CHECK(ordered);
    CHECK(consumed == ctx.totalFrames);
    CHECK(fifo.PoppedFrames() == ctx.totalFrames);
}

// ------------------------------------------------------- producer, on files

std::string WriteTempFile(const std::vector<uint8_t>& bytes) {
    char pathTemplate[] = "/tmp/legacyaudio_srctestXXXXXX";
    const int fd = mkstemp(pathTemplate);
    if (fd < 0) {
        return std::string();
    }
    const ssize_t written = write(fd, &bytes[0], bytes.size());
    close(fd);
    if (written != static_cast<ssize_t>(bytes.size())) {
        unlink(pathTemplate);
        return std::string();
    }
    return std::string(pathTemplate);
}

/// A 48 kHz stereo 16-bit WAV whose left channel counts up from `first`.
std::vector<uint8_t> RampWav(int32_t first, uint32_t frames, uint16_t channels = 2,
                             uint32_t rateHz = 48000) {
    std::vector<uint8_t> samples;
    for (uint32_t f = 0; f < frames; ++f) {
        for (uint16_t ch = 0; ch < channels; ++ch) {
            PutSample16(samples, static_cast<int16_t>(first + static_cast<int32_t>(f)), true);
        }
    }
    WavSpec spec;
    spec.channels = channels;
    spec.rateHz = rateHz;
    return BuildWav(spec, samples);
}

void TestProducerGapless() {
    // Two files back to back must arrive as one contiguous frame stream --
    // the whole point of the milestone's "album side plays gapless" bar.
    const std::string a = WriteTempFile(RampWav(0, 300));
    const std::string b = WriteTempFile(RampWav(300, 200));
    CHECK(!a.empty() && !b.empty());

    std::vector<std::string> files;
    files.push_back(a);
    files.push_back(b);

    legacyaudio::FileProducer producer;
    std::string error;
    CHECK(producer.Prepare(files, 48000, false, error));
    CHECK(producer.Entries().size() == 2);
    CHECK(producer.TotalFrames() == 500);

    legacyaudio::SampleFifo fifo;
    CHECK(fifo.Configure(2, 1024, error));
    legacyaudio::FifoSource source(fifo);
    CHECK(producer.Bind(fifo, 2, error));

    std::vector<int32_t> out(2 * 512);
    uint32_t consumed = 0;
    bool ordered = true;
    bool pumping = true;
    for (int round = 0; round < 100 && !fifo.Drained(); ++round) {
        if (pumping) {
            pumping = producer.PumpOnce();
        }
        const uint32_t got = source.Pull(&out[0], 128);
        for (uint32_t f = 0; f < got; ++f) {
            ordered = ordered && out[f * 2 + 0] == static_cast<int32_t>(consumed + f) * 256;
            ordered = ordered && out[f * 2 + 1] == out[f * 2 + 0];
        }
        consumed += got;
    }
    CHECK(ordered);
    CHECK(consumed == 500);
    CHECK(producer.Finished());
    CHECK(producer.FilesCompleted() == 2);
    CHECK(producer.FramesDecoded() == 500);
    CHECK(fifo.Drained());
    // Draining a finished playlist is tail, never an underrun.
    CHECK(source.UnderrunFrames() == 0);
    CHECK(producer.LastError().empty());

    unlink(a.c_str());
    unlink(b.c_str());
}

void TestProducerChannelMaps() {
    const std::string mono = WriteTempFile(RampWav(1, 4, 1));
    const std::string stereo = WriteTempFile(RampWav(1, 4, 2));
    const std::string quad = WriteTempFile(RampWav(1, 4, 4));
    CHECK(!mono.empty() && !stereo.empty() && !quad.empty());
    std::string error;

    {   // mono -> stereo device: the same sample on both channels
        std::vector<std::string> files(1, mono);
        legacyaudio::FileProducer producer;
        legacyaudio::SampleFifo fifo;
        CHECK(producer.Prepare(files, 48000, false, error));
        CHECK(fifo.Configure(2, 64, error));
        CHECK(producer.Bind(fifo, 2, error));
        (void)producer.PumpOnce();
        int32_t out[8];
        CHECK(fifo.Pop(out, 4) == 4);
        for (int f = 0; f < 4; ++f) {
            CHECK(out[f * 2 + 0] == (1 + f) * 256);
            CHECK(out[f * 2 + 1] == out[f * 2 + 0]);
        }
    }
    {   // stereo file -> 4-channel device: the extra channels are silent
        std::vector<std::string> files(1, stereo);
        legacyaudio::FileProducer producer;
        legacyaudio::SampleFifo fifo;
        CHECK(producer.Prepare(files, 48000, false, error));
        CHECK(fifo.Configure(4, 64, error));
        CHECK(producer.Bind(fifo, 4, error));
        (void)producer.PumpOnce();
        int32_t out[16];
        CHECK(fifo.Pop(out, 4) == 4);
        for (int f = 0; f < 4; ++f) {
            CHECK(out[f * 4 + 0] == (1 + f) * 256);
            CHECK(out[f * 4 + 1] == (1 + f) * 256);
            CHECK(out[f * 4 + 2] == 0);
            CHECK(out[f * 4 + 3] == 0);
        }
    }
    {   // 4-channel file -> stereo device: refused, no downmix
        std::vector<std::string> files(1, quad);
        legacyaudio::FileProducer producer;
        legacyaudio::SampleFifo fifo;
        CHECK(producer.Prepare(files, 48000, false, error));
        CHECK(fifo.Configure(2, 64, error));
        error.clear();
        CHECK(!producer.Bind(fifo, 2, error));
        CHECK(Mentions(error, "downmix"));
    }

    unlink(mono.c_str());
    unlink(stereo.c_str());
    unlink(quad.c_str());
}

void TestProducerRefusals() {
    const std::string wrongRate = WriteTempFile(RampWav(0, 16, 2, 44100));
    CHECK(!wrongRate.empty());
    std::string error;

    std::vector<std::string> files(1, wrongRate);
    legacyaudio::FileProducer producer;
    CHECK(!producer.Prepare(files, 48000, false, error));
    CHECK(Mentions(error, "resample"));
    CHECK(Mentions(error, "44100"));

    files.clear();
    files.push_back("/nonexistent/path/that/should/not/exist.wav");
    legacyaudio::FileProducer missing;
    error.clear();
    CHECK(!missing.Prepare(files, 48000, false, error));
    CHECK(Mentions(error, "cannot open"));

    legacyaudio::FileProducer empty;
    error.clear();
    CHECK(!empty.Prepare(std::vector<std::string>(), 48000, false, error));

    unlink(wrongRate.c_str());
}

void TestProducerLoopAndThread() {
    const std::string file = WriteTempFile(RampWav(0, 64));
    CHECK(!file.empty());
    std::vector<std::string> files(1, file);

    legacyaudio::FileProducer producer;
    legacyaudio::SampleFifo fifo;
    std::string error;
    CHECK(producer.Prepare(files, 48000, true, error)); // loop
    CHECK(fifo.Configure(2, 256, error));
    legacyaudio::FifoSource source(fifo);
    CHECK(producer.Bind(fifo, 2, error));
    CHECK(producer.StartThread(error));

    // Looping never ends: consume several times the file length and verify the
    // stream repeats seamlessly rather than stopping or stalling.
    std::vector<int32_t> out(2 * 32);
    uint32_t consumed = 0;
    bool ordered = true;
    int spins = 0;
    while (consumed < 640 && spins < 100000) {
        const uint32_t got = source.Pull(&out[0], 32);
        for (uint32_t f = 0; f < got; ++f) {
            const int32_t expected = static_cast<int32_t>((consumed + f) % 64) * 256;
            ordered = ordered && out[f * 2 + 0] == expected;
        }
        consumed += got;
        if (got == 0) {
            ++spins;
            sched_yield();
        }
    }
    producer.RequestStop();
    producer.Join();
    CHECK(ordered);
    CHECK(consumed >= 640);
    CHECK(!producer.Finished()); // a looping playlist never reaches the end
    CHECK(producer.LastError().empty());

    unlink(file.c_str());
}

} // namespace

int main() {
    TestExtended80();
    TestWav16();
    TestWav24();
    TestWavExtensible();
    TestWavRefusals();
    TestAiffBigEndian();
    TestAifcFlavors();
    TestAiffTruncatedSound();
    TestFifoBasics();
    TestFifoWrapIntegrity();
    TestFifoSourceAccounting();
    TestFifoThreaded();
    TestProducerGapless();
    TestProducerChannelMaps();
    TestProducerRefusals();
    TestProducerLoopAndThread();

    if (failures == 0) {
        std::printf("source_test: all checks passed\n");
        return 0;
    }
    std::printf("source_test: %d check(s) FAILED\n", failures);
    return 1;
}
