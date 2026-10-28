// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 ASFireWire Project
//
// NuDclTxRing.hpp -- payload-opaque NuDCL isochronous transmit ring for the
// legacy-macOS port (10.6 PPC / 10.15 x86_64), over IOFireWireLib.
//
// This is the productized form of the design package tools/dclprobe proved on
// 10.5.8/PPC and 10.15/x86_64 (tools/dclprobe/AVS_DIFF.md, "PROBE COMPLETE" +
// "10.15 mini confirmation"): a compile-time-closed cadence ring, immediate
// start, zero Notify() in steady state, kNuDCLDynamic |
// kNuDCLUpdateBeforeCallback + an update list of {itself} + a timestamp
// pointer on every DCL (per-packet CYCLE_TIMER stamps in shared memory are
// the hot path's progress oracle), and the transmit speed PINNED AT S400 --
// never kFWSpeedMaximum, which negotiates to the talker's hardware maximum
// and on FW800-class controllers lands on AppleFWOHCI's userspace S800 IT
// path, which neither arms nor tears down cleanly (the teardown poisons
// every subsequent isoch client until reboot; see AVS_DIFF.md "ROOT CAUSE
// FOUND"). FireWire audio is an S400 world, so the pin costs nothing.
//
// Layer boundary (CLAUDE.md): this is transport. It carries per-slot buffers,
// byte lengths, timestamps and channel lifecycle, and knows NOTHING of CIP /
// AM824 / audio. The content side (tools/legacyaudio's encoder) writes fully
// framed payloads into the slots it exposes.
//
// No ObjC, no blocks, no libdispatch -- same toolchain constraints as
// tools/dclprobe and Async/Legacy/FireWireLibBusImpl.

#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace ASFW::Isoch::Legacy {

struct NuDclTxRingConfig {
    /// Total DCLs in the ring. Must be a whole number of the content
    /// cadence's periods -- the caller (who owns cadence knowledge) is
    /// responsible; the ring only checks basic sanity.
    uint32_t ringSlots{0};

    /// A liveness callback fires on every groupSlots-th DCL (0 = none).
    /// Callbacks are NOT part of the hot path; they only feed
    /// CallbackCount() so a supervising loop can detect a dead ring.
    uint32_t groupSlots{0};

    /// Per-slot payload byte length, size() == ringSlots. Slot buffers are
    /// allocated at a common stride (max length rounded up); the DCL send
    /// range of slot i covers exactly slotBytes[i] bytes.
    std::vector<uint32_t> slotBytes;

    /// Attach the isoch callback dispatcher to the current run loop during
    /// Build (default: the original single-session behavior). A dispatcher
    /// attaches once per device interface per process; sessions that rebuild
    /// rings (M2.7 bus-reset recovery) attach it once at session setup and
    /// pass false for every ring after the first.
    bool attachIsochDispatcher{true};
};

/// One NuDCL transmit ring on one IOFireWireLib device interface.
///
/// Threading: Build/Start/Stop must be called on the run-loop thread the
/// backing device interface's dispatchers are attached to (the same thread
/// that called FireWireLibBusImpl::Open()). SlotPayload/TimestampAt/
/// CallbackCount are safe from a real-time thread while the ring runs --
/// they touch only mirrored pointers, never the CF plugin interfaces.
///
/// Lifecycle: a ring object is ONE-SHOT -- Build once, Start once, Stop (or
/// destroy). Build refuses a second call: rebuilding in place would leak the
/// ring buffer and dangle the RT-mirrored pointers under a live filler.
/// Recovery after a bus reset constructs a fresh ring object (M2.7 plan,
/// decision 9).
class NuDclTxRing {
  public:
    NuDclTxRing();
    ~NuDclTxRing();

    NuDclTxRing(const NuDclTxRing&) = delete;
    NuDclTxRing& operator=(const NuDclTxRing&) = delete;

    // Defined only in the .cpp (Apple types can't appear in this header).
    // Public so the .cpp's extern-C remote-port thunks can name it -- the
    // same rule FireWireLibBusImpl.hpp documents for its Impl.
    struct Impl;

    /// Builds the shared buffer, the NuDCL program and the local isoch port.
    ///
    /// @param deviceInterface  The backend's IOFireWireLibDeviceRef, passed as
    ///   void* so Apple types stay out of this header (same rule as
    ///   FireWireLibBusImpl.hpp). Use FireWireLibBusImpl::LocalDeviceInterface()
    ///   -- sharing the backend's interface guarantees the ring rides the SAME
    ///   controller that discovered the target device (a two-controller Mac
    ///   has independent buses; see the M1 E2 multi-controller lesson), and
    ///   this call attaches the isoch callback dispatcher to the current
    ///   thread's run loop alongside the backend's existing dispatcher.
    ///   The ring does NOT own the interface; it must outlive the ring.
    [[nodiscard]] bool Build(void* deviceInterface, const NuDclTxRingConfig& config,
                             std::string& error);

    /// Creates the remote listener port + isoch channel (doIRM, S400 pinned),
    /// allocates channel + bandwidth, and starts the talker immediately.
    /// After success AllocatedChannel()/NegotiatedSpeed() are valid.
    [[nodiscard]] bool Start(std::string& error);

    /// Stops and releases channel, ports and pool (idempotent). The proven
    /// teardown order from dclprobe: Stop -> ReleaseChannel -> release refs.
    void Stop();

    // ---- runtime slot reshaping (run-loop thread; M2.8 decision 3) ----
    //
    // The replay-slaved cadence changes a slot between its data and empty
    // shape about once per second per 100 ppm of host/device clock offset.
    // The mechanism is Apple's own: UniversalTransmitter programs new ranges
    // into each DCL of a segment with SetDCLRanges (UniversalTransmitter.cpp:
    // 804) and pushes them with Notify(kFWNuDCLModifyNotification) in
    // batches of kMaxNuDCLsPerNotify=30 (:1061-1075); the kernel re-imports
    // the DCL (IOFWUserIsochPort.cpp:1187 importUserDCL). The caller must
    // only touch slots the DMA has already passed this lap (track by stamp
    // change, as the filler does) and finish well before it comes around
    // again -- a late reshape transmits the new payload at the old length.

    /// Sets slot `index`'s send range to `bytes` (<= the common stride;
    /// the buffer itself is untouched). Takes effect on the wire only after
    /// a NotifyModified() that includes the slot. Never from the RT thread.
    [[nodiscard]] bool SetSlotBytes(uint32_t index, uint32_t bytes);

    /// Pushes the given slots' DCL state (ranges) to the kernel. May be
    /// called between Build and Start as well (AVS's pre-start sweep).
    [[nodiscard]] bool NotifyModified(const uint32_t* indices, uint32_t count,
                                      std::string& error);

    // ---- RT-safe accessors (no allocation, no locks, no CF) ----

    /// Base of slot `index`'s payload buffer (stride-spaced, writable).
    [[nodiscard]] uint8_t* SlotPayload(uint32_t index);
    [[nodiscard]] uint32_t SlotBytes(uint32_t index) const;

    /// Volatile read of the kernel-written timestamp for slot `index`.
    /// Encoding (proven on both targets): full CYCLE_TIMER --
    /// seconds[31:25] | cycle[24:12] | offset[11:0], offset cycle-quantized
    /// to zero. 0 means "not yet written this lap" only if the caller
    /// zeroes stamps itself; the kernel never writes 0... except at cycle
    /// wrap, so track progress by CHANGE, not by zero-ness.
    [[nodiscard]] uint32_t TimestampAt(uint32_t index) const;

    [[nodiscard]] uint32_t RingSlots() const { return ringSlots_; }

    /// Group-callback liveness counter (single writer: run-loop thread).
    [[nodiscard]] uint32_t CallbackCount() const { return callbackCount_; }

    // ---- status (run-loop / supervising thread) ----

    /// Force stops delivered by the kernel (bus reset, channel torn down).
    /// Needs the run loop serviced to advance.
    [[nodiscard]] uint32_t ForceStopCount() const { return forceStopCount_; }
    [[nodiscard]] uint32_t LastStopCondition() const { return lastStopCondition_; }

    /// Channel number the kernel allocated (via the remote listener port's
    /// AllocatePort handler); 0xFFFFFFFF until Start() succeeded.
    [[nodiscard]] uint32_t AllocatedChannel() const;
    /// Negotiated speed as IOFWSpeed (0..3 = S100..S800); must read 2 (S400).
    [[nodiscard]] uint32_t NegotiatedSpeed() const;

    /// Bus generation as of Build().
    [[nodiscard]] uint32_t StartGeneration() const { return startGeneration_; }
    [[nodiscard]] uint32_t CurrentGeneration() const;

    // Written by extern-C thunks (single writer each); public for the same
    // reason dclprobe's counters are.
    volatile uint32_t callbackCount_;
    volatile uint32_t forceStopCount_;
    volatile uint32_t lastStopCondition_;

  private:
    Impl* impl_;

    // Mirrored out of Impl so the RT path never touches CF plugin interfaces.
    volatile uint32_t* timestamps_{nullptr};
    uint8_t* payloadBase_{nullptr};
    std::size_t payloadStride_{0};
    uint32_t ringSlots_{0};
    uint32_t startGeneration_{0};
};

} // namespace ASFW::Isoch::Legacy
