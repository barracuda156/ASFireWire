// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 ASFireWire Project
//
// pcm_file.hpp -- WAV/AIFF reading for tools/legacyaudio (BUILD_PLAN.md
// "M2.6 plan", decisions 1-2). Platform-free: no frameworks, no DriverKit, no
// endianness assumptions (every field is assembled byte-wise, so the same
// source decodes correctly on PPC and x86_64), so `make check` can exercise
// it on any host.
//
// Deliberately narrow, because everything it refuses is something that would
// otherwise reach the wire wrong:
//
//   WAV    PCM 16/24-bit little-endian, WAVE_FORMAT_PCM or WAVE_FORMAT_
//          EXTENSIBLE with the PCM SubFormat GUID.
//   AIFF   16/24-bit big-endian.
//   AIFF-C compression NONE/twos (big-endian) or sowt (little-endian, the
//          usual macOS flavor).
//
// No float, no 8/32-bit, no compressed flavors, no RF64 -- each is refused by
// name. No resampling and no downmixing anywhere in this tool: rate and
// channel-count policy live in file_producer.

#ifndef ASFW_LEGACYAUDIO_PCM_FILE_HPP
#define ASFW_LEGACYAUDIO_PCM_FILE_HPP

#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

namespace legacyaudio {

struct PcmFormat {
    uint32_t rateHz{0};
    uint32_t channels{0};
    uint32_t bitsPerSample{0}; ///< 16 or 24
    bool littleEndian{true};
    uint64_t frameCount{0};      ///< frames actually present in the file
    const char* container{"?"};  ///< "WAV", "AIFF" or "AIFF-C"
};

/// Random-access byte source. Two implementations: a real file, and a memory
/// block so the host checks can feed byte-exact containers without touching a
/// filesystem.
class ByteReader {
  public:
    virtual ~ByteReader();
    /// All-or-nothing: false on short read or I/O error.
    [[nodiscard]] virtual bool ReadAt(uint64_t offset, void* dest, uint32_t bytes) = 0;
    [[nodiscard]] virtual uint64_t Size() const = 0;
};

class FileByteReader : public ByteReader {
  public:
    FileByteReader();
    ~FileByteReader() override;

    [[nodiscard]] bool Open(const std::string& path, std::string& error);
    void Close();

    [[nodiscard]] bool ReadAt(uint64_t offset, void* dest, uint32_t bytes) override;
    [[nodiscard]] uint64_t Size() const override { return size_; }

  private:
    FileByteReader(const FileByteReader&);
    FileByteReader& operator=(const FileByteReader&);

    std::FILE* file_;
    uint64_t size_;
};

class MemoryByteReader : public ByteReader {
  public:
    MemoryByteReader(const uint8_t* data, uint64_t size);

    [[nodiscard]] bool ReadAt(uint64_t offset, void* dest, uint32_t bytes) override;
    [[nodiscard]] uint64_t Size() const override { return size_; }

  private:
    const uint8_t* data_;
    uint64_t size_;
};

/// Parses a container's headers, then decodes frames on demand into the seam's
/// convention (24-bit signed right-justified in int32, interleaved at the
/// FILE's channel count -- channel mapping is the producer's job).
///
/// Decoding allocates a staging buffer on demand, so it belongs on the
/// producer thread, never on the RT path.
class PcmFileReader {
  public:
    PcmFileReader();

    /// Parses headers. `reader` must outlive this object. On failure `error`
    /// names the reason without the file path (callers prefix that).
    [[nodiscard]] bool Open(ByteReader& reader, std::string& error);

    [[nodiscard]] const PcmFormat& Format() const { return format_; }
    [[nodiscard]] bool IsOpen() const { return reader_ != nullptr; }

    /// Decode up to `frames` frames; returns how many were decoded (0 at end
    /// of file, or on a read error, which also sets `error`). `dest` holds
    /// frames * Format().channels int32s.
    uint32_t ReadFrames(int32_t* dest, uint32_t frames, std::string& error);

    [[nodiscard]] bool AtEnd() const { return framePos_ >= format_.frameCount; }
    [[nodiscard]] uint64_t FramesRemaining() const { return format_.frameCount - framePos_; }
    void Rewind() { framePos_ = 0; }

  private:
    [[nodiscard]] bool ParseWav(std::string& error);
    [[nodiscard]] bool ParseAiff(bool isAifc, std::string& error);

    ByteReader* reader_;
    PcmFormat format_;
    uint64_t dataOffset_;
    uint64_t framePos_;
    uint32_t frameBytes_;
    std::vector<uint8_t> raw_;
};

/// Decodes an 80-bit IEEE 754 extended value (AIFF COMM's sample rate field).
/// Exposed for the host checks; returns 0.0 for NaN/Inf encodings.
[[nodiscard]] double DecodeExtended80(const uint8_t* bytes);

} // namespace legacyaudio

#endif // ASFW_LEGACYAUDIO_PCM_FILE_HPP
