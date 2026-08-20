// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 ASFireWire Project
//
// NuDclRxRing.cpp -- see NuDclRxRing.hpp. Every idiom here is either (a) the
// twin of the hardware-proven NuDclTxRing.cpp idiom, or (b) taken from AVS
// UniversalReceiver.cpp (the receive-specific parts: AllocateReceivePacket
// with headerBytes=4, listener-direction local port, talker-direction remote
// port). The closed-ring shape itself is the deliberate deviation the M2.8-B1
// probe rung exists to burn down; deviations from UniversalReceiver are
// documented inline, mirror-style to NuDclTxRing's deviations from
// UniversalTransmitter.

#include "NuDclRxRing.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/firewire/IOFireWireLib.h>
#include <IOKit/firewire/IOFireWireLibIsoch.h>

namespace ASFW::Isoch::Legacy {
namespace {

std::size_t RoundUp(std::size_t value, std::size_t alignment) {
    return ((value + alignment - 1) / alignment) * alignment;
}

// Captured isoch header is one quadlet (headerBytes=4) at the head of each
// slot buffer.
constexpr std::size_t kHeaderCaptureBytes = 4;

static_assert(sizeof(UInt32) == sizeof(uint32_t), "UInt32 must be a 32-bit quadlet");

} // namespace

struct NuDclRxRing::Impl {
    IOFireWireLibDeviceRef device{nullptr}; // borrowed, never released here
    IOFireWireLibNuDCLPoolRef pool{nullptr};
    IOFireWireLibLocalIsochPortRef port{nullptr};
    IOFireWireLibIsochChannelRef channel{nullptr};
    IOFireWireLibRemoteIsochPortRef remote{nullptr};

    uint8_t* buffer{nullptr};
    std::size_t bufferBytes{0};

    volatile UInt32* statuses{nullptr};
    std::vector<NuDCLRef> dcls;

    // Remote-port handler bookkeeping; written synchronously on the
    // Start()-calling thread inside AllocateChannel/Start/Stop.
    uint32_t remoteChannel{0xFFFFFFFFu};
    uint32_t remoteSpeed{0xFFFFFFFFu};

    bool channelAllocated{false};
    bool channelStarted{false};
};

extern "C" void NuDclRxRingCallbackThunk(void* refcon, NuDCLRef /*dcl*/) {
    auto* self = static_cast<NuDclRxRing*>(refcon);
    if (self != nullptr) {
        self->callbackCount_ = self->callbackCount_ + 1;
    }
}

extern "C" void NuDclRxRingForceStopThunk(IOFireWireLibIsochChannelRef channel,
                                          UInt32 stopCondition) {
    if (channel == nullptr) {
        return;
    }
    auto* self = static_cast<NuDclRxRing*>((*channel)->GetRefCon(channel));
    if (self != nullptr) {
        self->forceStopCount_ = self->forceStopCount_ + 1;
        self->lastStopCondition_ = static_cast<uint32_t>(stopCondition);
    }
}

// Remote TALKER port handlers -- the device's stand-in on the channel object
// (UniversalReceiver.cpp:338-341 creates its remote port talking=true the
// same way). GetSupported reports no constraint; the S400 pin lives in
// CreateIsochChannel's preferred speed, identical to the TX ring's proven
// combination. AllocatePort is where the kernel-chosen channel number lands.
extern "C" IOReturn NuDclRxRingRemoteGetSupportedThunk(
    IOFireWireLibIsochPortRef interface, IOFWSpeed* outMaxSpeed,
    UInt64* outChanSupported) {
    (void)interface;
    *outMaxSpeed = kFWSpeedMaximum;
    *outChanSupported = ~1ULL; // AVS any-channel mask
    return kIOReturnSuccess;
}

extern "C" IOReturn NuDclRxRingRemoteAllocateThunk(
    IOFireWireLibIsochPortRef interface, IOFWSpeed maxSpeed, UInt32 channel) {
    auto* impl = static_cast<NuDclRxRing::Impl*>((*interface)->GetRefCon(interface));
    if (impl != nullptr) {
        impl->remoteChannel = static_cast<uint32_t>(channel);
        impl->remoteSpeed = static_cast<uint32_t>(maxSpeed);
    }
    return kIOReturnSuccess;
}

extern "C" IOReturn NuDclRxRingRemoteReleaseThunk(IOFireWireLibIsochPortRef interface) {
    (void)interface;
    return kIOReturnSuccess;
}

extern "C" IOReturn NuDclRxRingRemoteStartThunk(IOFireWireLibIsochPortRef interface) {
    (void)interface;
    return kIOReturnSuccess;
}

extern "C" IOReturn NuDclRxRingRemoteStopThunk(IOFireWireLibIsochPortRef interface) {
    (void)interface;
    return kIOReturnSuccess;
}

NuDclRxRing::NuDclRxRing()
    : callbackCount_(0),
      forceStopCount_(0),
      lastStopCondition_(0),
      impl_(new Impl()) {}

NuDclRxRing::~NuDclRxRing() {
    Stop();
    if (impl_ != nullptr) {
        if (impl_->buffer != nullptr) {
            std::free(impl_->buffer);
            impl_->buffer = nullptr;
        }
        delete impl_;
        impl_ = nullptr;
    }
}

bool NuDclRxRing::Build(void* deviceInterface, const NuDclRxRingConfig& config,
                        std::string& error) {
    if (deviceInterface == nullptr) {
        error = "Build: null device interface";
        return false;
    }
    // One-shot enforcement, verbatim from the TX twin.
    if (impl_->pool != nullptr || impl_->buffer != nullptr) {
        error = "Build: ring objects are one-shot -- construct a fresh ring";
        return false;
    }
    const uint32_t ring = config.ringSlots;
    if (ring == 0) {
        error = "Build: ringSlots is zero";
        return false;
    }
    if (config.slotCapacityBytes == 0) {
        error = "Build: slotCapacityBytes is zero";
        return false;
    }
    if (config.groupSlots != 0 && (ring % config.groupSlots) != 0) {
        // Group update lists cover whole groups; a partial tail group would
        // leave its slots without a guaranteed update before overwrite.
        error = "Build: ringSlots must be a multiple of groupSlots";
        return false;
    }
    impl_->device = static_cast<IOFireWireLibDeviceRef>(deviceInterface);
    slotCapacityBytes_ = config.slotCapacityBytes;

    UInt32 generation = 0;
    (*impl_->device)->GetBusGeneration(impl_->device, &generation);
    startGeneration_ = static_cast<uint32_t>(generation);

    if (config.attachIsochDispatcher) {
        (*impl_->device)
            ->AddIsochCallbackDispatcherToRunLoop(impl_->device, CFRunLoopGetCurrent());
    }

    slotStride_ = RoundUp(kHeaderCaptureBytes + config.slotCapacityBytes, 16);
    ringSlots_ = ring;

    // One allocation holds timestamps, statuses and the receive buffers, so a
    // single IOVirtualRange covers everything the kernel must map (the TX
    // twin's layout minus the transmit user-header/mask area, which has no
    // receive counterpart -- the isoch header is captured IN-BAND at the head
    // of each slot buffer instead).
    const std::size_t stampBytes = RoundUp(ring * sizeof(UInt32), 16);
    const std::size_t statusBytes = RoundUp(ring * sizeof(UInt32), 16);
    const std::size_t slotTotal = RoundUp(ring * slotStride_, 4096);
    impl_->bufferBytes = RoundUp(stampBytes + statusBytes + slotTotal, 4096);

    void* raw = nullptr;
    if (posix_memalign(&raw, 4096, impl_->bufferBytes) != 0 || raw == nullptr) {
        error = "posix_memalign for the isoch receive buffer failed";
        return false;
    }
    impl_->buffer = static_cast<uint8_t*>(raw);
    std::memset(impl_->buffer, 0, impl_->bufferBytes);

    std::size_t offset = 0;
    // Same UInt32-vs-uint32_t reinterpret rationale as the TX twin: distinct
    // types on the 32-bit targets, identical layout (static_assert above).
    timestamps_ = reinterpret_cast<volatile uint32_t*>(impl_->buffer + offset);
    offset += stampBytes;
    impl_->statuses = reinterpret_cast<volatile UInt32*>(impl_->buffer + offset);
    offset += statusBytes;
    slotBase_ = impl_->buffer + offset;

    // Exact-capacity pool, no overrun DCL -- the closed ring has no tail.
    // (Deviation from UniversalReceiver.cpp:312-314, which passes capacity 0
    // = unbounded and allocates an overrun trap; same deviation the TX twin
    // makes from UniversalTransmitter.)
    impl_->pool = (*impl_->device)
                      ->CreateNuDCLPool(impl_->device, ring,
                                        CFUUIDGetUUIDBytes(kIOFireWireNuDCLPoolInterfaceID));
    if (impl_->pool == nullptr) {
        error = "CreateNuDCLPool failed";
        return false;
    }

    impl_->dcls.assign(ring, nullptr);
    CFMutableSetRef groupBag = nullptr;
    for (uint32_t i = 0; i < ring; ++i) {
        IOVirtualRange range;
        range.address = reinterpret_cast<IOVirtualAddress>(
            const_cast<uint8_t*>(slotBase_) + i * slotStride_);
        range.length = kHeaderCaptureBytes + slotCapacityBytes_;

        // headerBytes=4: one quadlet of isoch header captured in-band at the
        // head of the buffer (UniversalReceiver.cpp:389-397; data_length in
        // its top 16 bits, host byte order per :1009).
        NuDCLReceivePacketRef dcl = (*impl_->pool)
                                        ->AllocateReceivePacket(impl_->pool, nullptr,
                                                                kHeaderCaptureBytes, 1, &range);
        if (dcl == nullptr) {
            error = "AllocateReceivePacket failed";
            return false;
        }
        impl_->dcls[i] = dcl;

        // The proven flag pair on every DCL -- identical on the receive side
        // in AVS (UniversalReceiver.cpp:405), and the SDK requires an update
        // before the captured header is valid (IOFireWireLibIsoch.h:686-687).
        (*impl_->pool)->SetDCLFlags(dcl, kNuDCLDynamic | kNuDCLUpdateBeforeCallback);
        // Per-slot timestamp -- the deviation from AVS's per-segment stamp
        // (UniversalReceiver.cpp:411-417 stamps only segment-start DCLs); the
        // TX twin proved per-slot stamping on both targets, and the arrival
        // cycle per packet is exactly what the clock math needs.
        (*impl_->pool)
            ->SetDCLTimeStampPtr(
                dcl, reinterpret_cast<UInt32*>(const_cast<uint32_t*>(&timestamps_[i])));
        (*impl_->pool)->SetDCLStatusPtr(dcl, const_cast<UInt32*>(&impl_->statuses[i]));

        if (config.groupSlots != 0) {
            // Group update bags: every slot joins its group's bag; the
            // group-end DCL carries the bag as its update list AND the
            // liveness callback, so one callback updates (stamps, statuses,
            // captured headers) for the whole group -- the documented AVS
            // semantics (UniversalReceiver.cpp:425-428, segment bag on the
            // segment-end DCL). Non-end DCLs get an update list of {itself},
            // the TX twin's proven shape, which on the TX side also yielded
            // per-slot stamp updates between callbacks; B1 measures which
            // granularity the receive side actually delivers.
            if (groupBag == nullptr) {
                groupBag = CFSetCreateMutable(kCFAllocatorDefault, 0, nullptr);
            }
            if (groupBag != nullptr) {
                CFSetAddValue(groupBag, dcl);
            }
            const bool groupEnd = ((i + 1) % config.groupSlots) == 0;
            if (groupEnd) {
                if (groupBag != nullptr) {
                    // Consumes the reference (IOFireWireLibIsoch.h:954).
                    (*impl_->pool)->SetDCLUpdateList(dcl, groupBag);
                    groupBag = nullptr;
                }
                (*impl_->pool)->SetDCLRefcon(dcl, this);
                (*impl_->pool)->SetDCLCallback(dcl, &NuDclRxRingCallbackThunk);
            } else {
                CFMutableSetRef self = CFSetCreateMutable(kCFAllocatorDefault, 1, nullptr);
                if (self != nullptr) {
                    CFSetAddValue(self, dcl);
                    (*impl_->pool)->SetDCLUpdateList(dcl, self);
                }
            }
        } else {
            CFMutableSetRef self = CFSetCreateMutable(kCFAllocatorDefault, 1, nullptr);
            if (self != nullptr) {
                CFSetAddValue(self, dcl);
                (*impl_->pool)->SetDCLUpdateList(dcl, self);
            }
        }
    }
    if (groupBag != nullptr) {
        // Unreachable while ringSlots % groupSlots == 0 is enforced above.
        CFRelease(groupBag);
    }

    // The closed ring: one explicit branch, last back to first (the TX
    // twin's shape; AVS instead dead-ends into its overrun DCL and re-links
    // per segment, UniversalReceiver.cpp:653-692).
    (*impl_->pool)->SetDCLBranch(impl_->dcls[ring - 1], impl_->dcls[0]);

    IOVirtualRange bufferRange;
    bufferRange.address = reinterpret_cast<IOVirtualAddress>(impl_->buffer);
    bufferRange.length = impl_->bufferBytes;

    DCLCommand* program = (*impl_->pool)->GetProgram(impl_->pool);
    if (program == nullptr) {
        error = "NuDCL pool produced a null program";
        return false;
    }

    // Listener-direction local port; immediate start (startEvent/State/Mask
    // all zero), the TX twin's proven start condition.
    impl_->port = (*impl_->device)
                      ->CreateLocalIsochPort(
                          impl_->device, false /* listening */, program, 0, 0, 0, nullptr, 0,
                          &bufferRange, 1,
                          CFUUIDGetUUIDBytes(kIOFireWireLocalIsochPortInterfaceID));
    if (impl_->port == nullptr) {
        error = "CreateLocalIsochPort (listener) failed";
        return false;
    }
    return true;
}

bool NuDclRxRing::Start(std::string& error) {
    if (impl_->port == nullptr) {
        error = "Start called before Build";
        return false;
    }

    impl_->remote = (*impl_->device)
                        ->CreateRemoteIsochPort(
                            impl_->device, true /* talking -- the device transmits */,
                            CFUUIDGetUUIDBytes(kIOFireWireRemoteIsochPortInterfaceID));
    if (impl_->remote == nullptr) {
        error = "CreateRemoteIsochPort failed";
        return false;
    }
    auto remoteBase = reinterpret_cast<IOFireWireLibIsochPortRef>(impl_->remote);
    (*impl_->remote)->SetRefCon(remoteBase, impl_);
    (*impl_->remote)->SetGetSupportedHandler(impl_->remote,
                                             &NuDclRxRingRemoteGetSupportedThunk);
    (*impl_->remote)->SetAllocatePortHandler(impl_->remote,
                                             &NuDclRxRingRemoteAllocateThunk);
    (*impl_->remote)->SetReleasePortHandler(impl_->remote,
                                            &NuDclRxRingRemoteReleaseThunk);
    (*impl_->remote)->SetStartHandler(impl_->remote, &NuDclRxRingRemoteStartThunk);
    (*impl_->remote)->SetStopHandler(impl_->remote, &NuDclRxRingRemoteStopThunk);

    // S400, PINNED -- the same rule as the TX twin (never kFWSpeedMaximum;
    // see NuDclTxRing.cpp for the AppleFWOHCI S800 park story). doIrm=true:
    // the host claims channel + bandwidth on the device's behalf, exactly
    // what Linux does for its tx streams (keep_resources ->
    // fw_iso_resources_allocate, dice-stream.c:192-194).
    const uint32_t maxPacketBytes = static_cast<uint32_t>(slotStride_);
    impl_->channel =
        (*impl_->device)
            ->CreateIsochChannel(impl_->device, true /* doIrm */, maxPacketBytes,
                                 kFWSpeed400MBit,
                                 CFUUIDGetUUIDBytes(kIOFireWireIsochChannelInterfaceID));
    if (impl_->channel == nullptr) {
        error = "CreateIsochChannel failed";
        return false;
    }

    // Listener first, then talker -- AVS's order on BOTH of its sides
    // (UniversalReceiver.cpp:563-567). Here the local port listens.
    IOReturn ret = (*impl_->channel)
                       ->AddListener(impl_->channel,
                                     reinterpret_cast<IOFireWireLibIsochPortRef>(impl_->port));
    if (ret != kIOReturnSuccess) {
        char buf[128];
        std::snprintf(buf, sizeof(buf), "AddListener failed (0x%08x)", ret);
        error = buf;
        return false;
    }
    ret = (*impl_->channel)->SetTalker(impl_->channel, remoteBase);
    if (ret != kIOReturnSuccess) {
        char buf[128];
        std::snprintf(buf, sizeof(buf), "SetTalker failed (0x%08x)", ret);
        error = buf;
        return false;
    }

    (*impl_->channel)->SetRefCon(impl_->channel, this);
    (*impl_->channel)->SetChannelForceStopHandler(impl_->channel,
                                                  &NuDclRxRingForceStopThunk);
    if (!(*impl_->channel)->TurnOnNotification(impl_->channel)) {
        error = "channel TurnOnNotification failed -- force stops would go unnoticed";
        return false;
    }

    ret = (*impl_->channel)->AllocateChannel(impl_->channel);
    if (ret != kIOReturnSuccess) {
        char buf[176];
        std::snprintf(buf, sizeof(buf),
                      "AllocateChannel failed (0x%08x) -- no IRM on the bus, or no free "
                      "isoch channel/bandwidth",
                      ret);
        error = buf;
        return false;
    }
    impl_->channelAllocated = true;

    ret = (*impl_->channel)->Start(impl_->channel);
    if (ret != kIOReturnSuccess) {
        char buf[128];
        std::snprintf(buf, sizeof(buf), "channel Start failed (0x%08x)", ret);
        error = buf;
        return false;
    }
    impl_->channelStarted = true;
    return true;
}

void NuDclRxRing::Stop() {
    if (impl_ == nullptr) {
        return;
    }
    if (impl_->channel != nullptr) {
        if (impl_->channelStarted) {
            (*impl_->channel)->Stop(impl_->channel);
            impl_->channelStarted = false;
        }
        if (impl_->channelAllocated) {
            (*impl_->channel)->ReleaseChannel(impl_->channel);
            impl_->channelAllocated = false;
        }
        // Same queued-callback drain as the TX twin (see NuDclTxRing::Stop).
        (*impl_->channel)->TurnOffNotification(impl_->channel);
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.05, false);
        (*impl_->channel)->Release(impl_->channel);
        impl_->channel = nullptr;
    }
    if (impl_->remote != nullptr) {
        (*impl_->remote)->Release(impl_->remote);
        impl_->remote = nullptr;
    }
    if (impl_->port != nullptr) {
        (*impl_->port)->Release(impl_->port);
        impl_->port = nullptr;
    }
    if (impl_->pool != nullptr) {
        (*impl_->pool)->Release(impl_->pool);
        impl_->pool = nullptr;
    }
}

const uint8_t* NuDclRxRing::SlotData(uint32_t index) const {
    if (slotBase_ == nullptr || index >= ringSlots_) {
        return nullptr;
    }
    return slotBase_ + index * slotStride_;
}

uint32_t NuDclRxRing::TimestampAt(uint32_t index) const {
    if (timestamps_ == nullptr || index >= ringSlots_) {
        return 0;
    }
    return timestamps_[index];
}

uint32_t NuDclRxRing::AllocatedChannel() const {
    return impl_ != nullptr ? impl_->remoteChannel : 0xFFFFFFFFu;
}

uint32_t NuDclRxRing::NegotiatedSpeed() const {
    return impl_ != nullptr ? impl_->remoteSpeed : 0xFFFFFFFFu;
}

uint32_t NuDclRxRing::CurrentGeneration() const {
    if (impl_ == nullptr || impl_->device == nullptr) {
        return 0;
    }
    UInt32 generation = 0;
    (*impl_->device)->GetBusGeneration(impl_->device, &generation);
    return static_cast<uint32_t>(generation);
}

} // namespace ASFW::Isoch::Legacy
