// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 ASFireWire Project
//
// spsc_ring.hpp -- single-producer / single-consumer ring of trivially
// copyable records for the daemon's RT -> run-loop feeds (replay cache, TX
// clock samples). Same 32-bit-index discipline as tools/legacyaudio's
// SampleFifo: free-running uint32 indices over a power-of-two capacity, no
// 64-bit atomics (not lock-free on 32-bit PPC). Platform-free.

#pragma once

#include <atomic>
#include <cstdint>
#include <vector>

namespace asfwhal {

template <typename T>
class SpscRing {
  public:
    SpscRing() : capacity_(0), mask_(0), write_(0), read_(0), dropped_(0) {}

    /// Rounds `capacity` up to a power of two. Call once before use.
    void Configure(uint32_t capacity) {
        uint32_t c = 1;
        while (c < capacity) {
            c <<= 1;
        }
        buffer_.assign(c, T{});
        capacity_ = c;
        mask_ = c - 1;
        Reset();
    }

    /// Not thread-safe: only while both sides are stopped.
    void Reset() {
        write_.store(0, std::memory_order_relaxed);
        read_.store(0, std::memory_order_relaxed);
        dropped_.store(0, std::memory_order_relaxed);
    }

    [[nodiscard]] uint32_t Capacity() const { return capacity_; }

    /// Producer. Returns false (and counts a drop) when full.
    bool Push(const T& value) {
        const uint32_t w = write_.load(std::memory_order_relaxed);
        const uint32_t r = read_.load(std::memory_order_acquire);
        if (w - r >= capacity_) {
            dropped_.store(dropped_.load(std::memory_order_relaxed) + 1,
                           std::memory_order_relaxed);
            return false;
        }
        buffer_[w & mask_] = value;
        write_.store(w + 1, std::memory_order_release);
        return true;
    }

    /// Consumer.
    bool Pop(T& out) {
        const uint32_t r = read_.load(std::memory_order_relaxed);
        const uint32_t w = write_.load(std::memory_order_acquire);
        if (w == r) {
            return false;
        }
        out = buffer_[r & mask_];
        read_.store(r + 1, std::memory_order_release);
        return true;
    }

    /// Either side (racy snapshot).
    [[nodiscard]] uint32_t Count() const {
        return write_.load(std::memory_order_acquire) - read_.load(std::memory_order_acquire);
    }
    [[nodiscard]] uint32_t Dropped() const { return dropped_.load(std::memory_order_relaxed); }

  private:
    std::vector<T> buffer_;
    uint32_t capacity_;
    uint32_t mask_;
    std::atomic<uint32_t> write_;
    std::atomic<uint32_t> read_;
    std::atomic<uint32_t> dropped_;
};

} // namespace asfwhal
