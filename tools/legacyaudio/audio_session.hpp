// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 ASFireWire Project
//
// audio_session.hpp -- the device-facing session machinery of
// tools/legacyaudio, extracted from main.cpp per BUILD_PLAN.md "M2.8 plan"
// decision 1 (M2.8-C): BringUpDevice / RunStreamSegment / RunAudioSession
// and their state structs, behavior byte-compatible with the M2.5-M2.8-B1
// tool when every hook below is left at its default. main.cpp stays the thin
// CLI over it; tools/legacyhal/daemon compiles this file by reference (the
// established cross-tool pattern: legacyaudio already compiles dclprobe's
// rt_thread/wire_math by reference). No forked copies, no double paths.
//
// What the hooks add for the daemon, each a seam the tool leaves null:
//   * interrupted    -- the tool's Ctrl-C flag; the daemon's SIGTERM flag
//   * pollCommand    -- stop / change-rate requests from the control plane,
//                       polled on the run-loop thread each monitor iteration
//   * source         -- a session-long ISampleSource bound exactly at
//                       GLOBAL_ENABLE (the M2.6 decision-7 discipline the
//                       file producer established), e.g. the HAL's shared
//                       output ring
//   * irSink         -- the device-TX consumer (tool: IrObserver; daemon:
//                       the replay cache + clock feed + capture decode)
//   * txPlan         -- an explicit TX cadence (the replay shaper) replacing
//                       the encoder's ideal SYT machine (decision 3)
//   * onMonitor      -- per-monitor-iteration callback (clock DLL sampling,
//                       anchor publication)
//   * onState / onDeviceInfo / onRateChangeDone -- status for the shm plane
//
// Rate changes (decision 12): a kSetRate command ends the running segment
// cleanly (Linux finish_session order), re-runs BringUpDevice with the new
// rate (CLOCK_SELECT rate write + notify-wait, both layouts re-read -- the
// proven --toggle-rate path in Linux's reserve order), reconfigures the
// encoder/ring/IR geometry and re-arms. A refused rate (caps, readback)
// falls back to the previous rate and reports failure through
// onRateChangeDone; the stream keeps running.

#pragma once

#include "amdtp_tx_encoder.hpp"
#include "file_producer.hpp"
#include "ir_observer.hpp"
#include "ir_sink.hpp"
#include "sample_fifo.hpp"
#include "sample_source.hpp"

#include "../../ASFWDriver/Async/Legacy/FireWireLibBusImpl.hpp"
#include "../../ASFWDriver/Discovery/DeviceRegistry.hpp"
#include "../../ASFWDriver/Isoch/Legacy/NuDclTxRing.hpp"

#include <csignal>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace legacyaudio::session {

/// Session tunables (the subset of the CLI's Options the session consumes).
struct SessionOptions {
    // 0 means "no limit": with a playlist the natural end is the end of the
    // audio, and --seconds only ever shortens it (M2.6 decision 9).
    unsigned runSeconds = 30;
    bool secondsGiven = false;
    uint32_t rateHz = 48000;
    uint32_t toneHz = 440;      ///< tone mode only (no playback, no hooks.source)
    double toneAmplitude = 0.1; ///< linear full-scale fraction
    unsigned fifoMs = 250;
    // Sync-to-stream is the tool default (BUILD_PLAN.md M2.5 decision-6
    // amendment). TEMPORARY tool-tier policy: the HAL tier is device-master
    // (Strategy B) and the daemon passes false -- never propagate the host
    // clock once HAL lands.
    bool sourceArx1 = true;
    // M2.7 decision 11: recovery on by default; this restores the fail-fast
    // M2.5/M2.6 behavior for debugging.
    bool noRecover = false;
    // M2.8-B1: also listen to the device's TX stream (duplex arming + IR
    // ring + CIP observation). The daemon always sets it.
    bool irObserve = false;
    // Debug: run the rings and the filler but never arm or enable the device
    // (kernel/ring burn-down; nothing listens to the stream).
    bool noEnable = false;
};

/// File-mode state, owned by the caller so the decoding thread can never
/// outlive the FIFO it pushes into. Declaration order is the lifetime
/// contract: producer destructs (stop + join) before the FIFO it writes to.
struct FilePlayback {
    SampleFifo fifo;
    FifoSource source;
    FileProducer producer;

    FilePlayback() : fifo(), source(fifo), producer() {}
};

struct SessionResult {
    bool ok{false};
    std::string failure;
};

/// Identity of the device a session runs against (from discovery; the
/// session re-routes by GUID after every reset).
struct SessionIdentity {
    ASFW::Discovery::Guid64 guid{};
    std::string label;  ///< "node N (Model)" -- log prefix
    std::string vendor; ///< Config ROM vendor text
    std::string model;  ///< Config ROM model text
};

/// What the device reported at the last bring-up (session start, recovery,
/// or reconfigure). Published to the HAL plane by the daemon.
struct SessionDeviceInfo {
    uint32_t rateHz{0};
    uint32_t pcmChannels{0}; ///< RX stream 0 audio channels (host -> device)
    uint32_t midiPorts{0};
    uint32_t txAudio{0}; ///< TX stream 0 audio channels (device -> host); irObserve only
    uint32_t txMidi{0};
    uint32_t clockCaps{0};
    uint32_t clockSelect{0};
    char nickname[64]{};
    // Wire geometry the encoder derived for this rate (M2.8-C: the daemon's
    // replay planner and clock feed are configured from these).
    uint32_t wireRateHz{0};
    uint32_t sytInterval{0};
    uint32_t framesPerPacket{0};
    bool dualWire{false};
    uint32_t dataPacketBytes{0};
    uint32_t emptyPacketBytes{0};
    uint32_t transferDelayTicks{0};
    uint32_t ringSlots{0};
};

enum class SessionState {
    kBringingUp,
    kStreaming,     ///< device enabled, filler running
    kRecovering,    ///< bus reset / departure: waiting + re-arming
    kReconfiguring, ///< rate change in progress
    kStopped,
};

struct SessionCommand {
    enum class Kind { kNone, kStop, kSetRate };
    Kind kind{Kind::kNone};
    uint32_t rateHz{0};
};

/// Per-monitor-iteration view for the daemon's clock discipline.
struct MonitorInfo {
    void* deviceInterface{nullptr}; ///< FireWireLibBusImpl::LocalDeviceInterface()
    double elapsedSeconds{0.0};     ///< since this segment's GLOBAL_ENABLE
    uint32_t rateHz{0};
    bool deviceEnabled{false};
    uint32_t fillerRefills{0};
    uint32_t fillerCursor{0};
    uint32_t ringSlots{0};
};

/// Explicit TX cadence (the daemon's replay shaper, M2.8 decision 3). When
/// installed, the encoder's ideal SYT machine is bypassed: the plan decides
/// per cycle whether the slot carries data and at which SYT offset, and owns
/// the slot shapes via NuDclTxRing::SetSlotBytes + CommitSlots from the
/// run-loop thread (Service). The tool leaves it null.
class ITxPlan {
  public:
    virtual ~ITxPlan();

    /// Run-loop thread, after Build and before prefill. `bakedBytes` is the
    /// slot pattern the ring was built with (ideal cadence).
    virtual void SegmentStart(ASFW::Isoch::Legacy::NuDclTxRing& ring,
                              const std::vector<uint32_t>& bakedBytes, uint32_t dataBytes,
                              uint32_t emptyBytes) = 0;

    /// RT (filler), or the run-loop thread during prefill (absCycle ==
    /// AmdtpTxEncoder::kCycleUnknown). Returns true when the slot's next
    /// transmission carries a data packet and sets *outSytOffset.
    virtual bool NextCycle(uint32_t slot, uint32_t absCycle, uint32_t* outSytOffset) = 0;

    /// RT: after the slot was encoded. `stamp` is the slot's raw stamp (the
    /// cycle it just transmitted in; 0 during prefill), `absCycle` the cycle
    /// the new payload transmits in.
    virtual void Encoded(uint32_t slot, uint32_t absCycle, uint32_t stamp, bool carriesData,
                         uint32_t sytOffset) = 0;

    /// Run-loop thread, every monitor iteration while the filler runs:
    /// apply pending slot-shape changes for slots the filler has passed
    /// (fillerCursor = next slot the filler will refill) and plan ahead.
    virtual void Service(ASFW::Isoch::Legacy::NuDclTxRing& ring, uint32_t fillerCursor,
                         uint32_t fillerRefills) = 0;

    /// Run-loop thread, after the filler joined and before the ring stops.
    virtual void SegmentStop() = 0;
};

struct SessionHooks {
    const volatile std::sig_atomic_t* interrupted{nullptr};
    std::function<SessionCommand()> pollCommand;
    /// 0 = tool defaults (0.25 s in file mode, 2 s in tone mode).
    double monitorPeriodSeconds{0.0};
    /// 0 = tool default (64 for the 48k family, 640 for the 44.1k family).
    /// Must close the cadence (BuildSlotPattern checks).
    uint32_t ringSlotsOverride{0};
    ISampleSource* source{nullptr};
    IIrSink* irSink{nullptr};
    ITxPlan* txPlan{nullptr};
    std::function<void(const MonitorInfo&)> onMonitor;
    std::function<void(SessionState)> onState;
    std::function<void(const SessionDeviceInfo&)> onDeviceInfo;
    std::function<void(uint32_t rateHz, bool ok, const std::string& failure)> onRateChangeDone;
};

/// Runs one audio session against the routed device: bring-up, segments,
/// recovery, teardown. Returns when the stream ended (time limit, playlist
/// end, stop command, interruption) or failed. Must be called on the thread
/// that owns the bus's run loop (FireWireLibBusImpl::Open()).
SessionResult RunAudioSession(ASFW::Async::Legacy::FireWireLibBusImpl& bus,
                              ASFW::Discovery::DeviceRegistry& registry,
                              const SessionIdentity& identity, const SessionOptions& opts,
                              FilePlayback* playback, const SessionHooks& hooks);

// Run-loop pumping idioms shared with the CLI (and the daemon's main loop).
bool RunLoopUntil(const bool& done, double timeoutSeconds);
void PumpRunLoop(double seconds);

} // namespace legacyaudio::session
