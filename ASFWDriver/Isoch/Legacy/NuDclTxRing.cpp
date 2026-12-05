// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 ASFireWire Project
//
// NuDclTxRing.cpp -- see NuDclTxRing.hpp. The IOFireWireLib idioms are the
// ones tools/dclprobe proved on hardware; the two-alternates topology and
// its kernel-side justification are recorded in BUILD_PLAN.md "M2.8-R".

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
    std::vector<NuDCLRef> dcls;   // [2 * slot + alt]
    std::vector<uint8_t> slotAlt; // alternate each slot is selected to transmit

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
    // One-shot: impl_->buffer survives Stop(), so this also refuses
    // Build-after-Stop (it would leak the buffer and dangle the RT mirrors).
    if (impl_->pool != nullptr || impl_->buffer != nullptr) {
        error = "Build: ring objects are one-shot -- construct a fresh ring";
        return false;
    }
    const uint32_t ring = config.ringSlots;
    const uint32_t group = config.groupSlots != 0 ? config.groupSlots : 1;
    if (ring == 0 || config.slotBytes.size() != ring) {
        error = "Build: ringSlots and slotBytes disagree";
        return false;
    }
    if (ring % group != 0) {
        error = "Build: ringSlots must be a multiple of groupSlots";
        return false;
    }
    if (config.altBytes[0] == 0 || config.altBytes[1] == 0 ||
        config.altBytes[0] == config.altBytes[1]) {
        error = "Build: altBytes must be two distinct nonzero lengths";
        return false;
    }
    std::vector<uint8_t> slotAlt(ring, 0);
    for (uint32_t i = 0; i < ring; ++i) {
        if (config.slotBytes[i] == config.altBytes[1]) {
            slotAlt[i] = 1;
        } else if (config.slotBytes[i] != config.altBytes[0]) {
            error = "Build: a slot length matches neither alternate";
            return false;
        }
    }
    impl_->device = static_cast<IOFireWireLibDeviceRef>(deviceInterface);
    impl_->slotAlt = slotAlt;
    altBytes_[0] = config.altBytes[0];
    altBytes_[1] = config.altBytes[1];

    UInt32 generation = 0;
    (*impl_->device)->GetBusGeneration(impl_->device, &generation);
    startGeneration_ = static_cast<uint32_t>(generation);

    // Attached only after the config checks, so a refused Build leaves
    // nothing behind; never removed (once per device interface per process).
    if (config.attachIsochDispatcher) {
        (*impl_->device)
            ->AddIsochCallbackDispatcherToRunLoop(impl_->device, CFRunLoopGetCurrent());
    }
    const uint32_t maxBytes =
        altBytes_[0] > altBytes_[1] ? altBytes_[0] : altBytes_[1];
    payloadStride_ = RoundUp(maxBytes, 16);
    ringSlots_ = ring;

    // One allocation holds headers, mask, timestamps, statuses and payload:
    // a single IOVirtualRange covers everything the kernel must map.
    const std::size_t headerBytes = RoundUp(ring * 2 * sizeof(UInt32), 16);
    const std::size_t maskBytes = RoundUp(2 * sizeof(UInt32), 16);
    const std::size_t stampBytes = RoundUp(ring * 2 * sizeof(UInt32), 16);
    const std::size_t statusBytes = RoundUp(ring * 2 * sizeof(UInt32), 16);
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
    // reinterpret_cast, not an implicit conversion: on the 32-bit targets
    // UInt32 is `unsigned long`, a distinct type from uint32_t.
    timestamps_ = reinterpret_cast<volatile uint32_t*>(impl_->buffer + offset);
    offset += stampBytes;
    statuses_ = reinterpret_cast<volatile uint32_t*>(impl_->buffer + offset);
    offset += statusBytes;
    payloadBase_ = impl_->buffer + offset;

    impl_->mask[0] = kHdrTagMask | kHdrSyMask;
    impl_->mask[1] = 0;

    // Exact-capacity pool (a nonzero capacity is a hard limit): two DCLs per
    // slot, no overrun DCL -- the closed ring has no tail.
    impl_->pool = (*impl_->device)
                      ->CreateNuDCLPool(impl_->device, ring * 2,
                                        CFUUIDGetUUIDBytes(kIOFireWireNuDCLPoolInterfaceID));
    if (impl_->pool == nullptr) {
        error = "CreateNuDCLPool failed";
        return false;
    }

    impl_->dcls.assign(ring * 2, nullptr);
    for (uint32_t i = 0; i < ring; ++i) {
        impl_->headers[i * 2 + 0] = kHeaderWord0;
        impl_->headers[i * 2 + 1] = 0;
        // The initially selected alternate is allocated first: the program
        // starts at its first DCL, which must be slot 0's selected one.
        for (uint32_t pass = 0; pass < 2; ++pass) {
            const uint32_t alt = pass == 0 ? slotAlt[i] : (slotAlt[i] ^ 1u);
            const uint32_t cell = i * 2 + alt;
            IOVirtualRange range;
            range.address =
                reinterpret_cast<IOVirtualAddress>(payloadBase_ + i * payloadStride_);
            range.length = altBytes_[alt];

            NuDCLSendPacketRef dcl =
                (*impl_->pool)->AllocateSendPacket(impl_->pool, nullptr, 1, &range);
            if (dcl == nullptr) {
                error = "AllocateSendPacket failed";
                return false;
            }
            impl_->dcls[cell] = dcl;
            (*impl_->pool)->SetDCLUserHeaderPtr(dcl, &impl_->headers[i * 2], impl_->mask);
            // Stamps land only on DCLs carrying this flag pair (measured on
            // both targets, AVS_DIFF.md "PROBE COMPLETE").
            (*impl_->pool)->SetDCLFlags(dcl, kNuDCLDynamic | kNuDCLUpdateBeforeCallback);
            (*impl_->pool)
                ->SetDCLTimeStampPtr(
                    dcl, reinterpret_cast<UInt32*>(const_cast<uint32_t*>(&timestamps_[cell])));
            (*impl_->pool)
                ->SetDCLStatusPtr(
                    dcl, reinterpret_cast<UInt32*>(const_cast<uint32_t*>(&statuses_[cell])));
        }
    }

    // Every branch is explicit: both alternates of a slot lead to the next
    // slot's selected alternate.
    for (uint32_t i = 0; i < ring; ++i) {
        const uint32_t next = (i + 1) % ring;
        NuDCLRef target = impl_->dcls[next * 2 + slotAlt[next]];
        (*impl_->pool)->SetDCLBranch(impl_->dcls[i * 2 + 0], target);
        (*impl_->pool)->SetDCLBranch(impl_->dcls[i * 2 + 1], target);
    }

    // Group bags: whichever alternate of the group-end slot runs updates
    // every DCL of its group (both alternates of every slot, itself and its
    // twin included). Only these carriers interrupt.
    const uint32_t groups = ring / group;
    for (uint32_t g = 0; g < groups; ++g) {
        const uint32_t first = g * group;
        const uint32_t last = first + group - 1;
        const bool callback =
            config.callbackGroups != 0 && ((g + 1) % config.callbackGroups) == 0;
        for (uint32_t alt = 0; alt < 2; ++alt) {
            NuDCLRef carrier = impl_->dcls[last * 2 + alt];
            CFMutableSetRef bag = CFSetCreateMutable(kCFAllocatorDefault, 0, nullptr);
            if (bag == nullptr) {
                error = "CFSetCreateMutable failed";
                return false;
            }
            for (uint32_t cell = first * 2; cell <= last * 2 + 1; ++cell) {
                CFSetAddValue(bag, impl_->dcls[cell]);
            }
            // Consumes the reference (IOFireWireLibIsoch.h:954).
            (*impl_->pool)->SetDCLUpdateList(carrier, bag);
            if (callback) {
                (*impl_->pool)->SetDCLRefcon(carrier, this);
                (*impl_->pool)->SetDCLCallback(carrier, &NuDclTxRingCallbackThunk);
            }
        }
    }

    IOVirtualRange bufferRange;
    bufferRange.address = reinterpret_cast<IOVirtualAddress>(impl_->buffer);
    bufferRange.length = impl_->bufferBytes;

    DCLCommand* program = (*impl_->pool)->GetProgram(impl_->pool);
    if (program == nullptr) {
        error = "NuDCL pool produced a null program";
        return false;
    }

    // Immediate start (startEvent/State/Mask all zero), proven at S400.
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
    if (impl_ == nullptr || impl_->pool == nullptr || index >= ringSlots_) {
        return false;
    }
    uint32_t alt = 0;
    if (bytes == altBytes_[1]) {
        alt = 1;
    } else if (bytes != altBytes_[0]) {
        return false;
    }
    const uint32_t prev = (index + ringSlots_ - 1) % ringSlots_;
    NuDCLRef target = impl_->dcls[index * 2 + alt];
    (*impl_->pool)->SetDCLBranch(impl_->dcls[prev * 2 + 0], target);
    (*impl_->pool)->SetDCLBranch(impl_->dcls[prev * 2 + 1], target);
    impl_->slotAlt[index] = static_cast<uint8_t>(alt);
    return true;
}

bool NuDclTxRing::CommitSlots(const uint32_t* indices, uint32_t count, std::string& error) {
    if (impl_ == nullptr || impl_->port == nullptr) {
        error = "CommitSlots called before Build";
        return false;
    }
    // Two predecessor DCLs per slot; the kernel refuses more than 64 DCLs
    // per Notify (IOFWUserIsochPort.cpp:1175).
    constexpr uint32_t kMaxSlotsPerNotify = 16;
    void* list[kMaxSlotsPerNotify * 2];
    uint32_t done = 0;
    while (done < count) {
        uint32_t n = 0;
        while (n < kMaxSlotsPerNotify && done + n < count) {
            const uint32_t index = indices[done + n];
            if (index >= ringSlots_) {
                error = "CommitSlots: slot index out of range";
                return false;
            }
            const uint32_t prev = (index + ringSlots_ - 1) % ringSlots_;
            list[n * 2 + 0] = impl_->dcls[prev * 2 + 0];
            list[n * 2 + 1] = impl_->dcls[prev * 2 + 1];
            ++n;
        }
        const IOReturn ret = (*impl_->port)
                                 ->Notify(impl_->port, kFWNuDCLModifyJumpNotification, list,
                                          n * 2);
        if (ret != kIOReturnSuccess) {
            char buf[128];
            std::snprintf(buf, sizeof(buf),
                          "Notify(kFWNuDCLModifyJumpNotification) failed (0x%08x)", ret);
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
    if (impl_ == nullptr || index >= impl_->slotAlt.size()) {
        return 0;
    }
    return altBytes_[impl_->slotAlt[index]];
}

uint32_t NuDclTxRing::TimestampAt(uint32_t index, uint32_t alt) const {
    if (timestamps_ == nullptr || index >= ringSlots_) {
        return kInvalidStamp;
    }
    return timestamps_[index * 2 + (alt & 1u)];
}

uint32_t NuDclTxRing::StatusAt(uint32_t index, uint32_t alt) const {
    if (statuses_ == nullptr || index >= ringSlots_) {
        return 0;
    }
    return statuses_[index * 2 + (alt & 1u)];
}

void NuDclTxRing::InvalidateStamps(uint32_t index) {
    if (timestamps_ == nullptr || index >= ringSlots_) {
        return;
    }
    timestamps_[index * 2 + 0] = kInvalidStamp;
    timestamps_[index * 2 + 1] = kInvalidStamp;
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
