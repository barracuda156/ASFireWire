// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 ASFireWire Project
//
// shm_plane.hpp -- the daemon-owned shared-memory segment (BUILD_PLAN.md
// "M2.8 plan", decision 7): one vm_allocate'd region, exported as a Mach
// memory-entry send right that ATTACH replies carry; shims vm_map it. No
// filesystem involvement (the coreaudiod sandbox would block it). Mac-only
// (Mach VM); the layout itself is tools/legacyhal/shared/asfw_hal_shm.h.

#pragma once

#include "../shared/asfw_hal_shm.h"

#include <cstdint>
#include <string>

namespace asfwhal {

class ShmPlane {
  public:
    ShmPlane();
    ~ShmPlane();

    ShmPlane(const ShmPlane&) = delete;
    ShmPlane& operator=(const ShmPlane&) = delete;

    /// Allocates and zeroes the segment, initializes the control page.
    [[nodiscard]] bool Create(uint32_t ringFrames, uint32_t outChannels, uint32_t inChannels,
                              std::string& error);

    [[nodiscard]] volatile asfw_hal_control* Control() const { return control_; }
    [[nodiscard]] int32_t* OutputRing() const;
    [[nodiscard]] int32_t* InputRing() const;
    [[nodiscard]] uint32_t Bytes() const { return bytes_; }
    [[nodiscard]] uint32_t RingFrames() const { return ringFrames_; }

    /// The memory-entry port (send right) a client receives (COPY_SEND).
    [[nodiscard]] uint32_t MemoryEntryPort() const { return entryPort_; }

    /// Zeroes the output ring (StartIO: nothing stale may play).
    void ClearOutputRing();

  private:
    void* base_{nullptr};
    uint32_t bytes_{0};
    uint32_t ringFrames_{0};
    uint32_t outChannels_{0};
    uint32_t inChannels_{0};
    uint32_t entryPort_{0}; // mach_port_t, kept as uint32_t to keep Mach out of the header
    volatile asfw_hal_control* control_{nullptr};
};

} // namespace asfwhal
