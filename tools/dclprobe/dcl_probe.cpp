// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 ASFireWire Project

#include "dcl_probe.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOCFPlugIn.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/firewire/IOFireWireLib.h>
#include <IOKit/firewire/IOFireWireLibIsoch.h>
#include <mach/mach_time.h>

namespace dclprobe {
namespace {

std::size_t RoundUp(std::size_t value, std::size_t alignment) {
    return ((value + alignment - 1) / alignment) * alignment;
}

} // namespace

// ---------------------------------------------------------------------- Impl

struct DclProbe::Impl {
    io_service_t service;
    IOCFPlugInInterface** plugin;
    IOFireWireLibDeviceRef device;
    IOFireWireLibNuDCLPoolRef pool;
    IOFireWireLibLocalIsochPortRef port;
    IOFireWireLibIsochChannelRef channel;

    unsigned char* buffer;
    std::size_t bufferBytes;

    UInt32* headers; // ringPackets * 2 quadlets
    UInt32* mask;    // 2 quadlets, shared by every DCL
    std::vector<NuDCLRef> dcls;
    std::vector<uint32_t> payloadBytes;

    IsochConfig config;
    uint32_t framesPerPacket;
    bool deviceOpen;
    bool channelAllocated;
    bool channelStarted;

    Impl()
        : service(IO_OBJECT_NULL),
          plugin(0),
          device(0),
          pool(0),
          port(0),
          channel(0),
          buffer(0),
          bufferBytes(0),
          headers(0),
          mask(0),
          framesPerPacket(0),
          deviceOpen(false),
          channelAllocated(false),
          channelStarted(false) {}
};

// NuDCLCallback is `void (*)(void*, NuDCLRef)` -- refcon plus the DCL that
// fired. Do NOT confuse it with IOFWDCL::Callback (IOFWDCL.h:103), which is the
// kext-internal single-argument type and is not what the userspace pool takes.
//
// Either way it is a plain C function pointer, not a block, which is what makes
// the GCC path viable at all.
extern "C" void DclProbeCallbackThunk(void* refcon, NuDCLRef /*dcl*/) {
    DclProbe* self = static_cast<DclProbe*>(refcon);
    if (self != 0) {
        self->callbackCount_ = self->callbackCount_ + 1;
    }
}

// Delivered by the kernel when the channel is force-stopped -- most commonly a
// bus reset. Without this (and without a serviced run loop) a reset silently
// kills the channel and the ring simply stops, which is indistinguishable from
// "never started".
extern "C" void DclProbeForceStopThunk(IOFireWireLibIsochChannelRef channel,
                                       UInt32 stopCondition) {
    if (channel == 0) {
        return;
    }
    // The channel has its OWN SetRefCon/GetRefCon taking a channel ref
    // (IOFireWireLibIsoch.h:513,519) -- distinct from the port's pair inside
    // the IOFIREWIRELIBISOCHPORT_C_GUTS macro. No cast here; the SetTalker cast
    // elsewhere is a different situation and does not generalise.
    DclProbe* self = static_cast<DclProbe*>((*channel)->GetRefCon(channel));
    if (self != 0) {
        self->forceStopCount_ = self->forceStopCount_ + 1;
        self->lastStopCondition_ = static_cast<uint32_t>(stopCondition);
    }
}

// ----------------------------------------------------------------- lifecycle

DclProbe::DclProbe()
    : impl_(new Impl()),
      timestamps_(0),
      statuses_(0),
      payloadBase_(0),
      payloadStride_(0),
      ringPackets_(0),
      startGeneration_(0),
      callbackCount_(0),
      forceStopCount_(0),
      lastStopCondition_(0) {
    cadence_.valid = false;
    cadence_.periodPackets = 0;
    cadence_.dataPacketsPerPeriod = 0;
    cadence_.framesPerPeriod = 0;
}

DclProbe::~DclProbe() {
    StopTransmit();
    CloseBus();
    if (impl_ != 0) {
        if (impl_->buffer != 0) {
            std::free(impl_->buffer);
            impl_->buffer = 0;
        }
        delete impl_;
        impl_ = 0;
    }
}

bool DclProbe::OpenBus(std::string& error) {
    CFMutableDictionaryRef matching = IOServiceMatching("IOFireWireLocalNode");
    if (matching == 0) {
        error = "IOServiceMatching(IOFireWireLocalNode) returned null";
        return false;
    }

    // kIOMasterPortDefault works from 10.4 through current releases;
    // IOMainPort is 12.0+ and IOMasterPort() is deprecated, so the constant is
    // the portable choice for a tool that must build on both targets.
    impl_->service = IOServiceGetMatchingService(kIOMasterPortDefault, matching);
    if (impl_->service == IO_OBJECT_NULL) {
        error = "no IOFireWireLocalNode found (is a FireWire controller present?)";
        return false;
    }

    SInt32 score = 0;
    const kern_return_t kr = IOCreatePlugInInterfaceForService(
        impl_->service, kIOFireWireLibTypeID, kIOCFPlugInInterfaceID,
        &impl_->plugin, &score);
    if (kr != KERN_SUCCESS || impl_->plugin == 0) {
        char buf[128];
        std::snprintf(buf, sizeof(buf),
                      "IOCreatePlugInInterfaceForService failed (0x%08x)", kr);
        error = buf;
        return false;
    }

    // v6 is the earliest interface exposing CreateNuDCLPool and is present on
    // both targets. Asking for the lowest sufficient version keeps this source
    // compiling against the 10.6 SDK, which predates v8/v9.
    const HRESULT hr =
        (*impl_->plugin)
            ->QueryInterface(impl_->plugin,
                             CFUUIDGetUUIDBytes(kIOFireWireDeviceInterfaceID_v6),
                             reinterpret_cast<LPVOID*>(&impl_->device));
    if (hr != S_OK || impl_->device == 0) {
        error = "QueryInterface(kIOFireWireDeviceInterfaceID_v6) failed";
        return false;
    }

    const IOReturn ret = (*impl_->device)->Open(impl_->device);
    if (ret != kIOReturnSuccess) {
        char buf[128];
        std::snprintf(buf, sizeof(buf), "device Open() failed (0x%08x)", ret);
        error = buf;
        return false;
    }
    impl_->deviceOpen = true;

    UInt32 generation = 0;
    UInt16 nodeID = 0;
    UInt32 cycleTime = 0;
    (*impl_->device)->GetBusGeneration(impl_->device, &generation);
    (*impl_->device)->GetLocalNodeIDWithGeneration(impl_->device, generation, &nodeID);
    (*impl_->device)->GetCycleTime(impl_->device, &cycleTime);

    startGeneration_ = static_cast<uint32_t>(generation);

    // Both dispatchers, unconditionally. The isoch one carries NuDCL callbacks;
    // the base one carries async replies including the channel force-stop
    // notification. Installing only the isoch one (the previous behaviour) meant
    // a bus-reset force stop was never delivered and the ring went quiet with
    // every call still reporting success.
    (*impl_->device)->AddCallbackDispatcherToRunLoop(impl_->device, CFRunLoopGetCurrent());
    (*impl_->device)->AddIsochCallbackDispatcherToRunLoop(impl_->device, CFRunLoopGetCurrent());

    char summary[256];
    std::snprintf(summary, sizeof(summary),
                  "generation=%lu localNodeID=0x%04x cycleTime=0x%08lx",
                  static_cast<unsigned long>(generation),
                  static_cast<unsigned>(nodeID),
                  static_cast<unsigned long>(cycleTime));
    busSummary_ = summary;
    return true;
}

bool DclProbe::BuildRing(const IsochConfig& config, std::string& error) {
    if (impl_->device == 0) {
        error = "BuildRing called before OpenBus";
        return false;
    }

    impl_->config = config;
    impl_->framesPerPacket = EffectiveFramesPerDataPacket(config);
    cadence_ = ComputeCadence(config);
    if (!cadence_.valid) {
        error = "no valid cadence for this rate and frames-per-packet "
                "(a cycle carries at most one packet)";
        return false;
    }

    // A pre-baked ring is only seamless if its length is a whole number of
    // cadence periods -- that is the entire point of baking the headers.
    uint32_t ring = config.ringPackets;
    if (ring == 0) {
        ring = cadence_.periodPackets;
        while (ring < 64) {
            ring += cadence_.periodPackets;
        }
    }
    if ((ring % cadence_.periodPackets) != 0) {
        char buf[192];
        std::snprintf(buf, sizeof(buf),
                      "ring size %lu is not a multiple of the cadence period %lu; "
                      "a baked ring would drift",
                      static_cast<unsigned long>(ring),
                      static_cast<unsigned long>(cadence_.periodPackets));
        error = buf;
        return false;
    }
    ringPackets_ = ring;

    const uint32_t dataBytes =
        kCipHeaderBytes + impl_->framesPerPacket * config.channels * kBytesPerSample;
    payloadStride_ = RoundUp(dataBytes, 16);

    // One allocation holds headers, mask, timestamps, statuses and payload, so
    // a single IOVirtualRange covers everything the kernel must map -- the
    // timestamp and status pointers have to live in mapped memory.
    const std::size_t headerBytes = RoundUp(ring * 2 * sizeof(UInt32), 16);
    const std::size_t maskBytes = RoundUp(2 * sizeof(UInt32), 16);
    const std::size_t stampBytes = RoundUp(ring * sizeof(UInt32), 16);
    const std::size_t statusBytes = RoundUp(ring * sizeof(UInt32), 16);
    const std::size_t payloadTotal = RoundUp(ring * payloadStride_, 4096);

    impl_->bufferBytes = RoundUp(
        headerBytes + maskBytes + stampBytes + statusBytes + payloadTotal, 4096);

    void* raw = 0;
    if (posix_memalign(&raw, 4096, impl_->bufferBytes) != 0 || raw == 0) {
        error = "posix_memalign for the isoch buffer failed";
        return false;
    }
    impl_->buffer = static_cast<unsigned char*>(raw);
    std::memset(impl_->buffer, 0, impl_->bufferBytes);

    std::size_t offset = 0;
    impl_->headers = reinterpret_cast<UInt32*>(impl_->buffer + offset);
    offset += headerBytes;
    impl_->mask = reinterpret_cast<UInt32*>(impl_->buffer + offset);
    offset += maskBytes;
    timestamps_ = reinterpret_cast<volatile UInt32*>(impl_->buffer + offset);
    offset += stampBytes;
    statuses_ = reinterpret_cast<volatile UInt32*>(impl_->buffer + offset);
    offset += statusBytes;
    payloadBase_ = impl_->buffer + offset;

    uint32_t maskWords[2];
    BuildHeaderMask(config, maskWords);
    impl_->mask[0] = EncodeHeaderWord(maskWords[0], config.bigEndianHeaders);
    impl_->mask[1] = EncodeHeaderWord(maskWords[1], config.bigEndianHeaders);

    impl_->pool =
        (*impl_->device)
            ->CreateNuDCLPool(impl_->device, ring,
                              CFUUIDGetUUIDBytes(kIOFireWireNuDCLPoolInterfaceID));
    if (impl_->pool == 0) {
        error = "CreateNuDCLPool failed";
        return false;
    }

    impl_->dcls.assign(ring, static_cast<NuDCLRef>(0));
    impl_->payloadBytes.assign(ring, 0);

    for (uint32_t i = 0; i < ring; ++i) {
        const uint32_t bytes = SlotPayloadBytes(config, i);
        impl_->payloadBytes[i] = bytes;

        IOVirtualRange range;
        range.address =
            reinterpret_cast<IOVirtualAddress>(payloadBase_ + i * payloadStride_);
        range.length = bytes;

        NuDCLSendPacketRef dcl =
            (*impl_->pool)->AllocateSendPacket(impl_->pool, 0, 1, &range);
        if (dcl == 0) {
            error = "AllocateSendPacket failed";
            return false;
        }
        impl_->dcls[i] = dcl;

        uint32_t words[2];
        BuildHeaderWords(config, bytes, words);
        impl_->headers[i * 2 + 0] = EncodeHeaderWord(words[0], config.bigEndianHeaders);
        impl_->headers[i * 2 + 1] = EncodeHeaderWord(words[1], config.bigEndianHeaders);

        // The user header is the one non-obvious thing this program does that
        // a textbook one would not. Being able to drop it bisects "the header
        // mechanism is wrong" from "the program never runs at all".
        if (!config.noUserHeader && !config.minimalProgram) {
            (*impl_->pool)->SetDCLUserHeaderPtr(dcl, &impl_->headers[i * 2], impl_->mask);
        }
        if (!config.minimalProgram) {
            (*impl_->pool)->SetDCLTimeStampPtr(dcl, const_cast<UInt32*>(&timestamps_[i]));
            (*impl_->pool)->SetDCLStatusPtr(dcl, const_cast<UInt32*>(&statuses_[i]));
        }

        const bool wantCallback =
            config.enableCallbacks &&
            (config.callbackEveryDcl ||
             (config.groupPackets != 0 && ((i + 1) % config.groupPackets) == 0));
        if (wantCallback) {
            (*impl_->pool)->SetDCLRefcon(dcl, this);
            (*impl_->pool)->SetDCLCallback(dcl, &DclProbeCallbackThunk);
        }

        // An update list tells the kernel which DCLs to refresh when this one
        // runs. No DCL here has ever had one, and both of the probe's liveness
        // signals (timestamp writes and callbacks) are kernel-side refreshes --
        // so they could both be dark for the same reason while the ring is
        // transmitting perfectly well. {itself} is the minimal "refresh me".
        if (config.selfUpdateList && !config.minimalProgram) {
            CFMutableSetRef set = CFSetCreateMutable(kCFAllocatorDefault, 1, 0);
            if (set != 0) {
                CFSetAddValue(set, dcl);
                // Consumes the reference (IOFireWireLibIsoch.h:954).
                (*impl_->pool)->SetDCLUpdateList(dcl, set);
            }
        }
    }

    // Branch only where control flow LEAVES program order.
    //
    // A NuDCL's successor is implicitly the next DCL in pool allocation order
    // -- that is what S_FindDCLNextDCL exists for. An explicit branch is the
    // deviation, so the ring needs exactly one: the last DCL back to the first.
    // Setting a redundant branch on every DCL (the previous behaviour) makes
    // every entry a jump target and is not how the API is meant to be driven.
    if (config.branchEveryDcl) {
        for (uint32_t i = 0; i < ring; ++i) {
            (*impl_->pool)->SetDCLBranch(impl_->dcls[i], impl_->dcls[(i + 1) % ring]);
        }
    } else {
        (*impl_->pool)->SetDCLBranch(impl_->dcls[ring - 1], impl_->dcls[0]);
    }

    for (uint32_t i = 0; i < ring; ++i) {
        FillSlotPayload(i, i);
    }

    IOVirtualRange bufferRange;
    bufferRange.address = reinterpret_cast<IOVirtualAddress>(impl_->buffer);
    bufferRange.length = impl_->bufferBytes;

    DCLCommand* program = (*impl_->pool)->GetProgram(impl_->pool);
    if (program == 0) {
        error = "NuDCL pool produced a null program";
        return false;
    }

    // startEvent/startState/startMask all zero: begin on the next available
    // cycle rather than on a cycle match. Cycle-matched start is a separate
    // question and is deliberately not mixed into this measurement.
    impl_->port =
        (*impl_->device)
            ->CreateLocalIsochPort(impl_->device,
                                   true /* talking */,
                                   program,
                                   0, 0, 0,
                                   0, 0,
                                   &bufferRange, 1,
                                   CFUUIDGetUUIDBytes(kIOFireWireLocalIsochPortInterfaceID));
    if (impl_->port == 0) {
        error = "CreateLocalIsochPort failed";
        return false;
    }

    return true;
}

bool DclProbe::StartTransmit(std::string& error) {
    if (impl_->port == 0) {
        error = "StartTransmit called before BuildRing";
        return false;
    }

    const uint32_t maxPacketBytes = static_cast<uint32_t>(payloadStride_);

    impl_->channel =
        (*impl_->device)
            ->CreateIsochChannel(impl_->device,
                                 true /* doIrm */,
                                 maxPacketBytes,
                                 kFWSpeedMaximum,
                                 CFUUIDGetUUIDBytes(kIOFireWireIsochChannelInterfaceID));
    if (impl_->channel == 0) {
        error = "CreateIsochChannel failed";
        return false;
    }

    // The local isoch port interface shares a common prefix with the base isoch
    // port interface, so this cast is the documented usage pattern.
    IOReturn ret =
        (*impl_->channel)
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
    (*impl_->channel)->SetChannelForceStopHandler(impl_->channel, &DclProbeForceStopThunk);
    if (!(*impl_->channel)->TurnOnNotification(impl_->channel)) {
        error = "TurnOnNotification failed -- force stops would go unnoticed";
        return false;
    }

    ret = (*impl_->channel)->AllocateChannel(impl_->channel);
    if (ret != kIOReturnSuccess) {
        char buf[176];
        std::snprintf(buf, sizeof(buf),
                      "AllocateChannel failed (0x%08x) -- no IRM on the bus, or "
                      "no free isoch channel",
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

void DclProbe::StopTransmit() {
    if (impl_ == 0) {
        return;
    }
    if (impl_->channel != 0) {
        if (impl_->channelStarted) {
            (*impl_->channel)->Stop(impl_->channel);
            impl_->channelStarted = false;
        }
        if (impl_->channelAllocated) {
            (*impl_->channel)->ReleaseChannel(impl_->channel);
            impl_->channelAllocated = false;
        }
        (*impl_->channel)->Release(impl_->channel);
        impl_->channel = 0;
    }
    if (impl_->port != 0) {
        (*impl_->port)->Release(impl_->port);
        impl_->port = 0;
    }
    if (impl_->pool != 0) {
        (*impl_->pool)->Release(impl_->pool);
        impl_->pool = 0;
    }
}

void DclProbe::CloseBus() {
    if (impl_ == 0) {
        return;
    }
    if (impl_->device != 0) {
        if (impl_->deviceOpen) {
            (*impl_->device)->Close(impl_->device);
            impl_->deviceOpen = false;
        }
        (*impl_->device)->Release(impl_->device);
        impl_->device = 0;
    }
    if (impl_->plugin != 0) {
        IODestroyPlugInInterface(impl_->plugin);
        impl_->plugin = 0;
    }
    if (impl_->service != IO_OBJECT_NULL) {
        IOObjectRelease(impl_->service);
        impl_->service = IO_OBJECT_NULL;
    }
}

void DclProbe::DumpProgram() const {
    if (impl_ == 0 || impl_->pool == 0) {
        return;
    }
    // NuDCL::Print uses fprintf, so this works in a release library -- it is
    // the library's own view of what our SetDCL* calls actually recorded.
    std::printf("\n-- DCL program as the library sees it --\n");
    // Include a DCL that is supposed to carry a callback: the previous dump
    // showed only indices 0,1,2 and last, none of which is a group boundary,
    // so it could not confirm SetDCLCallback had landed anywhere.
    uint32_t idx[4];
    unsigned n = 0;
    idx[n++] = 0;
    idx[n++] = 1;
    const uint32_t cbIndex =
        impl_->config.groupPackets != 0 ? impl_->config.groupPackets - 1 : 2;
    if (cbIndex < ringPackets_) {
        idx[n++] = cbIndex;
    }
    idx[n++] = ringPackets_ - 1;
    for (unsigned k = 0; k < n; ++k) {
        std::printf("  [%lu]%s\n", static_cast<unsigned long>(idx[k]),
                    idx[k] == cbIndex ? "  <- expected to carry a callback" : "");
        std::fflush(stdout);
        (*impl_->pool)->PrintDCL(impl_->dcls[idx[k]]);
        std::fflush(stdout);
    }

    if (impl_->port != 0) {
        IOFWSpeed speed = kFWSpeedInvalid;
        UInt64 chans = 0;
        const IOReturn ret = (*impl_->port)
                                 ->GetSupported(reinterpret_cast<IOFireWireLibIsochPortRef>(impl_->port),
                                                &speed, &chans);
        std::printf("  port GetSupported: ret=0x%08x speed=%d channels=0x%016llx\n",
                    ret, static_cast<int>(speed),
                    static_cast<unsigned long long>(chans));
        std::printf("  (a zero channel mask or an error here means the port "
                    "object is not viable)\n");
    }
}

uint32_t DclProbe::CurrentGeneration() const {
    if (impl_ == 0 || impl_->device == 0) {
        return 0;
    }
    UInt32 generation = 0;
    (*impl_->device)->GetBusGeneration(impl_->device, &generation);
    return static_cast<uint32_t>(generation);
}

// -------------------------------------------------------------- RT-safe path

uint32_t DclProbe::TimestampAt(uint32_t index) const {
    if (timestamps_ == 0 || index >= ringPackets_) {
        return 0;
    }
    return timestamps_[index];
}

uint32_t DclProbe::StatusAt(uint32_t index) const {
    if (statuses_ == 0 || index >= ringPackets_) {
        return 0;
    }
    return statuses_[index];
}

void DclProbe::FillSlotPayload(uint32_t index, uint32_t sequence) {
    if (payloadBase_ == 0 || index >= ringPackets_) {
        return;
    }
    unsigned char* slot = payloadBase_ + index * payloadStride_;
    const uint32_t bytes = impl_->payloadBytes[index];

    // Minimal plausible CIP header so a bus analyser trace stays readable.
    // IEC 61883-1: two quadlets, big-endian on the wire.
    const uint32_t dbs = impl_->config.channels;
    const uint32_t dbc = sequence & 0xFFu;
    const uint32_t cip0 = ((dbs & 0xFFu) << 16) | dbc;
    const uint32_t cip1 = 0x90000000u | (0x02u << 16); // FMT=AM824, FDF placeholder

    const bool hostLE = HostIsLittleEndian();
    const uint32_t cip0Wire = hostLE ? ByteSwap32(cip0) : cip0;
    const uint32_t cip1Wire = hostLE ? ByteSwap32(cip1) : cip1;
    std::memcpy(slot + 0, &cip0Wire, 4);
    std::memcpy(slot + 4, &cip1Wire, 4);

    if (bytes > kCipHeaderBytes) {
        // Recognisable ramp: enough to see continuity on an analyser without
        // pretending to be real audio.
        unsigned char* audio = slot + kCipHeaderBytes;
        const uint32_t audioBytes = bytes - kCipHeaderBytes;
        for (uint32_t b = 0; b < audioBytes; ++b) {
            audio[b] = static_cast<unsigned char>((sequence + b) & 0xFF);
        }
    }
}

bool DclProbe::MeasureNotifyCost(uint32_t iterations, double& outMeanNs,
                                 std::string& error) {
    outMeanNs = 0.0;
    if (impl_->port == 0 || impl_->dcls.empty() || iterations == 0) {
        error = "MeasureNotifyCost called before the ring was built";
        return false;
    }

    mach_timebase_info_data_t tb;
    std::memset(&tb, 0, sizeof(tb));
    if (mach_timebase_info(&tb) != KERN_SUCCESS || tb.denom == 0) {
        error = "mach_timebase_info failed";
        return false;
    }

    void* list[1];
    list[0] = impl_->dcls[0];

    const uint64_t start = mach_absolute_time();
    for (uint32_t i = 0; i < iterations; ++i) {
        // Rewrite the length field, then push the change. This is the exact
        // operation a rate or cadence change would perform.
        uint32_t words[2];
        BuildHeaderWords(impl_->config, impl_->payloadBytes[0], words);
        impl_->headers[1] = EncodeHeaderWord(words[1], impl_->config.bigEndianHeaders);

        const IOReturn ret =
            (*impl_->port)->Notify(impl_->port, kFWNuDCLModifyNotification, list, 1);
        if (ret != kIOReturnSuccess) {
            char buf[128];
            std::snprintf(buf, sizeof(buf), "Notify failed (0x%08x)", ret);
            error = buf;
            return false;
        }
    }
    const uint64_t elapsed = mach_absolute_time() - start;
    const double elapsedNs =
        (static_cast<double>(elapsed) * static_cast<double>(tb.numer)) /
        static_cast<double>(tb.denom);
    outMeanNs = elapsedNs / static_cast<double>(iterations);
    return true;
}

} // namespace dclprobe
