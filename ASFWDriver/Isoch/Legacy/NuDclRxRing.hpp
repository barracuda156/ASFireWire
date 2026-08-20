// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 ASFireWire Project
//
// NuDclRxRing.hpp -- payload-opaque NuDCL isochronous RECEIVE ring for the
// legacy-macOS port (10.6 PPC / 10.15 x86_64), over IOFireWireLib. The
// receive twin of NuDclTxRing (M2.8 plan, decision 4): same closed-ring
// discipline the TX side proved on hardware, deviating from AVS's
// UniversalReceiver the same way the TX ring deviates from
// UniversalTransmitter -- exact-capacity pool, one explicit branch last back
// to first, per-slot timestamps, group callbacks for liveness only, zero
// Notify() in steady state, S400 pinned. AVS instead runs a segmented chain
// that dead-ends in an overrun DCL and re-links jumps one segment behind the
// DMA (UniversalReceiver.cpp:1082-1096); the closed receive ring has no
// overrun condition at all -- the hardware overwrites the oldest slot and a
// lagging consumer just loses old packets (a counted anomaly, never a stop).
// NOTE: AVS ships with its NuDCL receive path compiled out
// (AVCVideoServices.h:118), so this shape is wire-UNPROVEN until the M2.8-B1
// probe rung passes; that is the rung's whole purpose.
//
// Per-packet capture: every slot receives 4 bytes of isochronous header
// in-band at the head of its buffer (AllocateReceivePacket headerBytes=4;
// "an update must be run before the isochronous header is valid",
// IOFireWireLibIsoch.h:686-687). The header quadlet arrives in HOST byte
// order (UniversalReceiver.cpp:1009 reads data_length from it without
// swapping); the payload that follows is raw wire bytes (big-endian CIP).
//
// Layer boundary (CLAUDE.md): this is transport. It hands out slot buffers,
// timestamps and channel lifecycle, and knows NOTHING of CIP / AM824 /
// audio. The content side (tools/legacyaudio's IR observer, later the
// daemon's replay cache + clock DLL) parses the payloads it exposes.
//
// No ObjC, no blocks, no libdispatch -- same toolchain constraints as
// NuDclTxRing and Async/Legacy/FireWireLibBusImpl.

#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace ASFW::Isoch::Legacy {

struct NuDclRxRingConfig {
    /// Total DCLs in the ring. One DCL receives one packet (one bus cycle
    /// with data on the channel). No cadence-closure constraint exists on
    /// the receive side; pick for consumer slack (lap time = ringSlots
    /// cycles = ringSlots * 125 us).
    uint32_t ringSlots{0};

    /// A liveness callback fires on every groupSlots-th DCL (0 = none).
    /// The group-end DCL's update list covers its WHOLE group, so a group's
    /// headers/timestamps are guaranteed updated by the time its callback
    /// has fired (the documented AVS semantics); per-slot updates may also
    /// land earlier, as measured on the TX side -- consumers track stamp
    /// CHANGE and must tolerate either granularity.
    uint32_t groupSlots{0};

    /// Uniform per-slot payload capacity in bytes (excluding the 4-byte
    /// captured isoch header). Size for the largest packet the talker can
    /// send; a longer packet is reported truncated by the header's
    /// data_length exceeding this capacity (UniversalReceiver.cpp:1017-1027
    /// precedent: detect, count, never trust the truncated bytes).
    uint32_t slotCapacityBytes{0};

    /// Attach the isoch callback dispatcher to the current run loop during
    /// Build. A dispatcher attaches once per device interface per process;
    /// when a NuDclTxRing (or an earlier ring) already attached it, pass
    /// false -- the usual case, since the TX ring builds first.
    bool attachIsochDispatcher{false};
};

/// One NuDCL receive ring on one IOFireWireLib device interface.
///
/// Threading: Build/Start/Stop on the run-loop thread (the thread that
/// called FireWireLibBusImpl::Open()). SlotData/TimestampAt/CallbackCount
/// are safe from a real-time thread while the ring runs -- mirrored
/// pointers only, never the CF plugin interfaces. A consumer must read a
/// slot's stamp, issue a read barrier, then read the slot bytes; the bytes
/// are only meaningful for the lap the stamp belongs to.
///
/// Lifecycle: ONE-SHOT, exactly like NuDclTxRing -- Build once, Start once,
/// Stop (or destroy); recovery constructs a fresh ring object.
class NuDclRxRing {
  public:
    NuDclRxRing();
    ~NuDclRxRing();

    NuDclRxRing(const NuDclRxRing&) = delete;
    NuDclRxRing& operator=(const NuDclRxRing&) = delete;

    // Defined only in the .cpp (Apple types can't appear in this header);
    // public so the extern-C remote-port thunks can name it.
    struct Impl;

    /// Builds the shared buffer, the NuDCL receive program and the local
    /// (listening) isoch port. Same deviceInterface contract as
    /// NuDclTxRing::Build: pass FireWireLibBusImpl::LocalDeviceInterface(),
    /// not owned, must outlive the ring.
    [[nodiscard]] bool Build(void* deviceInterface, const NuDclRxRingConfig& config,
                             std::string& error);

    /// Creates the remote TALKER port (the device's stand-in) + isoch
    /// channel (doIRM, S400 pinned), allocates channel + bandwidth on the
    /// device's behalf (Linux keep_resources does the same for its tx
    /// streams, iso-resources.c), and starts listening immediately. After
    /// success AllocatedChannel()/NegotiatedSpeed() are valid -- the caller
    /// writes AllocatedChannel() into the device's TX_ISOCHRONOUS register.
    [[nodiscard]] bool Start(std::string& error);

    /// Stops and releases channel, ports and pool (idempotent); same
    /// Stop -> ReleaseChannel -> drain -> release order as NuDclTxRing.
    void Stop();

    // ---- RT-safe accessors (no allocation, no locks, no CF) ----

    /// Base of slot `index`'s receive buffer: quadlet 0 = captured isoch
    /// header (host byte order; data_length in bits [31:16]), packet
    /// payload from byte 4 (raw wire bytes, big-endian CIP).
    [[nodiscard]] const uint8_t* SlotData(uint32_t index) const;

    /// The configured per-slot payload capacity (excludes the header quadlet).
    [[nodiscard]] uint32_t SlotCapacityBytes() const { return slotCapacityBytes_; }

    /// Volatile read of the kernel-written timestamp for slot `index`.
    /// Same encoding and same caveat as the TX ring: full CYCLE_TIMER,
    /// track progress by CHANGE, not by zero-ness. On receive the stamp is
    /// the cycle the packet ARRIVED in -- the anchor the SYT/clock math
    /// needs (M2.8 plan, decision 6).
    [[nodiscard]] uint32_t TimestampAt(uint32_t index) const;

    [[nodiscard]] uint32_t RingSlots() const { return ringSlots_; }
    [[nodiscard]] uint32_t CallbackCount() const { return callbackCount_; }

    // ---- status (run-loop / supervising thread) ----

    [[nodiscard]] uint32_t ForceStopCount() const { return forceStopCount_; }
    [[nodiscard]] uint32_t LastStopCondition() const { return lastStopCondition_; }

    /// Channel the kernel allocated for the device's TX stream (via the
    /// remote talker port's AllocatePort handler); 0xFFFFFFFF until Start()
    /// succeeded. Write this into TX_ISOCHRONOUS.
    [[nodiscard]] uint32_t AllocatedChannel() const;
    /// Negotiated speed as IOFWSpeed (0..3 = S100..S800); must read 2 (S400).
    [[nodiscard]] uint32_t NegotiatedSpeed() const;

    [[nodiscard]] uint32_t StartGeneration() const { return startGeneration_; }
    [[nodiscard]] uint32_t CurrentGeneration() const;

    // Written by extern-C thunks (single writer each); public for the same
    // reason NuDclTxRing's counters are.
    volatile uint32_t callbackCount_;
    volatile uint32_t forceStopCount_;
    volatile uint32_t lastStopCondition_;

  private:
    Impl* impl_;

    // Mirrored out of Impl so the RT path never touches CF plugin interfaces.
    volatile uint32_t* timestamps_{nullptr};
    const uint8_t* slotBase_{nullptr};
    std::size_t slotStride_{0};
    uint32_t slotCapacityBytes_{0};
    uint32_t ringSlots_{0};
    uint32_t startGeneration_{0};
};

} // namespace ASFW::Isoch::Legacy
