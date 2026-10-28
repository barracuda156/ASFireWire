// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 ASFireWire Project

#include "shm_plane.hpp"

#include <cstdio>
#include <cstring>

#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <mach/vm_map.h>

namespace asfwhal {

ShmPlane::ShmPlane() {}

ShmPlane::~ShmPlane() {
    if (entryPort_ != 0) {
        (void)mach_port_deallocate(mach_task_self(), static_cast<mach_port_t>(entryPort_));
        entryPort_ = 0;
    }
    if (base_ != nullptr) {
        (void)vm_deallocate(mach_task_self(), reinterpret_cast<vm_address_t>(base_), bytes_);
        base_ = nullptr;
    }
}

bool ShmPlane::Create(uint32_t ringFrames, uint32_t outChannels, uint32_t inChannels,
                      std::string& error) {
    if (base_ != nullptr) {
        error = "shm plane already created";
        return false;
    }
    if (ringFrames == 0 || (ringFrames & (ringFrames - 1u)) != 0) {
        error = "ring_frames must be a power of two";
        return false;
    }
    bytes_ = asfw_hal_segment_bytes(ringFrames, outChannels, inChannels);
    vm_address_t address = 0;
    kern_return_t kr = vm_allocate(mach_task_self(), &address, bytes_, VM_FLAGS_ANYWHERE);
    if (kr != KERN_SUCCESS) {
        error = std::string("vm_allocate failed: ") + mach_error_string(kr);
        return false;
    }
    base_ = reinterpret_cast<void*>(address);
    std::memset(base_, 0, bytes_);

    memory_object_size_t entrySize = bytes_;
    mach_port_t entry = MACH_PORT_NULL;
    kr = mach_make_memory_entry_64(mach_task_self(), &entrySize,
                                   static_cast<memory_object_offset_t>(address),
                                   VM_PROT_READ | VM_PROT_WRITE, &entry, MACH_PORT_NULL);
    if (kr != KERN_SUCCESS || entrySize < bytes_) {
        error = std::string("mach_make_memory_entry_64 failed: ") + mach_error_string(kr);
        return false;
    }
    entryPort_ = static_cast<uint32_t>(entry);

    ringFrames_ = ringFrames;
    outChannels_ = outChannels;
    inChannels_ = inChannels;
    control_ = static_cast<volatile asfw_hal_control*>(base_);
    const uint32_t round = ASFW_HAL_PAGE_BYTES - 1u;
    const uint32_t outBytes = (ringFrames * outChannels * 4u + round) & ~round;
    control_->magic = ASFW_HAL_SHM_MAGIC;
    control_->version = ASFW_HAL_SHM_VERSION;
    control_->total_bytes = bytes_;
    control_->ring_frames = ringFrames;
    control_->out_channels = outChannels;
    control_->in_channels = inChannels;
    control_->out_ring_offset = ASFW_HAL_PAGE_BYTES;
    control_->in_ring_offset = ASFW_HAL_PAGE_BYTES + outBytes;
    control_->state = ASFW_HAL_STATE_NO_DEVICE;
    return true;
}

int32_t* ShmPlane::OutputRing() const {
    return base_ != nullptr ? asfw_hal_out_ring(base_, control_) : nullptr;
}

int32_t* ShmPlane::InputRing() const {
    return base_ != nullptr && inChannels_ != 0 ? asfw_hal_in_ring(base_, control_) : nullptr;
}

void ShmPlane::ClearOutputRing() {
    if (base_ != nullptr && outChannels_ != 0) {
        std::memset(OutputRing(), 0, static_cast<std::size_t>(ringFrames_) * outChannels_ * 4u);
    }
}

} // namespace asfwhal
