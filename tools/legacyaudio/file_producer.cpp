// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 ASFireWire Project

#include "file_producer.hpp"

#include <pthread.h>
#include <time.h>

#include <cstdio>
#include <cstring>

namespace legacyaudio {
namespace {

/// Frames decoded per read. 4096 frames is ~85 ms at 48 kHz -- large enough
/// that the producer wakes rarely, small enough that a full FIFO is never
/// blocked behind one oversized read.
const uint32_t kChunkFrames = 4096;

/// Producer nap between top-ups. Two orders of magnitude below the FIFO depth,
/// so a late wake is invisible to the RT side.
const long kNapNanos = 2 * 1000 * 1000;

void Nap() {
    struct timespec ts;
    ts.tv_sec = 0;
    ts.tv_nsec = kNapNanos;
    (void)nanosleep(&ts, nullptr);
}

} // namespace

FileProducer::FileProducer()
    : totalFrames_(0), rateHz_(0), loop_(false), fifo_(nullptr), deviceChannels_(0),
      entryIndex_(0), fileOpen_(false), framesDecoded_(0), filesCompleted_(0), finished_(0),
      stopRequested_(0), threadStarted_(false) {
    std::memset(threadStorage_, 0, sizeof(threadStorage_));
}

FileProducer::~FileProducer() {
    RequestStop();
    Join();
}

bool FileProducer::Prepare(const std::vector<std::string>& files, uint32_t sessionRateHz,
                           bool loop, std::string& error) {
    entries_.clear();
    totalFrames_ = 0;
    rateHz_ = sessionRateHz;
    loop_ = loop;

    if (files.empty()) {
        error = "empty playlist";
        return false;
    }

    for (std::size_t i = 0; i < files.size(); ++i) {
        FileByteReader reader;
        std::string why;
        if (!reader.Open(files[i], why)) {
            error = files[i] + ": " + why;
            return false;
        }
        PcmFileReader parser;
        if (!parser.Open(reader, why)) {
            error = files[i] + ": " + why;
            return false;
        }
        const PcmFormat& format = parser.Format();
        if (format.rateHz != sessionRateHz) {
            char buf[128];
            std::snprintf(buf, sizeof(buf),
                          ": file is %u Hz but the session is %u Hz -- this tool does not "
                          "resample (use --rate %u)",
                          static_cast<unsigned>(format.rateHz),
                          static_cast<unsigned>(sessionRateHz),
                          static_cast<unsigned>(format.rateHz));
            error = files[i] + buf;
            return false;
        }
        if (format.frameCount == 0) {
            error = files[i] + ": contains no audio frames";
            return false;
        }
        PlaylistEntry entry;
        entry.path = files[i];
        entry.format = format;
        entries_.push_back(entry);
        totalFrames_ += format.frameCount;
    }
    return true;
}

bool FileProducer::Bind(SampleFifo& fifo, uint32_t deviceChannels, std::string& error) {
    if (entries_.empty()) {
        error = "playlist was not prepared";
        return false;
    }
    if (deviceChannels == 0 || fifo.Channels() != deviceChannels) {
        error = "FIFO width does not match the device's PCM channel count";
        return false;
    }
    for (std::size_t i = 0; i < entries_.size(); ++i) {
        const uint32_t fileChannels = entries_[i].format.channels;
        if (fileChannels > deviceChannels) {
            char buf[128];
            std::snprintf(buf, sizeof(buf),
                          ": file has %u channels but the device takes %u -- this tool does "
                          "not downmix",
                          static_cast<unsigned>(fileChannels),
                          static_cast<unsigned>(deviceChannels));
            error = entries_[i].path + buf;
            return false;
        }
    }

    fifo_ = &fifo;
    deviceChannels_ = deviceChannels;
    entryIndex_ = 0;
    fileOpen_ = false;
    framesDecoded_.store(0, std::memory_order_relaxed);
    filesCompleted_.store(0, std::memory_order_relaxed);
    finished_.store(0, std::memory_order_relaxed);
    lastError_.clear();

    uint32_t widestFile = 1;
    for (std::size_t i = 0; i < entries_.size(); ++i) {
        if (entries_[i].format.channels > widestFile) {
            widestFile = entries_[i].format.channels;
        }
    }
    // Both staging buffers are sized once, here: PumpOnce() must not allocate
    // while the stream runs, or a late decode would show up as an underrun.
    decodeBuffer_.assign(static_cast<std::size_t>(kChunkFrames) * widestFile, 0);
    mapBuffer_.assign(static_cast<std::size_t>(kChunkFrames) * deviceChannels_, 0);
    return true;
}

bool FileProducer::EnsureOpenFile() {
    for (;;) {
        if (fileOpen_ && !fileReader_.AtEnd()) {
            return true;
        }
        if (fileOpen_) {
            fileOpen_ = false;
            byteReader_.Close();
            filesCompleted_.store(filesCompleted_.load(std::memory_order_relaxed) + 1,
                                  std::memory_order_relaxed);
            ++entryIndex_;
        }
        if (entryIndex_ >= entries_.size()) {
            if (!loop_) {
                return false;
            }
            entryIndex_ = 0;
        }
        std::string why;
        if (!byteReader_.Open(entries_[entryIndex_].path, why) ||
            !fileReader_.Open(byteReader_, why)) {
            lastError_ = entries_[entryIndex_].path + ": " + why;
            return false;
        }
        fileOpen_ = true;
        // A file that parsed at Prepare() time cannot be empty here unless it
        // changed underneath us; treat that as end of playlist rather than
        // spinning on a zero-length source.
        if (fileReader_.AtEnd()) {
            lastError_ = entries_[entryIndex_].path + ": file became empty while queued";
            return false;
        }
    }
}

void FileProducer::MapFrames(const int32_t* src, uint32_t frames, uint32_t fileChannels) {
    int32_t* dest = &mapBuffer_[0];
    if (fileChannels == deviceChannels_) {
        std::memcpy(dest, src,
                    static_cast<std::size_t>(frames) * deviceChannels_ * sizeof(int32_t));
        return;
    }
    if (fileChannels == 1) {
        // Mono plays on every device channel -- a mono file on a stereo pair
        // should be audible on both, not just the left.
        for (uint32_t frame = 0; frame < frames; ++frame) {
            const int32_t sample = src[frame];
            for (uint32_t ch = 0; ch < deviceChannels_; ++ch) {
                *dest++ = sample;
            }
        }
        return;
    }
    // Fewer file channels than the device has: the first N carry audio, the
    // remainder are silent (Bind() already refused the other direction).
    for (uint32_t frame = 0; frame < frames; ++frame) {
        const int32_t* frameSrc = src + static_cast<std::size_t>(frame) * fileChannels;
        for (uint32_t ch = 0; ch < deviceChannels_; ++ch) {
            *dest++ = (ch < fileChannels) ? frameSrc[ch] : 0;
        }
    }
}

bool FileProducer::PumpOnce() {
    if (fifo_ == nullptr || finished_.load(std::memory_order_relaxed) != 0) {
        return false;
    }

    for (;;) {
        const uint32_t space = fifo_->WriteSpaceFrames();
        if (space == 0) {
            return true; // FIFO full: nothing to do until the RT side consumes
        }
        uint32_t want = (space < kChunkFrames) ? space : kChunkFrames;

        if (!EnsureOpenFile()) {
            fifo_->MarkEndOfStream();
            finished_.store(1, std::memory_order_relaxed);
            return false;
        }

        const uint32_t fileChannels = fileReader_.Format().channels;
        std::string why;
        const uint32_t got = fileReader_.ReadFrames(&decodeBuffer_[0], want, why);
        if (got == 0) {
            if (!why.empty()) {
                lastError_ = entries_[entryIndex_].path + ": " + why;
                fifo_->MarkEndOfStream();
                finished_.store(1, std::memory_order_relaxed);
                return false;
            }
            continue; // end of this file; EnsureOpenFile() advances next round
        }

        MapFrames(&decodeBuffer_[0], got, fileChannels);
        const uint32_t pushed = fifo_->Push(&mapBuffer_[0], got);
        framesDecoded_.store(framesDecoded_.load(std::memory_order_relaxed) + pushed,
                             std::memory_order_relaxed);
        if (pushed != got) {
            // Cannot happen: `want` was clamped to WriteSpaceFrames() and this
            // is the only producer. Losing frames silently would be a click, so
            // say so rather than trust the invariant.
            lastError_ = "sample FIFO refused frames it had space for";
            fifo_->MarkEndOfStream();
            finished_.store(1, std::memory_order_relaxed);
            return false;
        }
    }
}

void* FileProducer::Trampoline(void* self) {
    static_cast<FileProducer*>(self)->RunThread();
    return nullptr;
}

void FileProducer::RunThread() {
    while (stopRequested_.load(std::memory_order_relaxed) == 0) {
        if (!PumpOnce()) {
            break;
        }
        Nap();
    }
}

bool FileProducer::StartThread(std::string& error) {
    if (fifo_ == nullptr) {
        error = "producer was not bound to a FIFO";
        return false;
    }
    if (threadStarted_) {
        error = "producer thread already running";
        return false;
    }
    // Fill the FIFO before the stream needs it: the first pull must not be an
    // underrun just because the thread had not been scheduled yet.
    (void)PumpOnce();

    static_assert(sizeof(pthread_t) <= sizeof(void*) * 2, "pthread_t does not fit the storage");
    stopRequested_.store(0, std::memory_order_relaxed);
    pthread_t* thread = reinterpret_cast<pthread_t*>(threadStorage_);
    if (pthread_create(thread, nullptr, &FileProducer::Trampoline, this) != 0) {
        error = "pthread_create failed for the decoding thread";
        return false;
    }
    threadStarted_ = true;
    return true;
}

void FileProducer::RequestStop() { stopRequested_.store(1, std::memory_order_relaxed); }

void FileProducer::Join() {
    if (!threadStarted_) {
        return;
    }
    pthread_t* thread = reinterpret_cast<pthread_t*>(threadStorage_);
    (void)pthread_join(*thread, nullptr);
    threadStarted_ = false;
}

uint32_t FileProducer::FramesDecoded() const {
    return framesDecoded_.load(std::memory_order_relaxed);
}

uint32_t FileProducer::FilesCompleted() const {
    return filesCompleted_.load(std::memory_order_relaxed);
}

bool FileProducer::Finished() const { return finished_.load(std::memory_order_relaxed) != 0; }

} // namespace legacyaudio
