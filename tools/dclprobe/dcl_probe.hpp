// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 ASFireWire Project
//
// dcl_probe.hpp — NuDCL isochronous transmit probe over IOFireWireLib.
//
// Answers the questions that decide whether ASFW's audio stack can sit on
// IOFireWireFamily's userspace isoch API instead of its own OHCI transport:
//
//   1. Do per-packet DCL timestamps land in shared memory and advance?
//   2. What is the timestamp encoding? (raw is reported; both plausible
//      decodings are printed rather than assumed)
//   3. Can a cadence-baked DCL ring transmit with zero Notify() in steady
//      state, so the hot path is buffer writes only?
//   4. How does callback delivery compare with polling?
//
// No ObjC, no blocks, no libdispatch: buildable by MacPorts GCC on 10.6/PPC
// and by clang on 10.15 from identical source.

#ifndef ASFW_DCLPROBE_DCL_PROBE_HPP
#define ASFW_DCLPROBE_DCL_PROBE_HPP

#include "wire_math.hpp"

#include <cstddef>
// C++98 fallback: the official-10.5.8 system toolchain (Xcode 3.x gcc) has no
// <cstdint>; <stdint.h> provides the same types there.
#if defined(__cplusplus) && __cplusplus >= 201103L
#include <cstdint>
#else
#include <stdint.h>
#endif
#include <string>

// UInt32, not uint32_t, for every word IOFireWireLib writes into our buffer.
// On 32-bit PowerPC UInt32 is `unsigned long` while uint32_t is `unsigned int`:
// same width, distinct types, so uint32_t* does not convert to UInt32* -- and
// reading through the wrong one would violate strict aliasing even though the
// sizes match. wire_math.hpp stays free of this and of every platform header.
//
// Via CFBase.h, not <MacTypes.h>: on 10.6 MacTypes.h is not a top-level header
// (it lives inside CoreServices/CarbonCore) and only became reachable that way
// in later SDKs. CFBase.h defines UInt8..SInt64 itself when __MACTYPES__ is not
// already set, so it is the one spelling that resolves on both targets.
#include <CoreFoundation/CFBase.h>

namespace dclprobe {

class DclProbe {
  public:
    DclProbe();
    ~DclProbe();

    /// Acquires the local FireWire node's device interface. Does not touch
    /// isochronous resources. `skipOpen` (S6, --no-open) leaves the node
    /// session-less, as the known-good client always is -- it never calls
    /// Open() (AVSCommon.cpp GetFireWireLocalNodeInterface); every UUID
    /// resolves to the same interface object in the userlib
    /// (IOFireWireLibDevice.cpp:174), so skipping Open() is the ONLY
    /// difference between the probe's session and AVS's.
    bool OpenBus(std::string& error, bool skipOpen);

    /// Allocates the shared buffer, builds the NuDCL ring with pre-baked
    /// cadence headers, and creates the local isoch port.
    bool BuildRing(const IsochConfig& config, std::string& error);

    /// Allocates an isoch channel, sets this port as talker, and starts it.
    bool StartTransmit(std::string& error);

    void StopTransmit();
    void CloseBus();

    // ---- polled, RT-safe accessors (no allocation, no locks) ----

    /// Volatile read of the timestamp written for ring slot `index`.
    uint32_t TimestampAt(uint32_t index) const;
    /// Volatile read of the status word written for ring slot `index`.
    uint32_t StatusAt(uint32_t index) const;

    uint32_t RingPackets() const { return ringPackets_; }
    const Cadence& GetCadence() const { return cadence_; }

    /// Payload writer used by the RT thread. Writes a recognisable pattern into
    /// the slot's audio region; deliberately does NOT call Notify(), which is
    /// the property under test.
    void FillSlotPayload(uint32_t index, uint32_t sequence);

    /// Times `iterations` Notify() round trips on a single DCL so the cost of
    /// a rate or cadence change can be quantified. Not called on the RT path.
    bool MeasureNotifyCost(uint32_t iterations, double& outMeanNs, std::string& error);

    /// Callback bookkeeping. 32-bit and single-writer on purpose: 64-bit
    /// atomics on 32-bit PPC would pull in libatomic for what is only a
    /// liveness count.
    uint32_t CallbackCount() const { return callbackCount_; }

    /// Diagnostics gathered during open, for the report header.
    const std::string& BusSummary() const { return busSummary_; }

    /// Bus generation, re-read on demand. Opening the local node user client
    /// provokes a bus reset, and a reset force-stops a running isoch channel --
    /// so a generation that moves between start and end explains a dead ring.
    /// Prints the library's own view of the program (ranges, branch, callback,
    /// timestamp pointer) plus the port's GetSupported result. Diagnostic only.
    void DumpProgram() const;

    uint32_t CurrentGeneration() const;
    uint32_t StartGeneration() const { return startGeneration_; }

    /// Force stops delivered by the kernel (bus reset, channel torn down, ...).
    /// Requires the run loop to be serviced, which is why the probe now always
    /// installs the callback dispatchers rather than only under --callbacks.
    uint32_t ForceStopCount() const { return forceStopCount_; }
    uint32_t LastStopCondition() const { return lastStopCondition_; }

    // ---- AVS-shape mode (S2) ----

    /// Times the overrun DCL's callback fired. Any nonzero value proves the
    /// program EXECUTED (the DMA engine reached the program's tail) -- in a
    /// parked-ring bisect that alone is a decisive datum.
    uint32_t OverrunCount() const { return overrunCount_; }

    /// Runtime Notify() failures from the segment re-aim path (run-loop
    /// thread), and the last failing IOReturn.
    uint32_t NotifyErrors() const { return notifyErrors_; }
    uint32_t LastNotifyError() const { return lastNotifyError_; }

    /// Pre-start Modify-notify sweep results (StartTransmit, AVS shape only).
    /// AVS treats sweep failures as log-and-continue, so the probe does too and
    /// reports them here instead of aborting.
    uint32_t SweepBatches() const;
    uint32_t SweepFailures() const;
    uint32_t FirstSweepError() const;

    /// Segment bookkeeping for the AVS-shape virtual ring. Called on the run
    /// loop thread by the DCL callback thunk; public for the same reason the
    /// counters are.
    void HandleSegmentBoundary();

    // ---- remote listener port (S5) ----

    /// Handler invocation counts on the AVS-style remote listener port. The
    /// userlib channel machinery calls these synchronously during
    /// AllocateChannel/Start/Stop -- nonzero counts prove the channel engaged
    /// the listener.
    uint32_t RemoteGetSupportedCalls() const;
    uint32_t RemoteAllocateCalls() const;
    uint32_t RemoteReleaseCalls() const;
    uint32_t RemoteStartCalls() const;
    uint32_t RemoteStopCalls() const;
    /// Channel number the AllocatePort handler saw; 0xFFFFFFFF until called.
    /// The first direct visibility into which channel the kernel picked.
    uint32_t RemoteChannel() const;
    /// Speed the AllocatePort handler saw (IOFWSpeed: 0..3 = S100..S800);
    /// 0xFFFFFFFF until called. Direct visibility into the negotiated
    /// transmit speed -- the S8 hypothesis instrument.
    uint32_t RemoteSpeed() const;

    /// Bookkeeping targets for the remote-port thunks (main-thread
    /// synchronous calls, not the run loop); public like the other counters.
    void NoteRemoteGetSupported();
    void NoteRemoteAllocate(uint32_t channel, uint32_t speed);
    void NoteRemoteRelease();
    void NoteRemoteStart();
    void NoteRemoteStop();

  private:
    struct Impl;
    Impl* impl_;

    // Mirrored out of Impl so the RT path never dereferences through the
    // CF plugin interfaces.
    volatile UInt32* timestamps_;
    volatile UInt32* statuses_;
    unsigned char* payloadBase_;
    std::size_t payloadStride_;
    uint32_t ringPackets_;
    Cadence cadence_;
    std::string busSummary_;
    uint32_t startGeneration_;

  public:
    // Written by the NuDCL callback thunk (single writer).
    volatile uint32_t callbackCount_;
    // Written by the channel force-stop handler (single writer).
    volatile uint32_t forceStopCount_;
    volatile uint32_t lastStopCondition_;
    // Written by the overrun DCL callback thunk (single writer).
    volatile uint32_t overrunCount_;
    // Written by HandleSegmentBoundary on the run-loop thread (single writer).
    volatile uint32_t notifyErrors_;
    volatile uint32_t lastNotifyError_;

  private:
    DclProbe(const DclProbe&);
    DclProbe& operator=(const DclProbe&);
};

} // namespace dclprobe

#endif // ASFW_DCLPROBE_DCL_PROBE_HPP
