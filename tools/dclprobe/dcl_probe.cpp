// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 ASFireWire Project

#include "dcl_probe.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include <AvailabilityMacros.h>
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

// "The maximum number of DCLs that can be passed in a Notify call" -- Apple's
// known-good NuDCL client, UniversalTransmitter.cpp:81. The kernel enforces 64
// (IOFWUserIsochPort.cpp:1175); AVS stays at 30 and so does the replica.
const uint32_t kMaxNuDCLsPerNotify = 30;

// 13 one-bits covering the full cycleCount field [24:12]: start on any
// 1-second boundary. AVSShared.h:101 (kFWAUniversalTransmitterNumStartupCycle-
// MatchBits = 13) built exactly this way in UniversalTransmitter.cpp:129-137.
const UInt32 kStartOnSecondMask = 0x01FFF000;

} // namespace

// ---------------------------------------------------------------------- Impl

struct DclProbe::Impl {
    io_service_t service;
    IOCFPlugInInterface** plugin;
    IOFireWireLibDeviceRef device;
    IOFireWireLibNuDCLPoolRef pool;
    IOFireWireLibLocalIsochPortRef port;
    IOFireWireLibIsochChannelRef channel;
    IOFireWireLibRemoteIsochPortRef remote; // S5, else null

    unsigned char* buffer;
    std::size_t bufferBytes;

    UInt32* headers; // ringPackets * 2 quadlets
    UInt32* mask;    // 2 quadlets, shared by every DCL
    unsigned char* overrunScratch; // 8-byte dummy range for the overrun DCL
    std::vector<NuDCLRef> dcls;
    std::vector<uint32_t> payloadBytes;

    // AVS-shape (S2) state. currentSegment and fillSequence are touched only
    // on the run-loop thread (segment callbacks are serialised there).
    NuDCLRef overrunDcl;
    uint32_t segmentCycles;
    uint32_t currentSegment;
    uint32_t fillSequence;
    uint32_t sweepBatches;
    uint32_t sweepFailures;
    uint32_t firstSweepError;

    // S5 remote-port handler bookkeeping. Written synchronously on the main
    // thread inside AllocateChannel/Start/Stop -- no concurrency.
    uint32_t remoteGetSupportedCalls;
    uint32_t remoteAllocateCalls;
    uint32_t remoteReleaseCalls;
    uint32_t remoteStartCalls;
    uint32_t remoteStopCalls;
    uint32_t remoteChannel;
    uint32_t remoteSpeed;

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
          remote(0),
          buffer(0),
          bufferBytes(0),
          headers(0),
          mask(0),
          overrunScratch(0),
          overrunDcl(0),
          segmentCycles(0),
          currentSegment(0),
          fillSequence(0),
          sweepBatches(0),
          sweepFailures(0),
          firstSweepError(0),
          remoteGetSupportedCalls(0),
          remoteAllocateCalls(0),
          remoteReleaseCalls(0),
          remoteStartCalls(0),
          remoteStopCalls(0),
          remoteChannel(0xFFFFFFFFu),
          remoteSpeed(0xFFFFFFFFu),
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
        // In AVS-shape mode the callback is not just a liveness signal: it is
        // the refill + virtual-ring re-aim engine. No-op in other modes.
        self->HandleSegmentBoundary();
    }
}

// Fires when the DMA engine runs off the program's tail into the overrun DCL.
// In the parked-ring bisect even one of these is a decisive datum: the program
// EXECUTED. (AVS reacts with a full stop/re-prepare/restart cycle,
// UniversalTransmitter.cpp:904-948; the probe only counts it and lets the ring
// die -- by that point the experiment has already answered.)
extern "C" void DclProbeOverrunThunk(void* refcon, NuDCLRef /*dcl*/) {
    DclProbe* self = static_cast<DclProbe*>(refcon);
    if (self != 0) {
        self->overrunCount_ = self->overrunCount_ + 1;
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

// ---- S5: AVS-style remote listener port handlers ----
//
// The userlib channel machinery calls these synchronously (AllocateChannel /
// Start / Stop, IOFireWireLibIsochChannel.cpp:163-277) -- they represent the
// "device" side and never touch the kernel. All five are installed, exactly
// like the known-good client (UniversalTransmitter.cpp:357-362).

extern "C" IOReturn DclProbeRemoteGetSupportedThunk(
    IOFireWireLibIsochPortRef interface, IOFWSpeed* outMaxSpeed,
    UInt64* outChanSupported) {
    DclProbe* self = static_cast<DclProbe*>((*interface)->GetRefCon(interface));
    if (self != 0) {
        self->NoteRemoteGetSupported();
    }
    // "No constraint": the talker's hardware speed decides (AVS returns its
    // configured xmitSpeed instead). Channel mask is AVS's any-channel value:
    // ~1ULL excludes bit 0 = channel 63 (UniversalTransmitter.cpp:834-838).
    *outMaxSpeed = kFWSpeedMaximum;
    *outChanSupported = ~1ULL;
    return kIOReturnSuccess;
}

extern "C" IOReturn DclProbeRemoteAllocateThunk(
    IOFireWireLibIsochPortRef interface, IOFWSpeed maxSpeed, UInt32 channel) {
    DclProbe* self = static_cast<DclProbe*>((*interface)->GetRefCon(interface));
    if (self != 0) {
        self->NoteRemoteAllocate(static_cast<uint32_t>(channel),
                                 static_cast<uint32_t>(maxSpeed));
    }
    return kIOReturnSuccess;
}

extern "C" IOReturn DclProbeRemoteReleaseThunk(IOFireWireLibIsochPortRef interface) {
    DclProbe* self = static_cast<DclProbe*>((*interface)->GetRefCon(interface));
    if (self != 0) {
        self->NoteRemoteRelease();
    }
    return kIOReturnSuccess;
}

extern "C" IOReturn DclProbeRemoteStartThunk(IOFireWireLibIsochPortRef interface) {
    DclProbe* self = static_cast<DclProbe*>((*interface)->GetRefCon(interface));
    if (self != 0) {
        self->NoteRemoteStart();
    }
    return kIOReturnSuccess;
}

extern "C" IOReturn DclProbeRemoteStopThunk(IOFireWireLibIsochPortRef interface) {
    DclProbe* self = static_cast<DclProbe*>((*interface)->GetRefCon(interface));
    if (self != 0) {
        self->NoteRemoteStop();
    }
    return kIOReturnSuccess;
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
      lastStopCondition_(0),
      overrunCount_(0),
      notifyErrors_(0),
      lastNotifyError_(0) {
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

bool DclProbe::OpenBus(std::string& error, bool skipOpen) {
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
        snprintf(buf, sizeof(buf),
                      "IOCreatePlugInInterfaceForService failed (0x%08x)", kr);
        error = buf;
        return false;
    }

    // v6 is the earliest interface UUID exposing CreateNuDCLPool in modern
    // SDK headers. The userlib hands back the SAME interface object for every
    // UUID it accepts (IOFireWireLibDevice.cpp:174), so on an SDK/userlib old
    // enough to predate the v6 constant (official 10.5.8) the ancient nub
    // UUID -- the one Apple's own AVS clients use -- binds the identical
    // vtable. Try v6 when the header has it, fall back to the nub UUID.
    HRESULT hr = E_NOINTERFACE;
#ifdef kIOFireWireDeviceInterfaceID_v6
    hr = (*impl_->plugin)
             ->QueryInterface(impl_->plugin,
                              CFUUIDGetUUIDBytes(kIOFireWireDeviceInterfaceID_v6),
                              reinterpret_cast<LPVOID*>(&impl_->device));
#endif
    if (hr != S_OK || impl_->device == 0) {
        hr = (*impl_->plugin)
                 ->QueryInterface(impl_->plugin,
                                  CFUUIDGetUUIDBytes(kIOFireWireNubInterfaceID),
                                  reinterpret_cast<LPVOID*>(&impl_->device));
    }
    if (hr != S_OK || impl_->device == 0) {
        error = "QueryInterface failed for both the v6 device and nub UUIDs";
        return false;
    }

    // S6 (--no-open): stay session-less like the known-good client, which
    // never calls Open() on the local node. All info calls and the isoch
    // objects below are exercised session-less by AVS, so a failure here
    // under --no-open is itself a datum, not a setup bug.
    if (!skipOpen) {
        const IOReturn ret = (*impl_->device)->Open(impl_->device);
        if (ret != kIOReturnSuccess) {
            char buf[128];
            snprintf(buf, sizeof(buf), "device Open() failed (0x%08x)", ret);
            error = buf;
            return false;
        }
        impl_->deviceOpen = true;
    }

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
    snprintf(summary, sizeof(summary),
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

    if (config.avsShape) {
        // The AVS shape is a specific whole: segment-end callbacks ARE the
        // refill/re-aim engine and the only DCLs decorated. Sub-flags that
        // contradict that would produce a shape nobody has ever validated --
        // exactly the misleading-replica hazard the bisect must avoid.
        if (config.minimalProgram || config.branchEveryDcl ||
            config.callbackEveryDcl || !config.enableCallbacks) {
            error = "--avs-shape conflicts with --minimal/--branch-all/"
                    "--callback-every/--no-callbacks: the AVS replica dictates "
                    "program topology and callback placement itself";
            return false;
        }
        if (config.groupPackets == 0) {
            error = "--avs-shape needs a nonzero --group (cycles per segment)";
            return false;
        }
        impl_->segmentCycles = config.groupPackets;
    }

    // A pre-baked ring is only seamless if its length is a whole number of
    // cadence periods -- that is the entire point of baking the headers. In
    // AVS-shape mode it must also split into whole segments.
    uint32_t ring = config.ringPackets;
    if (ring == 0) {
        ring = cadence_.periodPackets;
        while (ring < 64 ||
               (config.avsShape && (ring % impl_->segmentCycles) != 0)) {
            ring += cadence_.periodPackets;
            if (ring > 64000) { // 8 s of cycles; way past any sane geometry
                error = "could not derive a ring that is a whole number of "
                        "both cadence periods and segments; pick --ring/--group "
                        "explicitly";
                return false;
            }
        }
    }
    if ((ring % cadence_.periodPackets) != 0) {
        char buf[192];
        snprintf(buf, sizeof(buf),
                      "ring size %lu is not a multiple of the cadence period %lu; "
                      "a baked ring would drift",
                      static_cast<unsigned long>(ring),
                      static_cast<unsigned long>(cadence_.periodPackets));
        error = buf;
        return false;
    }
    if (config.avsShape) {
        if ((ring % impl_->segmentCycles) != 0) {
            char buf[192];
            snprintf(buf, sizeof(buf),
                          "ring size %lu is not a whole number of %lu-cycle "
                          "segments (--group); the AVS virtual ring needs equal "
                          "segments",
                          static_cast<unsigned long>(ring),
                          static_cast<unsigned long>(impl_->segmentCycles));
            error = buf;
            return false;
        }
        if (ring / impl_->segmentCycles < 2) {
            error = "--avs-shape needs at least 2 segments (the re-aim scheme "
                    "keeps one overrun tail per lap); increase --ring or "
                    "decrease --group";
            return false;
        }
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
    // Dummy 8-byte send range for the AVS-shape overrun DCL (AVS points its
    // overrun DCL at 8 bytes of the client buffer, UniversalTransmitter.cpp:
    // 372-373,419-422). Allocated unconditionally -- it is 16 bytes.
    const std::size_t overrunBytes = RoundUp(8, 16);
    const std::size_t payloadTotal = RoundUp(ring * payloadStride_, 4096);

    impl_->bufferBytes = RoundUp(headerBytes + maskBytes + stampBytes +
                                     statusBytes + overrunBytes + payloadTotal,
                                 4096);

    // posix_memalign arrived in 10.6. Pre-10.6 (official 10.5.8) falls back
    // to valloc: page-aligned like the posix_memalign(4096) call, freeable
    // with plain free() (the destructor's std::free stays valid), and as old
    // as the platform. Raw 1060 on purpose -- the 10.5 SDK's
    // AvailabilityMacros.h has no MAC_OS_X_VERSION_10_6 constant to compare
    // against. Both macros checked: MAX_ALLOWED < 1060 = building against a
    // pre-10.6 SDK (no declaration), MIN_REQUIRED < 1060 = deploying to a
    // pre-10.6 runtime (no symbol).
#if (MAC_OS_X_VERSION_MIN_REQUIRED < 1060) || (MAC_OS_X_VERSION_MAX_ALLOWED < 1060)
    void* raw = valloc(impl_->bufferBytes);
    if (raw == 0) {
        error = "valloc for the isoch buffer failed";
        return false;
    }
#else
    void* raw = 0;
    if (posix_memalign(&raw, 4096, impl_->bufferBytes) != 0 || raw == 0) {
        error = "posix_memalign for the isoch buffer failed";
        return false;
    }
#endif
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
    impl_->overrunScratch = impl_->buffer + offset;
    offset += overrunBytes;
    payloadBase_ = impl_->buffer + offset;

    uint32_t maskWords[2];
    BuildHeaderMask(config, maskWords);
    impl_->mask[0] = EncodeHeaderWord(maskWords[0], config.bigEndianHeaders);
    impl_->mask[1] = EncodeHeaderWord(maskWords[1], config.bigEndianHeaders);

    // The capacity lands in CFArrayCreateMutable, where a nonzero value is a
    // HARD limit (exceeding it is undefined behaviour per CF). AVS passes 0 =
    // unlimited (CreateNuDCLPool(nub, 0, ...)); AVS-shape mode allocates
    // ring + 1 DCLs (the overrun tail), so it must do the same.
    impl_->pool =
        (*impl_->device)
            ->CreateNuDCLPool(impl_->device, config.avsShape ? 0 : ring,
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

        // S3 (--dcl-flags): AVS sets these two flags on every DCL it ever
        // allocates, packet and overrun alike (UniversalTransmitter.cpp:387,
        // :433). Orthogonal to the shape so the bisect can attribute.
        if (config.dclFlags) {
            (*impl_->pool)->SetDCLFlags(dcl, kNuDCLDynamic | kNuDCLUpdateBeforeCallback);
        }

        // The user header is the one non-obvious thing this program does that
        // a textbook one would not. Being able to drop it bisects "the header
        // mechanism is wrong" from "the program never runs at all".
        if (!config.noUserHeader && !config.minimalProgram) {
            (*impl_->pool)->SetDCLUserHeaderPtr(dcl, &impl_->headers[i * 2], impl_->mask);
        }

        if (config.avsShape) {
            // Replicate the known-good decoration exactly: refcon on every
            // DCL; timestamp, update list {itself} and the callback ONLY on
            // segment-end DCLs; no status pointer anywhere (AVS TX never calls
            // SetDCLStatusPtr). UniversalTransmitter.cpp:390-410.
            (*impl_->pool)->SetDCLRefcon(dcl, this);
            const bool segmentEnd = ((i + 1) % impl_->segmentCycles) == 0;
            if (segmentEnd) {
                (*impl_->pool)->SetDCLTimeStampPtr(
                    dcl, const_cast<UInt32*>(&timestamps_[i]));
                CFMutableSetRef set = CFSetCreateMutable(kCFAllocatorDefault, 1, 0);
                if (set != 0) {
                    CFSetAddValue(set, dcl);
                    // Consumes the reference (IOFireWireLibIsoch.h:954).
                    (*impl_->pool)->SetDCLUpdateList(dcl, set);
                }
                (*impl_->pool)->SetDCLCallback(dcl, &DclProbeCallbackThunk);
            }
        } else {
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
    }

    // S2: the overrun DCL -- the program's terminating tail. A callback, no
    // successor, a throwaway 8-byte send range, and (like every AVS DCL) the
    // dynamic flags. No user header: AVS does not set one on its overrun DCL
    // (UniversalTransmitter.cpp:418-439).
    if (config.avsShape) {
        IOVirtualRange range;
        range.address = reinterpret_cast<IOVirtualAddress>(impl_->overrunScratch);
        range.length = 8;
        NuDCLSendPacketRef overrun =
            (*impl_->pool)->AllocateSendPacket(impl_->pool, 0, 1, &range);
        if (overrun == 0) {
            error = "AllocateSendPacket for the overrun DCL failed";
            return false;
        }
        impl_->overrunDcl = overrun;
        if (config.dclFlags) {
            (*impl_->pool)->SetDCLFlags(overrun, kNuDCLDynamic | kNuDCLUpdateBeforeCallback);
        }
        (*impl_->pool)->SetDCLRefcon(overrun, this);
        (*impl_->pool)->SetDCLCallback(overrun, &DclProbeOverrunThunk);
    }

    // Branch only where control flow LEAVES program order.
    //
    // A NuDCL's successor is implicitly the next DCL in pool allocation order
    // -- that is what S_FindDCLNextDCL exists for. An explicit branch is the
    // deviation, so the ring needs exactly one: the last DCL back to the first.
    // Setting a redundant branch on every DCL (the previous behaviour) makes
    // every entry a jump target and is not how the API is meant to be driven.
    //
    // AVS-shape mode sets NO branches here on purpose: the program handed to
    // CreateLocalIsochPort must be the open, unbranched chain AVS exports --
    // that exported shape is precisely suspect S2. Branches arrive in
    // StartTransmit, the way prepareForTransmit does it
    // (UniversalTransmitter.cpp:668-670).
    if (config.avsShape) {
        // no branches yet
    } else if (config.branchEveryDcl) {
        for (uint32_t i = 0; i < ring; ++i) {
            (*impl_->pool)->SetDCLBranch(impl_->dcls[i], impl_->dcls[(i + 1) % ring]);
        }
    } else {
        (*impl_->pool)->SetDCLBranch(impl_->dcls[ring - 1], impl_->dcls[0]);
    }

    for (uint32_t i = 0; i < ring; ++i) {
        FillSlotPayload(i, i);
    }
    impl_->fillSequence = ring; // segment refills continue the sequence

    IOVirtualRange bufferRange;
    bufferRange.address = reinterpret_cast<IOVirtualAddress>(impl_->buffer);
    bufferRange.length = impl_->bufferBytes;

    DCLCommand* program = (*impl_->pool)->GetProgram(impl_->pool);
    if (program == 0) {
        error = "NuDCL pool produced a null program";
        return false;
    }

    // Default startEvent/startState/startMask all zero: begin on the next
    // available cycle rather than on a cycle match. S1 (--start-on-second)
    // replicates the known-good client instead, which NEVER starts immediately:
    // kFWDCLCycleEvent / 0 / 0x01FFF000 arms the talker on the next 1-second
    // boundary (UniversalTransmitter.cpp:446-457; "13 bits means start on any
    // 1-second boundary", UniversalTransmitTest.cpp:156). The immediate-start
    // talker path is the corner no Apple client exercises.
    const UInt32 startEvent = config.startOnSecond ? kFWDCLCycleEvent : 0;
    const UInt32 startMask = config.startOnSecond ? kStartOnSecondMask : 0;
    impl_->port =
        (*impl_->device)
            ->CreateLocalIsochPort(impl_->device,
                                   true /* talking */,
                                   program,
                                   startEvent, 0, startMask,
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

    // S2 prepare step, replicating prepareForTransmit exactly
    // (UniversalTransmitter.cpp:645-708): aim each segment end at the next
    // segment, the last at the overrun DCL, then push the WHOLE program to the
    // kernel with Modify notifications in batches of <=30 -- the exported
    // program was unbranched, so this is what closes the chain. AVS treats a
    // failing Notify here as log-and-continue; the probe records instead of
    // aborting, and the report prints the outcome.
    if (impl_->config.avsShape) {
        const uint32_t segCycles = impl_->segmentCycles;
        const uint32_t nSeg = ringPackets_ / segCycles;
        for (uint32_t s = 0; s < nSeg; ++s) {
            NuDCLRef segEnd = impl_->dcls[(s + 1) * segCycles - 1];
            NuDCLRef target = (s + 1 == nSeg) ? impl_->overrunDcl
                                              : impl_->dcls[(s + 1) * segCycles];
            (*impl_->pool)->SetDCLBranch(segEnd, target);
        }
        impl_->currentSegment = 0;

        uint32_t done = 0;
        while (done < ringPackets_) {
            uint32_t batch = ringPackets_ - done;
            if (batch > kMaxNuDCLsPerNotify) {
                batch = kMaxNuDCLsPerNotify;
            }
            const IOReturn ret = (*impl_->port)
                                     ->Notify(impl_->port,
                                              kFWNuDCLModifyNotification,
                                              reinterpret_cast<void**>(&impl_->dcls[done]),
                                              batch);
            ++impl_->sweepBatches;
            if (ret != kIOReturnSuccess) {
                ++impl_->sweepFailures;
                if (impl_->firstSweepError == 0) {
                    impl_->firstSweepError = static_cast<uint32_t>(ret);
                }
            }
            done += batch;
        }
    }

    const uint32_t maxPacketBytes = static_cast<uint32_t>(payloadStride_);

    // S5 (--remote-port): an AVS-style remote isoch port joins the channel as
    // listener (UniversalTransmitter.cpp:342-362,483-487). It represents the
    // device side, lives entirely in the userlib, and installs all five
    // handlers; with it in place the channel's speed/channel selection flows
    // through GetSupported intersection exactly as in the known-good client.
    if (impl_->config.remotePort) {
        impl_->remote =
            (*impl_->device)
                ->CreateRemoteIsochPort(
                    impl_->device, false /* listening */,
                    CFUUIDGetUUIDBytes(kIOFireWireRemoteIsochPortInterfaceID));
        if (impl_->remote == 0) {
            error = "CreateRemoteIsochPort failed";
            return false;
        }
        IOFireWireLibIsochPortRef remoteBase =
            reinterpret_cast<IOFireWireLibIsochPortRef>(impl_->remote);
        (*impl_->remote)->SetRefCon(remoteBase, this);
        (*impl_->remote)->SetGetSupportedHandler(impl_->remote,
                                                 &DclProbeRemoteGetSupportedThunk);
        (*impl_->remote)->SetAllocatePortHandler(impl_->remote,
                                                 &DclProbeRemoteAllocateThunk);
        (*impl_->remote)->SetReleasePortHandler(impl_->remote,
                                                &DclProbeRemoteReleaseThunk);
        (*impl_->remote)->SetStartHandler(impl_->remote, &DclProbeRemoteStartThunk);
        (*impl_->remote)->SetStopHandler(impl_->remote, &DclProbeRemoteStopThunk);
    }

    // S8: preferred channel speed. Default kFWSpeedMaximum lets the userlib
    // negotiate up to the TALKER's hardware maximum -- S800 on FW800
    // controllers (G5 Shasta, FW800 minis), a speed no known-good NuDCL
    // client ever transmits at (IsocHammer: S400, AVS default: S100).
    // --speed pins it: 0..3 = kFWSpeed100MBit..kFWSpeed800MBit.
    IOFWSpeed prefSpeed = kFWSpeedMaximum;
    switch (impl_->config.speedCode) {
        case 0: prefSpeed = kFWSpeed100MBit; break;
        case 1: prefSpeed = kFWSpeed200MBit; break;
        case 2: prefSpeed = kFWSpeed400MBit; break;
        case 3: prefSpeed = kFWSpeed800MBit; break;
        default: break; // 0xFFFFFFFF = maximum
    }
    impl_->channel =
        (*impl_->device)
            ->CreateIsochChannel(impl_->device,
                                 true /* doIrm */,
                                 maxPacketBytes,
                                 prefSpeed,
                                 CFUUIDGetUUIDBytes(kIOFireWireIsochChannelInterfaceID));
    if (impl_->channel == 0) {
        error = "CreateIsochChannel failed";
        return false;
    }

    // Listener first, then talker -- AVS's order (UniversalTransmitter.cpp:
    // 483-487).
    IOReturn ret;
    if (impl_->remote != 0) {
        ret = (*impl_->channel)
                  ->AddListener(impl_->channel,
                                reinterpret_cast<IOFireWireLibIsochPortRef>(impl_->remote));
        if (ret != kIOReturnSuccess) {
            char buf[128];
            snprintf(buf, sizeof(buf), "AddListener failed (0x%08x)", ret);
            error = buf;
            return false;
        }
    }

    // The local isoch port interface shares a common prefix with the base isoch
    // port interface, so this cast is the documented usage pattern.
    ret = (*impl_->channel)
              ->SetTalker(impl_->channel,
                          reinterpret_cast<IOFireWireLibIsochPortRef>(impl_->port));
    if (ret != kIOReturnSuccess) {
        char buf[128];
        snprintf(buf, sizeof(buf), "SetTalker failed (0x%08x)", ret);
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
        snprintf(buf, sizeof(buf),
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
        snprintf(buf, sizeof(buf), "channel Start failed (0x%08x)", ret);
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
    if (impl_->remote != 0) {
        (*impl_->remote)->Release(impl_->remote);
        impl_->remote = 0;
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

uint32_t DclProbe::SweepBatches() const {
    return impl_ != 0 ? impl_->sweepBatches : 0;
}

uint32_t DclProbe::SweepFailures() const {
    return impl_ != 0 ? impl_->sweepFailures : 0;
}

uint32_t DclProbe::FirstSweepError() const {
    return impl_ != 0 ? impl_->firstSweepError : 0;
}

uint32_t DclProbe::RemoteGetSupportedCalls() const {
    return impl_ != 0 ? impl_->remoteGetSupportedCalls : 0;
}

uint32_t DclProbe::RemoteAllocateCalls() const {
    return impl_ != 0 ? impl_->remoteAllocateCalls : 0;
}

uint32_t DclProbe::RemoteReleaseCalls() const {
    return impl_ != 0 ? impl_->remoteReleaseCalls : 0;
}

uint32_t DclProbe::RemoteStartCalls() const {
    return impl_ != 0 ? impl_->remoteStartCalls : 0;
}

uint32_t DclProbe::RemoteStopCalls() const {
    return impl_ != 0 ? impl_->remoteStopCalls : 0;
}

uint32_t DclProbe::RemoteChannel() const {
    return impl_ != 0 ? impl_->remoteChannel : 0xFFFFFFFFu;
}

uint32_t DclProbe::RemoteSpeed() const {
    return impl_ != 0 ? impl_->remoteSpeed : 0xFFFFFFFFu;
}

void DclProbe::NoteRemoteGetSupported() {
    if (impl_ != 0) {
        ++impl_->remoteGetSupportedCalls;
    }
}

void DclProbe::NoteRemoteAllocate(uint32_t channel, uint32_t speed) {
    if (impl_ != 0) {
        ++impl_->remoteAllocateCalls;
        impl_->remoteChannel = channel;
        impl_->remoteSpeed = speed;
    }
}

void DclProbe::NoteRemoteRelease() {
    if (impl_ != 0) {
        ++impl_->remoteReleaseCalls;
    }
}

void DclProbe::NoteRemoteStart() {
    if (impl_ != 0) {
        ++impl_->remoteStartCalls;
    }
}

void DclProbe::NoteRemoteStop() {
    if (impl_ != 0) {
        ++impl_->remoteStopCalls;
    }
}

// AVS-shape segment engine, run on the run-loop thread when a segment-end DCL
// fires. Byte-for-byte the known-good client's callback choreography
// (UniversalTransmitter.cpp:1047-1102):
//   1. refill the just-transmitted segment,
//   2. aim its end DCL at the overrun DCL -- it becomes the new tail; the
//      branch change rides in the segment's full Modify notification because
//      the end DCL is part of that batch,
//   3. Modify-notify the whole segment (<=30 DCLs per call),
//   4. re-aim the PREVIOUS tail (last lap's overrun-pointing end) into this
//      segment's start with a jump-only ModifyJump notification of 1 DCL.
// Exactly one overrun tail stays alive at all times, one segment behind the
// hardware. Callbacks are assumed in segment order, as AVS assumes.
void DclProbe::HandleSegmentBoundary() {
    if (impl_ == 0 || impl_->pool == 0 || impl_->port == 0 ||
        !impl_->config.avsShape || impl_->overrunDcl == 0) {
        return;
    }
    const uint32_t segCycles = impl_->segmentCycles;
    const uint32_t nSeg = ringPackets_ / segCycles;
    const uint32_t seg = impl_->currentSegment;
    const uint32_t segStart = seg * segCycles;

    for (uint32_t c = 0; c < segCycles; ++c) {
        FillSlotPayload(segStart + c, impl_->fillSequence++);
    }

    (*impl_->pool)->SetDCLBranch(impl_->dcls[segStart + segCycles - 1],
                                 impl_->overrunDcl);

    uint32_t done = 0;
    while (done < segCycles) {
        uint32_t batch = segCycles - done;
        if (batch > kMaxNuDCLsPerNotify) {
            batch = kMaxNuDCLsPerNotify;
        }
        const IOReturn ret =
            (*impl_->port)
                ->Notify(impl_->port, kFWNuDCLModifyNotification,
                         reinterpret_cast<void**>(&impl_->dcls[segStart + done]),
                         batch);
        if (ret != kIOReturnSuccess) {
            notifyErrors_ = notifyErrors_ + 1;
            lastNotifyError_ = static_cast<uint32_t>(ret);
        }
        done += batch;
    }

    const uint32_t prevSeg = (seg + nSeg - 1) % nSeg;
    NuDCLRef prevEnd = impl_->dcls[(prevSeg + 1) * segCycles - 1];
    (*impl_->pool)->SetDCLBranch(prevEnd, impl_->dcls[segStart]);
    void* jumpList[1];
    jumpList[0] = prevEnd;
    const IOReturn jumpRet =
        (*impl_->port)
            ->Notify(impl_->port, kFWNuDCLModifyJumpNotification, jumpList, 1);
    if (jumpRet != kIOReturnSuccess) {
        notifyErrors_ = notifyErrors_ + 1;
        lastNotifyError_ = static_cast<uint32_t>(jumpRet);
    }

    impl_->currentSegment = (seg + 1 == nSeg) ? 0 : seg + 1;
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
            snprintf(buf, sizeof(buf), "Notify failed (0x%08x)", ret);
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
