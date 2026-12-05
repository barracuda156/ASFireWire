// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 ASFireWire Project
//
// NuDclTxRing.hpp -- payload-opaque NuDCL isochronous transmit ring for the
// legacy-macOS port (10.6 PPC / 10.15 x86_64), over IOFireWireLib.
//
// Shape (BUILD_PLAN.md "M2.8-R: TX ring reshape"; the 2026-11-29 G4 panic
// is why): a closed cadence ring with TWO fixed send DCLs per slot -- one per
// payload length the slot can take -- over one shared slot buffer. A slot's
// length changes only by re-pointing its predecessor's branch
// (kFWNuDCLModifyJumpNotification: one gated branch-word store in the
// kernel). No DCL is ever re-imported after Build: a
// kFWNuDCLModifyNotification on a DMA-reachable DCL races the interrupt
// handler inside IOFWDCL::setUpdateList and panics the kernel. Update lists
// live only on the two alternates of each group-end slot (the group's bag),
// so the kernel interrupts once per group, not per packet. Every DCL carries
// kNuDCLDynamic | kNuDCLUpdateBeforeCallback and its own timestamp + status
// cell. Immediate start; transmit speed PINNED AT S400, never
// kFWSpeedMaximum (AVS_DIFF.md "ROOT CAUSE FOUND").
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
    /// Slots (bus cycles) in the ring. Must be a whole number of the content
    /// cadence's periods; the caller owns cadence knowledge.
    uint32_t ringSlots{0};

    /// Stamp-delivery group: the kernel interrupts and updates timestamps
    /// once per groupSlots slots. Must divide ringSlots; 0 = 1 (per packet).
    uint32_t groupSlots{0};

    /// Liveness callback on every Nth group end (0 = none). Not part of the
    /// hot path; feeds CallbackCount() only.
    uint32_t callbackGroups{0};

    /// The two payload lengths a slot can take (alternate 0 / alternate 1):
    /// distinct, nonzero.
    uint32_t altBytes[2]{0, 0};

    /// Initial per-slot payload length, size() == ringSlots; each entry
    /// must equal one of altBytes.
    std::vector<uint32_t> slotBytes;

    /// Attach the isoch callback dispatcher to the current run loop during
    /// Build. It attaches once per device interface per process: sessions
    /// that rebuild rings pass false for every ring after the first.
    bool attachIsochDispatcher{true};
};

/// One NuDCL transmit ring on one IOFireWireLib device interface.
///
/// Threading: Build/Start/Stop must be called on the run-loop thread the
/// backing device interface's dispatchers are attached to (the same thread
/// that called FireWireLibBusImpl::Open()). SetSlotBytes/CommitSlots may run
/// on one other thread between Start and Stop (they touch only the DCL
/// branches and issue one user-client call), never concurrently with
/// Build/Start/Stop. SlotPayload/TimestampAt/StatusAt/InvalidateStamps/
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

    // ---- runtime slot reshaping (one thread; see Threading) ----

    /// Selects which of the two lengths slot `index` transmits from its next
    /// pass on. User-side only until a CommitSlots() that includes the slot.
    /// Call after the DMA passed the slot this lap and well before it comes
    /// around again: a commit that lands late sends one packet at the old
    /// length (never a fault).
    [[nodiscard]] bool SetSlotBytes(uint32_t index, uint32_t bytes);

    /// Pushes the selections to the kernel as branch changes on each slot's
    /// predecessor (kFWNuDCLModifyJumpNotification). Valid after Build.
    [[nodiscard]] bool CommitSlots(const uint32_t* indices, uint32_t count, std::string& error);

    // ---- RT-safe accessors (no allocation, no locks, no CF) ----

    /// Base of slot `index`'s payload buffer (stride-spaced, writable;
    /// shared by both alternates).
    [[nodiscard]] uint8_t* SlotPayload(uint32_t index);
    /// Length the slot is currently selected to transmit.
    [[nodiscard]] uint32_t SlotBytes(uint32_t index) const;
    [[nodiscard]] uint32_t AltBytes(uint32_t alt) const { return altBytes_[alt & 1u]; }

    /// A cell the kernel has not written since InvalidateStamps().
    static constexpr uint32_t kInvalidStamp = 0xFFFFFFFFu;

    /// Kernel-written timestamp of slot `index`, alternate `alt`: the OHCI
    /// descriptor timestamp shifted to CYCLE_TIMER position -- cycle in
    /// [24:12], three seconds bits in [27:25] (wraps every 8 s), bits above
    /// 27 undefined. Written for every DCL of a group at the group's end,
    /// including alternates that did not run (those repeat their last
    /// stamp, or zero): pair it with StatusAt() and a cycle-continuity
    /// check to tell which alternate ran.
    [[nodiscard]] uint32_t TimestampAt(uint32_t index, uint32_t alt) const;
    /// Transfer status behind TimestampAt(): zero if that alternate has not
    /// run since its status was last collected.
    [[nodiscard]] uint32_t StatusAt(uint32_t index, uint32_t alt) const;
    /// Marks both of the slot's stamp cells kInvalidStamp (consumer side of
    /// the stamp handshake; the kernel rewrites them at the next group end).
    void InvalidateStamps(uint32_t index);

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
    volatile uint32_t* timestamps_{nullptr}; // [2 * slot + alt]
    volatile uint32_t* statuses_{nullptr};   // [2 * slot + alt]
    uint8_t* payloadBase_{nullptr};
    uint32_t altBytes_[2]{0, 0};
    std::size_t payloadStride_{0};
    uint32_t ringSlots_{0};
    uint32_t startGeneration_{0};
};

} // namespace ASFW::Isoch::Legacy
