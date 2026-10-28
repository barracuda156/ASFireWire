// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 ASFireWire Project
//
// ir_sink.hpp -- the content-side consumer seam for a device's TX (device ->
// host) isochronous stream, as delivered by NuDclRxRing slots. The M2.8-B1
// IrObserver implements it for the probe rung; the M2.8-C daemon's IrEngine
// implements it on top of that observer and adds the replay cache, the clock
// observation feed and the capture decode (BUILD_PLAN.md "M2.8 plan",
// decisions 3, 6, 13). The session machinery (audio_session.cpp) only ever
// talks to this interface, so the two consumers share one proven RT walk.
//
// Platform-free: no Apple headers, so the host checks can build it anywhere.

#ifndef ASFW_LEGACYAUDIO_IR_SINK_HPP
#define ASFW_LEGACYAUDIO_IR_SINK_HPP

#include <cstdint>

namespace legacyaudio {

class IrObserver;

class IIrSink {
  public:
    virtual ~IIrSink();

    /// Session-scoped setup: the channel the IR ring allocated for the
    /// device's TX stream and the wire DBS the TX layout predicts (0 = don't
    /// check). Run-loop thread, before the segment's ring starts.
    virtual void Configure(uint32_t expectedChannel, uint32_t expectedDbs) = 0;

    /// Per-segment reset of continuity state (never of accumulated
    /// counters). Run-loop thread, before the segment's ring starts.
    virtual void BeginSegment() = 0;

    /// RT: bracket one filler tick (burstiness measurement, batching).
    virtual void TickBegin() = 0;
    virtual void TickEnd() = 0;

    /// RT: consume one freshly stamped receive slot. `slotData` = captured
    /// isoch header quadlet + payload (NuDclRxRing::SlotData),
    /// `capacityBytes` = the ring's per-slot payload capacity, `stamp` = the
    /// slot's arrival CYCLE_TIMER stamp. No allocation, no locks, no I/O.
    virtual void ConsumeSlot(const uint8_t* slotData, uint32_t capacityBytes,
                             uint32_t stamp) = 0;

    /// The B1 counters every sink keeps (the session's heartbeat and final
    /// report read them; racy reads are fine, single RT writer).
    [[nodiscard]] virtual const IrObserver& Stats() const = 0;
};

} // namespace legacyaudio

#endif // ASFW_LEGACYAUDIO_IR_SINK_HPP
