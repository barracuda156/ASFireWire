// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 ASFireWire Project
//
// NuDclTxRing.cpp -- see NuDclTxRing.hpp. Every IOFireWireLib idiom here is
// the one tools/dclprobe/dcl_probe.cpp proved on real hardware (10.5.8/PPC,
// 10.6/PPC, 10.15/x86_64); deviations from that file are documented inline.
// The configuration replicated is the fully characterized one: default shape
// + --update-list + --dcl-flags + --remote-port + --speed 2 (AVS_DIFF.md
// "PROBE COMPLETE": ratio 1.0000, stamps on every packet, CYCLE_TIMER lap ==
// ring length, on both targets).

#include "NuDclTxRing.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>

#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/firewire/IOFireWireLib.h>
#include <IOKit/firewire/IOFireWireLibIsoch.h>

namespace ASFW::Isoch::Legacy {
namespace {

std::size_t RoundUp(std::size_t value, std::size_t alignment) {
    return ((value + alignment - 1) / alignment) * alignment;
}

// OHCI 1.1 section 9.6 isochronous transmit user-header fields (same
// constants as tools/dclprobe/wire_math.hpp). The mask claims SY + TAG only,
// matching Apple's known-good NuDCL transmitter (UniversalTransmitter.cpp:
// 811-813, "All bits in this header quad are auto-set!"): the DCL engine owns
// tcode, channel, speed and data_length. Header words are plain host-order
// values on both PPC and x86 (AVS_DIFF.md README-inference item 2).
constexpr UInt32 kHdrTagMask = 0x0000C000u;
constexpr UInt32 kHdrSyMask = 0x0000000Fu;
constexpr UInt32 kTagCipStandard = 1; // CIP-headered stream, IEC 61883-1
constexpr UInt32 kHeaderWord0 = kTagCipStandard << 14;

// The shared buffer is carved into UInt32-sized quadlets but handed to the
// RT path as uint32_t (see Build()); on 32-bit targets those are distinct
// types, so the layout equality that makes the casts sound is checked here.
static_assert(sizeof(UInt32) == sizeof(uint32_t), "UInt32 must be a 32-bit quadlet");

} // namespace

struct NuDclTxRing::Impl {
    IOFireWireLibDeviceRef device{nullptr}; // borrowed, never released here
    IOFireWireLibNuDCLPoolRef pool{nullptr};
    IOFireWireLibLocalIsochPortRef port{nullptr};
    IOFireWireLibIsochChannelRef channel{nullptr};
    IOFireWireLibRemoteIsochPortRef remote{nullptr};

    uint8_t* buffer{nullptr};
    std::size_t bufferBytes{0};

    UInt32* headers{nullptr}; // ringSlots * 2 quadlets, per-slot pair
    UInt32* mask{nullptr};    // 2 quadlets, shared by every DCL
    volatile UInt32* statuses{nullptr};
    std::vector<NuDCLRef> dcls;
    std::vector<uint32_t> slotBytes;

    // Remote-port handler bookkeeping; written synchronously on the
    // Start()-calling thread inside AllocateChannel/Start/Stop.
    uint32_t remoteChannel{0xFFFFFFFFu};
    uint32_t remoteSpeed{0xFFFFFFFFu};

    bool channelAllocated{false};
    bool channelStarted{false};
};

// NuDCLCallback is `void (*)(void*, NuDCLRef)` -- refcon plus the DCL that
// fired (the userspace pool's type; NOT the kext-internal single-argument
// IOFWDCL::Callback). Plain C function pointers keep the PPC GCC path viable.
extern "C" void NuDclTxRingCallbackThunk(void* refcon, NuDCLRef /*dcl*/) {
    auto* self = static_cast<NuDclTxRing*>(refcon);
    if (self != nullptr) {
        self->callbackCount_ = self->callbackCount_ + 1;
    }
}

// Kernel force-stop (most commonly a bus reset). Without this installed and
// the run loop serviced, a reset silently kills the channel and the ring just
// stops -- indistinguishable from "never started".
extern "C" void NuDclTxRingForceStopThunk(IOFireWireLibIsochChannelRef channel,
                                          UInt32 stopCondition) {
    if (channel == nullptr) {
        return;
    }
    auto* self = static_cast<NuDclTxRing*>((*channel)->GetRefCon(channel));
    if (self != nullptr) {
        self->forceStopCount_ = self->forceStopCount_ + 1;
        self->lastStopCondition_ = static_cast<uint32_t>(stopCondition);
    }
}

// AVS-style remote listener port handlers. The userlib channel machinery
// calls all of these synchronously during AllocateChannel/Start/Stop; they
// represent the "device" side and never touch the kernel. GetSupported
// reports no constraint -- the S400 pin lives in CreateIsochChannel's
// preferred speed, which is exactly the proven combination (the "--remote-port
// --speed 2" runs negotiated S400 with this same GetSupported).
extern "C" IOReturn NuDclTxRingRemoteGetSupportedThunk(
    IOFireWireLibIsochPortRef interface, IOFWSpeed* outMaxSpeed,
    UInt64* outChanSupported) {
    (void)interface;
    *outMaxSpeed = kFWSpeedMaximum;
    *outChanSupported = ~1ULL; // AVS any-channel mask: excludes bit 0 = ch 63
    return kIOReturnSuccess;
}

extern "C" IOReturn NuDclTxRingRemoteAllocateThunk(
    IOFireWireLibIsochPortRef interface, IOFWSpeed maxSpeed, UInt32 channel) {
    auto* impl = static_cast<NuDclTxRing::Impl*>((*interface)->GetRefCon(interface));
    if (impl != nullptr) {
        impl->remoteChannel = static_cast<uint32_t>(channel);
        impl->remoteSpeed = static_cast<uint32_t>(maxSpeed);
    }
    return kIOReturnSuccess;
}

extern "C" IOReturn NuDclTxRingRemoteReleaseThunk(IOFireWireLibIsochPortRef interface) {
    (void)interface;
    return kIOReturnSuccess;
}

extern "C" IOReturn NuDclTxRingRemoteStartThunk(IOFireWireLibIsochPortRef interface) {
    (void)interface;
    return kIOReturnSuccess;
}

extern "C" IOReturn NuDclTxRingRemoteStopThunk(IOFireWireLibIsochPortRef interface) {
    (void)interface;
    return kIOReturnSuccess;
}

NuDclTxRing::NuDclTxRing()
    : callbackCount_(0),
      forceStopCount_(0),
      lastStopCondition_(0),
      impl_(new Impl()) {}

NuDclTxRing::~NuDclTxRing() {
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

bool NuDclTxRing::Build(void* deviceInterface, const NuDclTxRingConfig& config,
                        std::string& error) {
    if (deviceInterface == nullptr) {
        error = "Build: null device interface";
        return false;
    }
    // One-shot enforcement: impl_->buffer survives Stop() (freed only by the
    // destructor), so it also catches Build-after-Stop -- which would leak
    // this buffer and dangle the RT-mirrored pointers. Recovery builds a
    // fresh ring object instead (M2.7 plan, decision 9).
    if (impl_->pool != nullptr || impl_->buffer != nullptr) {
        error = "Build: ring objects are one-shot -- construct a fresh ring";
        return false;
    }
    const uint32_t ring = config.ringSlots;
    if (ring == 0 || config.slotBytes.size() != ring) {
        error = "Build: ringSlots and slotBytes disagree";
        return false;
    }
    impl_->device = static_cast<IOFireWireLibDeviceRef>(deviceInterface);
    impl_->slotBytes = config.slotBytes;

    UInt32 generation = 0;
    (*impl_->device)->GetBusGeneration(impl_->device, &generation);
    startGeneration_ = static_cast<uint32_t>(generation);

    uint32_t maxBytes = 0;
    for (uint32_t i = 0; i < ring; ++i) {
        if (config.slotBytes[i] > maxBytes) {
            maxBytes = config.slotBytes[i];
        }
    }
    if (maxBytes == 0) {
        error = "Build: every slot is zero bytes";
        return false;
    }

    // The backend (FireWireLibBusImpl::Open) already installed the base
    // callback dispatcher + TurnOnNotification on this interface. Isoch
    // callbacks ride a separate dispatcher; attach it to the same run loop.
    // Never removed -- it attaches once per device interface per process, so
    // sessions that rebuild rings attach it at session setup and pass
    // attachIsochDispatcher=false for every ring after the first. Attached
    // only after the config checks above, so a refused Build leaves nothing
    // behind.
    if (config.attachIsochDispatcher) {
        (*impl_->device)
            ->AddIsochCallbackDispatcherToRunLoop(impl_->device, CFRunLoopGetCurrent());
    }
    payloadStride_ = RoundUp(maxBytes, 16);
    ringSlots_ = ring;

    // One allocation holds headers, mask, timestamps, statuses and payload,
    // so a single IOVirtualRange covers everything the kernel must map --
    // the timestamp and status pointers have to live in mapped memory.
    const std::size_t headerBytes = RoundUp(ring * 2 * sizeof(UInt32), 16);
    const std::size_t maskBytes = RoundUp(2 * sizeof(UInt32), 16);
    const std::size_t stampBytes = RoundUp(ring * sizeof(UInt32), 16);
    const std::size_t statusBytes = RoundUp(ring * sizeof(UInt32), 16);
    const std::size_t payloadTotal = RoundUp(ring * payloadStride_, 4096);
    impl_->bufferBytes =
        RoundUp(headerBytes + maskBytes + stampBytes + statusBytes + payloadTotal, 4096);

    void* raw = nullptr;
    if (posix_memalign(&raw, 4096, impl_->bufferBytes) != 0 || raw == nullptr) {
        error = "posix_memalign for the isoch buffer failed";
        return false;
    }
    impl_->buffer = static_cast<uint8_t*>(raw);
    std::memset(impl_->buffer, 0, impl_->bufferBytes);

    std::size_t offset = 0;
    impl_->headers = reinterpret_cast<UInt32*>(impl_->buffer + offset);
    offset += headerBytes;
    impl_->mask = reinterpret_cast<UInt32*>(impl_->buffer + offset);
    offset += maskBytes;
    // The mirrored stamp pointer is uint32_t* (the header stays Apple-type
    // free), so it takes a reinterpret_cast rather than an implicit
    // conversion: on the 32-bit targets MacTypes.h defines UInt32 as
    // `unsigned long`, a DISTINCT type from uint32_t's `unsigned int` even
    // though both are 32-bit unsigned (they only coincide under __LP64__).
    timestamps_ = reinterpret_cast<volatile uint32_t*>(impl_->buffer + offset);
    offset += stampBytes;
    impl_->statuses = reinterpret_cast<volatile UInt32*>(impl_->buffer + offset);
    offset += statusBytes;
    payloadBase_ = impl_->buffer + offset;

    impl_->mask[0] = kHdrTagMask | kHdrSyMask;
    impl_->mask[1] = 0;

    // Exact-capacity pool: the capacity lands in CFArrayCreateMutable where a
    // nonzero value is a HARD limit, and this program allocates exactly ring
    // DCLs (no overrun DCL -- the closed ring has no tail).
    impl_->pool = (*impl_->device)
                      ->CreateNuDCLPool(impl_->device, ring,
                                        CFUUIDGetUUIDBytes(kIOFireWireNuDCLPoolInterfaceID));
    if (impl_->pool == nullptr) {
        error = "CreateNuDCLPool failed";
        return false;
    }

    impl_->dcls.assign(ring, nullptr);
    for (uint32_t i = 0; i < ring; ++i) {
        IOVirtualRange range;
        range.address =
            reinterpret_cast<IOVirtualAddress>(payloadBase_ + i * payloadStride_);
        range.length = impl_->slotBytes[i];

        NuDCLSendPacketRef dcl =
            (*impl_->pool)->AllocateSendPacket(impl_->pool, nullptr, 1, &range);
        if (dcl == nullptr) {
            error = "AllocateSendPacket failed";
            return false;
        }
        impl_->dcls[i] = dcl;

        impl_->headers[i * 2 + 0] = kHeaderWord0;
        impl_->headers[i * 2 + 1] = 0;
        (*impl_->pool)->SetDCLUserHeaderPtr(dcl, &impl_->headers[i * 2], impl_->mask);

        // The timestamp gate, measured on both targets: stamps land ONLY on
        // DCLs carrying kNuDCLDynamic | kNuDCLUpdateBeforeCallback; an update
        // list alone stays dark, and the flag pair is what the known-good
        // client sets on every DCL it allocates. The {itself} update list
        // matches the fully characterized "--update-list --dcl-flags" runs.
        (*impl_->pool)->SetDCLFlags(dcl, kNuDCLDynamic | kNuDCLUpdateBeforeCallback);
        (*impl_->pool)
            ->SetDCLTimeStampPtr(
                dcl, reinterpret_cast<UInt32*>(const_cast<uint32_t*>(&timestamps_[i])));
        (*impl_->pool)->SetDCLStatusPtr(dcl, const_cast<UInt32*>(&impl_->statuses[i]));
        CFMutableSetRef set = CFSetCreateMutable(kCFAllocatorDefault, 1, nullptr);
        if (set != nullptr) {
            CFSetAddValue(set, dcl);
            // Consumes the reference (IOFireWireLibIsoch.h:954).
            (*impl_->pool)->SetDCLUpdateList(dcl, set);
        }

        const bool groupEnd =
            config.groupSlots != 0 && ((i + 1) % config.groupSlots) == 0;
        if (groupEnd) {
            (*impl_->pool)->SetDCLRefcon(dcl, this);
            (*impl_->pool)->SetDCLCallback(dcl, &NuDclTxRingCallbackThunk);
        }
    }

    // A NuDCL's successor is implicitly the next DCL in pool allocation
    // order; the ring needs exactly one explicit branch: last back to first.
    (*impl_->pool)->SetDCLBranch(impl_->dcls[ring - 1], impl_->dcls[0]);

    IOVirtualRange bufferRange;
    bufferRange.address = reinterpret_cast<IOVirtualAddress>(impl_->buffer);
    bufferRange.length = impl_->bufferBytes;

    DCLCommand* program = (*impl_->pool)->GetProgram(impl_->pool);
    if (program == nullptr) {
        error = "NuDCL pool produced a null program";
        return false;
    }

    // Immediate start (startEvent/State/Mask all zero): proven fine at S400
    // -- the multi-month park was the speed, never the start condition.
    impl_->port = (*impl_->device)
                      ->CreateLocalIsochPort(
                          impl_->device, true /* talking */, program, 0, 0, 0, nullptr, 0,
                          &bufferRange, 1,
                          CFUUIDGetUUIDBytes(kIOFireWireLocalIsochPortInterfaceID));
    if (impl_->port == nullptr) {
        error = "CreateLocalIsochPort failed";
        return false;
    }
    return true;
}

bool NuDclTxRing::Start(std::string& error) {
    if (impl_->port == nullptr) {
        error = "Start called before Build";
        return false;
    }

    impl_->remote = (*impl_->device)
                        ->CreateRemoteIsochPort(
                            impl_->device, false /* listening */,
                            CFUUIDGetUUIDBytes(kIOFireWireRemoteIsochPortInterfaceID));
    if (impl_->remote == nullptr) {
        error = "CreateRemoteIsochPort failed";
        return false;
    }
    auto remoteBase = reinterpret_cast<IOFireWireLibIsochPortRef>(impl_->remote);
    (*impl_->remote)->SetRefCon(remoteBase, impl_);
    (*impl_->remote)->SetGetSupportedHandler(impl_->remote,
                                             &NuDclTxRingRemoteGetSupportedThunk);
    (*impl_->remote)->SetAllocatePortHandler(impl_->remote,
                                             &NuDclTxRingRemoteAllocateThunk);
    (*impl_->remote)->SetReleasePortHandler(impl_->remote,
                                            &NuDclTxRingRemoteReleaseThunk);
    (*impl_->remote)->SetStartHandler(impl_->remote, &NuDclTxRingRemoteStartThunk);
    (*impl_->remote)->SetStopHandler(impl_->remote, &NuDclTxRingRemoteStopThunk);

    // S400, PINNED. kFWSpeedMaximum negotiates to the talker's hardware max;
    // on FW800-class controllers that is S800, and AppleFWOHCI's userspace
    // S800 IT path neither arms nor tears down cleanly -- the teardown
    // poisons every subsequent isoch client until reboot (AVS_DIFF.md
    // "ROOT CAUSE FOUND", reproduced on G5 Shasta and FW800 minis).
    const uint32_t maxPacketBytes = static_cast<uint32_t>(payloadStride_);
    impl_->channel =
        (*impl_->device)
            ->CreateIsochChannel(impl_->device, true /* doIrm */, maxPacketBytes,
                                 kFWSpeed400MBit,
                                 CFUUIDGetUUIDBytes(kIOFireWireIsochChannelInterfaceID));
    if (impl_->channel == nullptr) {
        error = "CreateIsochChannel failed";
        return false;
    }

    // Listener first, then talker -- AVS's order.
    IOReturn ret = (*impl_->channel)->AddListener(impl_->channel, remoteBase);
    if (ret != kIOReturnSuccess) {
        char buf[128];
        std::snprintf(buf, sizeof(buf), "AddListener failed (0x%08x)", ret);
        error = buf;
        return false;
    }
    ret = (*impl_->channel)
              ->SetTalker(impl_->channel,
                          reinterpret_cast<IOFireWireLibIsochPortRef>(impl_->port));
    if (ret != kIOReturnSuccess) {
        char buf[128];
        std::snprintf(buf, sizeof(buf), "SetTalker failed (0x%08x)", ret);
        error = buf;
        return false;
    }

    // Refcon first: the force-stop thunk reads it back off the channel.
    (*impl_->channel)->SetRefCon(impl_->channel, this);
    (*impl_->channel)->SetChannelForceStopHandler(impl_->channel,
                                                  &NuDclTxRingForceStopThunk);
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

void NuDclTxRing::Stop() {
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
        // Stop new deliveries, then drain callbacks already sitting in the
        // Mach queue BEFORE the refs below are released: a group or
        // force-stop message dispatched on a later run-loop pump would
        // otherwise fire into a released channel ref -- and, with M2.7's
        // per-segment rings, into a dead ring object. Runs on the run-loop
        // thread per this class's threading contract, so pumping here is
        // legal (other clients' callbacks may interleave, as on any pump).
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

bool NuDclTxRing::SetSlotBytes(uint32_t index, uint32_t bytes) {
    if (impl_ == nullptr || impl_->pool == nullptr || index >= ringSlots_ || bytes == 0 ||
        bytes > payloadStride_) {
        return false;
    }
    IOVirtualRange range;
    range.address = reinterpret_cast<IOVirtualAddress>(payloadBase_ + index * payloadStride_);
    range.length = bytes;
    if ((*impl_->pool)->SetDCLRanges(impl_->dcls[index], 1, &range) != kIOReturnSuccess) {
        return false;
    }
    impl_->slotBytes[index] = bytes;
    return true;
}

bool NuDclTxRing::NotifyModified(const uint32_t* indices, uint32_t count, std::string& error) {
    if (impl_ == nullptr || impl_->port == nullptr) {
        error = "NotifyModified called before Build";
        return false;
    }
    // AVS batches kMaxNuDCLsPerNotify=30 DCLs per Notify (UniversalTransmitter
    // .cpp:81); the userlib exports each DCL into one message, so the batch
    // size bounds that message.
    constexpr uint32_t kMaxPerNotify = 30;
    void* list[kMaxPerNotify];
    uint32_t done = 0;
    while (done < count) {
        uint32_t n = 0;
        while (n < kMaxPerNotify && done + n < count) {
            const uint32_t index = indices[done + n];
            if (index >= ringSlots_) {
                error = "NotifyModified: slot index out of range";
                return false;
            }
            list[n] = impl_->dcls[index];
            ++n;
        }
        const IOReturn ret =
            (*impl_->port)->Notify(impl_->port, kFWNuDCLModifyNotification, list, n);
        if (ret != kIOReturnSuccess) {
            char buf[128];
            std::snprintf(buf, sizeof(buf), "Notify(kFWNuDCLModifyNotification) failed (0x%08x)",
                          ret);
            error = buf;
            return false;
        }
        done += n;
    }
    return true;
}

uint8_t* NuDclTxRing::SlotPayload(uint32_t index) {
    if (payloadBase_ == nullptr || index >= ringSlots_) {
        return nullptr;
    }
    return payloadBase_ + index * payloadStride_;
}

uint32_t NuDclTxRing::SlotBytes(uint32_t index) const {
    if (impl_ == nullptr || index >= impl_->slotBytes.size()) {
        return 0;
    }
    return impl_->slotBytes[index];
}

uint32_t NuDclTxRing::TimestampAt(uint32_t index) const {
    if (timestamps_ == nullptr || index >= ringSlots_) {
        return 0;
    }
    return timestamps_[index];
}

uint32_t NuDclTxRing::AllocatedChannel() const {
    return impl_ != nullptr ? impl_->remoteChannel : 0xFFFFFFFFu;
}

uint32_t NuDclTxRing::NegotiatedSpeed() const {
    return impl_ != nullptr ? impl_->remoteSpeed : 0xFFFFFFFFu;
}

uint32_t NuDclTxRing::CurrentGeneration() const {
    if (impl_ == nullptr || impl_->device == nullptr) {
        return 0;
    }
    UInt32 generation = 0;
    (*impl_->device)->GetBusGeneration(impl_->device, &generation);
    return static_cast<uint32_t>(generation);
}

} // namespace ASFW::Isoch::Legacy
