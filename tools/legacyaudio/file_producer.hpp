// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 ASFireWire Project
//
// file_producer.hpp -- the non-RT half of the M2.6 producer seam
// (BUILD_PLAN.md "M2.6 plan", decisions 5-6, 10). Owns the playlist, the
// decoding, the channel mapping and the only thread in this tool that is
// allowed to touch a filesystem or an allocator; the RT filler never sees any
// of it, only SampleFifo.
//
// PumpOnce() is public and thread-free on purpose: the host checks drive the
// entire producer through it deterministically, so `make check` covers the
// real code path instead of a test double, and nothing about the coverage
// depends on thread timing.

#ifndef ASFW_LEGACYAUDIO_FILE_PRODUCER_HPP
#define ASFW_LEGACYAUDIO_FILE_PRODUCER_HPP

#include "pcm_file.hpp"
#include "sample_fifo.hpp"

#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

namespace legacyaudio {

struct PlaylistEntry {
    std::string path;
    PcmFormat format;
};

class FileProducer {
  public:
    FileProducer();
    ~FileProducer();

    /// Opens and validates every file up front -- before the caller opens the
    /// bus, so a typo'd path or an out-of-rate file never costs an OWNER claim
    /// on the device. Each file must be a supported container (pcm_file.hpp)
    /// AND carry exactly `sessionRateHz`: this tool does not resample.
    [[nodiscard]] bool Prepare(const std::vector<std::string>& files, uint32_t sessionRateHz,
                               bool loop, std::string& error);

    [[nodiscard]] const std::vector<PlaylistEntry>& Entries() const { return entries_; }
    /// Total frames across the playlist (one pass, ignoring --loop).
    [[nodiscard]] uint64_t TotalFrames() const { return totalFrames_; }

    /// Binds the output FIFO and the device's PCM channel count, validating
    /// the channel mapping for every entry (decision 6: no downmix).
    [[nodiscard]] bool Bind(SampleFifo& fifo, uint32_t deviceChannels, std::string& error);

    /// One decode step: tops the FIFO up as far as it will go. Returns false
    /// once the playlist is exhausted, at which point end-of-stream has been
    /// marked on the FIFO. Decode errors also end the stream (see LastError()).
    bool PumpOnce();

    /// Runs PumpOnce() on its own thread until exhaustion or RequestStop().
    [[nodiscard]] bool StartThread(std::string& error);
    void RequestStop();
    void Join();

    [[nodiscard]] uint32_t FramesDecoded() const;
    [[nodiscard]] uint32_t FilesCompleted() const;
    [[nodiscard]] bool Finished() const;
    /// Empty unless a decode error ended the stream. Read after Join().
    [[nodiscard]] const std::string& LastError() const { return lastError_; }

  private:
    FileProducer(const FileProducer&);
    FileProducer& operator=(const FileProducer&);

    /// Ensures a readable current file, advancing (and looping) as needed.
    bool EnsureOpenFile();
    void MapFrames(const int32_t* src, uint32_t frames, uint32_t fileChannels);
    static void* Trampoline(void* self);
    void RunThread();

    std::vector<PlaylistEntry> entries_;
    uint64_t totalFrames_;
    uint32_t rateHz_;
    bool loop_;

    SampleFifo* fifo_;
    uint32_t deviceChannels_;

    FileByteReader byteReader_;
    PcmFileReader fileReader_;
    std::size_t entryIndex_;
    bool fileOpen_;

    std::vector<int32_t> decodeBuffer_; ///< file-channel interleaved
    std::vector<int32_t> mapBuffer_;    ///< device-channel interleaved

    std::atomic<uint32_t> framesDecoded_;
    std::atomic<uint32_t> filesCompleted_;
    std::atomic<uint32_t> finished_;
    std::atomic<uint32_t> stopRequested_;
    std::string lastError_;

    bool threadStarted_;
    // pthread_t as opaque storage so this header pulls in no pthread.h --
    // the rt_thread.hpp idiom; the .cpp asserts the size.
    unsigned char threadStorage_[sizeof(void*) * 2];
};

} // namespace legacyaudio

#endif // ASFW_LEGACYAUDIO_FILE_PRODUCER_HPP
