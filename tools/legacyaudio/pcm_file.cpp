// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 ASFireWire Project

#include "pcm_file.hpp"

#include <sys/types.h>

#include <cmath>
#include <cstring>

namespace legacyaudio {
namespace {

uint16_t LoadLE16(const uint8_t* p) {
    return static_cast<uint16_t>(static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8));
}

uint32_t LoadLE32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

uint16_t LoadBE16(const uint8_t* p) {
    return static_cast<uint16_t>((static_cast<uint32_t>(p[0]) << 8) | static_cast<uint32_t>(p[1]));
}

uint32_t LoadBE32(const uint8_t* p) {
    return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) | static_cast<uint32_t>(p[3]);
}

bool FourCC(const uint8_t* p, const char* tag) { return std::memcmp(p, tag, 4) == 0; }

/// Walks the chunk list of a RIFF or IFF/AIFF container. Both formats use the
/// same {4-byte id, 4-byte size, payload, pad to even} shape and differ only in
/// the size field's byte order.
class ChunkWalker {
  public:
    ChunkWalker(ByteReader& reader, uint64_t start, uint64_t end, bool bigEndian)
        : reader_(reader), offset_(start), end_(end), bigEndian_(bigEndian) {}

    /// Returns false at the end of the list or on a malformed/truncated chunk
    /// header, which is treated as the end (players stop; they do not guess).
    bool Next(uint8_t idOut[4], uint64_t& payloadOffset, uint64_t& payloadSize) {
        uint8_t header[8];
        if (offset_ + 8 > end_ || !reader_.ReadAt(offset_, header, 8)) {
            return false;
        }
        const uint64_t size = bigEndian_ ? LoadBE32(header + 4) : LoadLE32(header + 4);
        payloadOffset = offset_ + 8;
        payloadSize = size;
        if (payloadOffset + size > end_) {
            // Truncated final chunk: hand back what the file actually holds so
            // a clipped download still plays up to its real end.
            payloadSize = (payloadOffset >= end_) ? 0 : (end_ - payloadOffset);
        }
        std::memcpy(idOut, header, 4);
        offset_ = payloadOffset + size + (size & 1u);
        return true;
    }

  private:
    ByteReader& reader_;
    uint64_t offset_;
    uint64_t end_;
    bool bigEndian_;
};

} // namespace

double DecodeExtended80(const uint8_t* bytes) {
    const uint32_t signExponent = LoadBE16(bytes);
    const int exponent = static_cast<int>(signExponent & 0x7FFFu);
    uint64_t mantissa = 0;
    for (int i = 2; i < 10; ++i) {
        mantissa = (mantissa << 8) | static_cast<uint64_t>(bytes[i]);
    }
    if (exponent == 0x7FFF) {
        return 0.0; // Inf/NaN: no plausible sample rate
    }
    if (exponent == 0 && mantissa == 0) {
        return 0.0;
    }
    // The 80-bit format carries the integer bit explicitly, so the value is
    // mantissa * 2^(exponent - 16383 - 63) with no implicit leading one.
    double value = std::ldexp(static_cast<double>(mantissa), exponent - 16383 - 63);
    if ((signExponent & 0x8000u) != 0) {
        value = -value;
    }
    return value;
}

// ---------------------------------------------------------------- ByteReader

ByteReader::~ByteReader() {}

FileByteReader::FileByteReader() : file_(nullptr), size_(0) {}

FileByteReader::~FileByteReader() { Close(); }

bool FileByteReader::Open(const std::string& path, std::string& error) {
    Close();
    file_ = std::fopen(path.c_str(), "rb");
    if (file_ == nullptr) {
        error = "cannot open file";
        return false;
    }
    if (fseeko(file_, 0, SEEK_END) != 0) {
        error = "cannot seek to end of file";
        Close();
        return false;
    }
    const off_t end = ftello(file_);
    if (end < 0) {
        error = "cannot determine file size";
        Close();
        return false;
    }
    size_ = static_cast<uint64_t>(end);
    return true;
}

void FileByteReader::Close() {
    if (file_ != nullptr) {
        std::fclose(file_);
        file_ = nullptr;
    }
    size_ = 0;
}

bool FileByteReader::ReadAt(uint64_t offset, void* dest, uint32_t bytes) {
    if (file_ == nullptr || offset + bytes > size_) {
        return false;
    }
    if (fseeko(file_, static_cast<off_t>(offset), SEEK_SET) != 0) {
        return false;
    }
    return std::fread(dest, 1, bytes, file_) == bytes;
}

MemoryByteReader::MemoryByteReader(const uint8_t* data, uint64_t size) : data_(data), size_(size) {}

bool MemoryByteReader::ReadAt(uint64_t offset, void* dest, uint32_t bytes) {
    if (data_ == nullptr || offset + bytes > size_) {
        return false;
    }
    std::memcpy(dest, data_ + offset, bytes);
    return true;
}

// ------------------------------------------------------------- PcmFileReader

PcmFileReader::PcmFileReader()
    : reader_(nullptr), dataOffset_(0), framePos_(0), frameBytes_(0) {}

bool PcmFileReader::Open(ByteReader& reader, std::string& error) {
    reader_ = nullptr;
    format_ = PcmFormat();
    dataOffset_ = 0;
    framePos_ = 0;
    frameBytes_ = 0;

    uint8_t header[12];
    if (reader.Size() < 12 || !reader.ReadAt(0, header, 12)) {
        error = "too short to be an audio file";
        return false;
    }

    reader_ = &reader;
    if (FourCC(header, "RIFF") && FourCC(header + 8, "WAVE")) {
        if (!ParseWav(error)) {
            reader_ = nullptr;
            return false;
        }
    } else if (FourCC(header, "FORM") &&
               (FourCC(header + 8, "AIFF") || FourCC(header + 8, "AIFC"))) {
        if (!ParseAiff(FourCC(header + 8, "AIFC"), error)) {
            reader_ = nullptr;
            return false;
        }
    } else if (FourCC(header, "RF64")) {
        error = "RF64 is not supported (M2.6 reads WAV and AIFF/AIFF-C)";
        reader_ = nullptr;
        return false;
    } else {
        error = "unrecognised container (expected RIFF/WAVE or FORM/AIFF)";
        reader_ = nullptr;
        return false;
    }

    frameBytes_ = (format_.bitsPerSample / 8u) * format_.channels;
    if (frameBytes_ == 0) {
        error = "degenerate frame size";
        reader_ = nullptr;
        return false;
    }
    return true;
}

bool PcmFileReader::ParseWav(std::string& error) {
    uint8_t riff[8];
    if (!reader_->ReadAt(0, riff, 8)) {
        error = "truncated RIFF header";
        return false;
    }
    const uint64_t declaredEnd = 8ull + LoadLE32(riff + 4);
    const uint64_t end = (declaredEnd < reader_->Size()) ? declaredEnd : reader_->Size();

    bool haveFormat = false;
    uint64_t dataOffset = 0;
    uint64_t dataBytes = 0;
    bool haveData = false;

    ChunkWalker walker(*reader_, 12, end, false);
    uint8_t id[4];
    uint64_t payloadOffset = 0;
    uint64_t payloadSize = 0;
    while (walker.Next(id, payloadOffset, payloadSize)) {
        if (FourCC(id, "fmt ")) {
            uint8_t fmt[40];
            std::memset(fmt, 0, sizeof(fmt));
            const uint32_t want =
                (payloadSize < sizeof(fmt)) ? static_cast<uint32_t>(payloadSize) : sizeof(fmt);
            if (want < 16 || !reader_->ReadAt(payloadOffset, fmt, want)) {
                error = "truncated 'fmt ' chunk";
                return false;
            }
            uint16_t formatTag = LoadLE16(fmt + 0);
            format_.channels = LoadLE16(fmt + 2);
            format_.rateHz = LoadLE32(fmt + 4);
            format_.bitsPerSample = LoadLE16(fmt + 14);
            if (formatTag == 0xFFFE) {
                // WAVE_FORMAT_EXTENSIBLE: the real format is the first four
                // bytes of the SubFormat GUID (0x00000001 = PCM), at +24.
                if (want < 40) {
                    error = "WAVE_FORMAT_EXTENSIBLE without a SubFormat GUID";
                    return false;
                }
                const uint32_t subFormat = LoadLE32(fmt + 24);
                if (subFormat != 1) {
                    error = subFormat == 3 ? "IEEE-float WAV is not supported (M2.6 reads "
                                             "16/24-bit integer PCM)"
                                           : "WAVE_FORMAT_EXTENSIBLE SubFormat is not PCM";
                    return false;
                }
                formatTag = 1;
            }
            if (formatTag != 1) {
                if (formatTag == 3) {
                    error = "IEEE-float WAV is not supported (M2.6 reads 16/24-bit integer PCM)";
                } else {
                    char buf[80];
                    std::snprintf(buf, sizeof(buf), "unsupported WAV format tag 0x%04x",
                                  static_cast<unsigned>(formatTag));
                    error = buf;
                }
                return false;
            }
            format_.littleEndian = true;
            format_.container = "WAV";
            haveFormat = true;
        } else if (FourCC(id, "data")) {
            dataOffset = payloadOffset;
            dataBytes = payloadSize;
            haveData = true;
        }
    }

    if (!haveFormat) {
        error = "no 'fmt ' chunk";
        return false;
    }
    if (!haveData) {
        error = "no 'data' chunk";
        return false;
    }
    if (format_.bitsPerSample != 16 && format_.bitsPerSample != 24) {
        char buf[96];
        std::snprintf(buf, sizeof(buf),
                      "%u-bit WAV is not supported (M2.6 reads 16- and 24-bit PCM)",
                      static_cast<unsigned>(format_.bitsPerSample));
        error = buf;
        return false;
    }
    if (format_.channels == 0 || format_.channels > 32) {
        error = "implausible WAV channel count";
        return false;
    }
    if (format_.rateHz == 0) {
        error = "WAV declares a zero sample rate";
        return false;
    }

    dataOffset_ = dataOffset;
    format_.frameCount = dataBytes / ((format_.bitsPerSample / 8u) * format_.channels);
    return true;
}

bool PcmFileReader::ParseAiff(bool isAifc, std::string& error) {
    uint8_t form[8];
    if (!reader_->ReadAt(0, form, 8)) {
        error = "truncated FORM header";
        return false;
    }
    const uint64_t declaredEnd = 8ull + LoadBE32(form + 4);
    const uint64_t end = (declaredEnd < reader_->Size()) ? declaredEnd : reader_->Size();

    bool haveCommon = false;
    bool haveSound = false;
    uint64_t declaredFrames = 0;
    uint64_t soundOffset = 0;
    uint64_t soundBytes = 0;

    ChunkWalker walker(*reader_, 12, end, true);
    uint8_t id[4];
    uint64_t payloadOffset = 0;
    uint64_t payloadSize = 0;
    while (walker.Next(id, payloadOffset, payloadSize)) {
        if (FourCC(id, "COMM")) {
            uint8_t comm[22];
            std::memset(comm, 0, sizeof(comm));
            const uint32_t want =
                (payloadSize < sizeof(comm)) ? static_cast<uint32_t>(payloadSize) : sizeof(comm);
            const uint32_t need = isAifc ? 22u : 18u;
            if (want < need || !reader_->ReadAt(payloadOffset, comm, want)) {
                error = "truncated 'COMM' chunk";
                return false;
            }
            format_.channels = LoadBE16(comm + 0);
            declaredFrames = LoadBE32(comm + 2);
            format_.bitsPerSample = LoadBE16(comm + 6);
            const double rate = DecodeExtended80(comm + 8);
            format_.rateHz = static_cast<uint32_t>(rate + 0.5);
            format_.littleEndian = false;
            format_.container = isAifc ? "AIFF-C" : "AIFF";
            if (isAifc) {
                // AIFF-C names its encoding; only the uncompressed ones are in
                // scope. 'sowt' is byte-swapped PCM -- the flavor macOS writes.
                if (FourCC(comm + 18, "sowt")) {
                    format_.littleEndian = true;
                } else if (!FourCC(comm + 18, "NONE") && !FourCC(comm + 18, "twos")) {
                    char buf[96];
                    std::snprintf(buf, sizeof(buf),
                                  "AIFF-C compression '%c%c%c%c' is not supported (M2.6 reads "
                                  "NONE/twos/sowt)",
                                  comm[18], comm[19], comm[20], comm[21]);
                    error = buf;
                    return false;
                }
            }
            haveCommon = true;
        } else if (FourCC(id, "SSND")) {
            uint8_t ssnd[8];
            if (payloadSize < 8 || !reader_->ReadAt(payloadOffset, ssnd, 8)) {
                error = "truncated 'SSND' chunk";
                return false;
            }
            // SSND's own offset field skips a block-alignment pad before the
            // first frame (AIFF-1.3); blockSize is irrelevant for reading.
            const uint64_t skip = LoadBE32(ssnd + 0);
            if (8 + skip >= payloadSize) {
                error = "'SSND' offset skips past the end of the chunk";
                return false;
            }
            soundOffset = payloadOffset + 8 + skip;
            soundBytes = payloadSize - 8 - skip;
            haveSound = true;
        }
    }

    if (!haveCommon) {
        error = "no 'COMM' chunk";
        return false;
    }
    if (!haveSound) {
        error = "no 'SSND' chunk";
        return false;
    }
    if (format_.bitsPerSample != 16 && format_.bitsPerSample != 24) {
        char buf[96];
        std::snprintf(buf, sizeof(buf),
                      "%u-bit AIFF is not supported (M2.6 reads 16- and 24-bit PCM)",
                      static_cast<unsigned>(format_.bitsPerSample));
        error = buf;
        return false;
    }
    if (format_.channels == 0 || format_.channels > 32) {
        error = "implausible AIFF channel count";
        return false;
    }
    if (format_.rateHz == 0) {
        error = "AIFF declares an unusable sample rate";
        return false;
    }

    dataOffset_ = soundOffset;
    const uint64_t framesPresent = soundBytes / ((format_.bitsPerSample / 8u) * format_.channels);
    // COMM is authoritative, but a truncated SSND must not be read past.
    format_.frameCount = (declaredFrames < framesPresent) ? declaredFrames : framesPresent;
    return true;
}

uint32_t PcmFileReader::ReadFrames(int32_t* dest, uint32_t frames, std::string& error) {
    if (reader_ == nullptr || frames == 0) {
        return 0;
    }
    const uint64_t remaining = FramesRemaining();
    if (remaining == 0) {
        return 0;
    }
    if (static_cast<uint64_t>(frames) > remaining) {
        frames = static_cast<uint32_t>(remaining);
    }
    // Keep one staging read inside uint32 byte arithmetic on 32-bit hosts.
    const uint32_t maxFrames = 0x00100000u / frameBytes_;
    if (maxFrames != 0 && frames > maxFrames) {
        frames = maxFrames;
    }

    const uint32_t bytes = frames * frameBytes_;
    if (raw_.size() < bytes) {
        raw_.resize(bytes);
    }
    if (!reader_->ReadAt(dataOffset_ + framePos_ * frameBytes_, &raw_[0], bytes)) {
        error = "read error in the sample data";
        return 0;
    }

    const uint8_t* src = &raw_[0];
    const uint32_t samples = frames * format_.channels;
    if (format_.bitsPerSample == 16) {
        if (format_.littleEndian) {
            for (uint32_t i = 0; i < samples; ++i, src += 2) {
                const int32_t value =
                    static_cast<int16_t>(static_cast<uint16_t>(src[0]) |
                                         (static_cast<uint16_t>(src[1]) << 8));
                dest[i] = value << 8; // 16-bit sample -> 24-bit seam convention
            }
        } else {
            for (uint32_t i = 0; i < samples; ++i, src += 2) {
                const int32_t value =
                    static_cast<int16_t>((static_cast<uint16_t>(src[0]) << 8) |
                                         static_cast<uint16_t>(src[1]));
                dest[i] = value << 8;
            }
        }
    } else {
        if (format_.littleEndian) {
            for (uint32_t i = 0; i < samples; ++i, src += 3) {
                int32_t value = static_cast<int32_t>(static_cast<uint32_t>(src[0]) |
                                                     (static_cast<uint32_t>(src[1]) << 8) |
                                                     (static_cast<uint32_t>(src[2]) << 16));
                if ((value & 0x00800000) != 0) {
                    value -= 0x01000000;
                }
                dest[i] = value;
            }
        } else {
            for (uint32_t i = 0; i < samples; ++i, src += 3) {
                int32_t value = static_cast<int32_t>((static_cast<uint32_t>(src[0]) << 16) |
                                                     (static_cast<uint32_t>(src[1]) << 8) |
                                                     static_cast<uint32_t>(src[2]));
                if ((value & 0x00800000) != 0) {
                    value -= 0x01000000;
                }
                dest[i] = value;
            }
        }
    }

    framePos_ += frames;
    return frames;
}

} // namespace legacyaudio
