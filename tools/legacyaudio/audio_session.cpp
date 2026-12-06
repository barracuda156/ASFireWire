// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 ASFireWire Project
//
// audio_session.cpp -- see audio_session.hpp. Extracted from main.cpp (M2.8-C,
// BUILD_PLAN.md "M2.8 plan" decision 1); the M2.5-M2.8-B1 logic is unchanged,
// every daemon seam is a hook that the CLI leaves at its default.
//
// M2.7 split (decision 12): RunAudioSession = session scope (route, OWNER,
// clock select, RX layout, encoder, producer/FIFO); RunStreamSegment = one
// ring + filler life. A bus reset or replug ends a segment, and recovery
// (BringUpDevice with recovery=true, per the Linux dice_bus_reset sequence)
// re-arms a fresh segment that resumes from the FIFO. Rates cover the full
// INT202 matrix incl. DICE dual-wire above 96k.
//
// Composition: bus discovery + DICE control exactly as tools/legacydice
// (ROMScanner + DeviceRegistry + audio-candidate gate + owner claim +
// notification space + clock select); stream session per Linux
// references/linux-sound-firewire-stack/dice/dice-stream.c (channel into
// RX_ISOCHRONOUS, GLOBAL_ENABLE, teardown in reverse); transport =
// Isoch/Legacy/NuDclTxRing (the dclprobe-proven S400 ring); content =
// amdtp_tx_encoder (blocking AM824, Linux-faithful SYT).
//
// Start order (BUILD_PLAN.md M2.5 decision 5): the ring starts BEFORE the
// device is enabled. Prefill carries SYT_NO_INFO; once per-slot timestamps
// flow, the RT filler rewrites every slot with cycle-accurate SYT; only
// after a full valid lap is the device pointed at the channel and enabled,
// so it never sees the unsynced prefill.
//
// Source order (M2.6 decision 7): a session-long source (file FIFO, or the
// daemon's HAL ring) pulls silence through prefill and the sync lap and is
// switched in exactly at GLOBAL_ENABLE, so playback starts where the device
// starts listening rather than a lap or two into the album.

#include "audio_session.hpp"

#include "../../ASFWDriver/Async/Interfaces/IInboundAddressSpacePort.hpp"
#include "../../ASFWDriver/Audio/Protocols/DICE/Core/DICENotificationMailbox.hpp"
#include "../../ASFWDriver/Audio/Protocols/DICE/Core/DICETransaction.hpp"
#include "../../ASFWDriver/Audio/Protocols/DICE/Core/DICETypes.hpp"
#include "../../ASFWDriver/ConfigROM/ROMScanner.hpp"
#include "../../ASFWDriver/Discovery/SpeedPolicy.hpp"
#include "../../ASFWDriver/Isoch/Legacy/NuDclRxRing.hpp"
#include "../../ASFWDriver/Protocols/Ports/ProtocolRegisterIO.hpp"
#include "../dclprobe/rt_thread.hpp"

#include <CoreFoundation/CoreFoundation.h>

#include <cstdio>
#include <cstring>
#include <optional>

using ASFW::Async::Legacy::FireWireLibBusImpl;
using ASFW::Async::Legacy::ScopedDeviceSession;
using ASFW::Async::InboundAddressSpace;
using ASFW::Async::InboundWrite;
using ASFW::Isoch::Legacy::NuDclRxRing;
using ASFW::Isoch::Legacy::NuDclRxRingConfig;
using ASFW::Isoch::Legacy::NuDclTxRing;
using ASFW::Isoch::Legacy::NuDclTxRingConfig;
namespace FW = ASFW::FW;
namespace Discovery = ASFW::Discovery;
namespace DICE = ASFW::Audio::DICE;
namespace Ports = ASFW::Protocols::Ports;

namespace legacyaudio::session {

ITxPlan::~ITxPlan() {}

// Same run-loop-pumping idiom as tools/legacyscan and tools/legacydice.
bool RunLoopUntil(const bool& done, double timeoutSeconds) {
    const CFAbsoluteTime deadline = CFAbsoluteTimeGetCurrent() + timeoutSeconds;
    while (!done) {
        const CFAbsoluteTime now = CFAbsoluteTimeGetCurrent();
        if (now >= deadline) {
            return false;
        }
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, deadline - now, true);
    }
    return true;
}

void PumpRunLoop(double seconds) {
    const CFAbsoluteTime deadline = CFAbsoluteTimeGetCurrent() + seconds;
    for (;;) {
        const CFAbsoluteTime now = CFAbsoluteTimeGetCurrent();
        if (now >= deadline) {
            return;
        }
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, deadline - now, true);
    }
}

namespace {

// GLOBAL_CLOCK_CAPABILITIES source bit for ARX1 (sync to audio RX stream 1):
// Linux dice-interface.h:209 (CLOCK_CAP_SOURCE_ARX1). DICETypes.hpp has no
// source-cap constants yet; rate caps live in its low bits.
constexpr uint32_t kClockCapSourceArx1 = 0x01000000u;

// CYCLE_TIMER stamp decoding, proven on both targets (AVS_DIFF.md "PROBE
// COMPLETE"): seconds[31:25] | cycle[24:12] | offset[11:0], offset zeroed.
constexpr uint32_t StampCycle(uint32_t stamp) { return (stamp >> 12) & 0x1FFFu; }

bool Interrupted(const SessionHooks& hooks) {
    return hooks.interrupted != nullptr && *hooks.interrupted != 0;
}

void ReportState(const SessionHooks& hooks, SessionState state) {
    if (hooks.onState) {
        hooks.onState(state);
    }
}

// ---- synchronous register-IO wrappers (main thread; legacydice idiom) ----

bool ReadQuad(Ports::ProtocolRegisterIO& io, ASFW::Async::FWAddress addr, uint32_t& out) {
    bool done = false;
    ASFW::Async::AsyncStatus status{};
    uint32_t value = 0;
    (void)io.ReadBlock(addr, 4,
                       [&](ASFW::Async::AsyncStatus s, std::span<const uint8_t> payload) {
                           status = s;
                           if (s == ASFW::Async::AsyncStatus::kSuccess && payload.size() >= 4) {
                               value = FW::ReadBE32(payload.data());
                           }
                           done = true;
                       });
    if (!RunLoopUntil(done, 10.0) || status != ASFW::Async::AsyncStatus::kSuccess) {
        return false;
    }
    out = value;
    return true;
}

bool WriteQuad(Ports::ProtocolRegisterIO& io, ASFW::Async::FWAddress addr, uint32_t value) {
    bool done = false;
    ASFW::Async::AsyncStatus status{};
    (void)io.WriteQuadBE(addr, value, [&](ASFW::Async::AsyncStatus s) {
        status = s;
        done = true;
    });
    return RunLoopUntil(done, 10.0) && status == ASFW::Async::AsyncStatus::kSuccess;
}

// ---- notification bookkeeping (legacydice idiom) ----

struct NotifyState {
    unsigned count = 0;
    unsigned acceptedCount = 0;
};

void OnDiceNotification(void* context, uint32_t bits) {
    char buf[96];
    std::printf("  [notify] %s (raw=0x%08x)\n",
                DICE::FormatNotification(bits, buf, sizeof(buf)), bits);
    if (context != nullptr) {
        auto* state = static_cast<NotifyState*>(context);
        state->count += 1;
        if ((bits & DICE::Notify::kClockAccepted) != 0) {
            state->acceptedCount += 1;
        }
    }
}

// ---- RT filler ----
//
// Refill-on-consume: each tick walks the ring from its cursor over slots the
// hardware has transmitted since their last refill and re-encodes each for
// its next lap. A slot has two DCL alternates (one per packet length) with a
// stamp cell each; the kernel rewrites both cells at the slot's group end,
// the one that ran with a fresh stamp. The filler invalidates both cells at
// refill; once the planned alternate's cell is valid again the group was
// updated this lap, and cycle continuity picks the alternate that ran
// (BUILD_PLAN.md "M2.8-R").
// Hot path is buffer writes only -- zero Notify().
constexpr uint32_t kCyclesPerSecond = 8000;
constexpr uint32_t kMaxCycleSkip = 16; ///< lost-cycle tolerance of the continuity check
constexpr uint32_t kResyncTicks = 8;   ///< ticks an implausible stamp may block the cursor

struct FillerContext {
    NuDclTxRing* ring{nullptr};
    AmdtpTxEncoder* encoder{nullptr};
    volatile uint32_t cursor{0}; // RT writer; the run loop reads it for the plan
    std::vector<uint8_t> sentAlt; // alternate each slot's pending pass was encoded for
    uint32_t expectCycle{0};
    bool haveExpect{false};
    uint32_t suspectTicks{0};
    volatile uint32_t refills{0};
    volatile uint32_t sizeMismatches{0};
    volatile uint32_t lateFlips{0};   ///< the other alternate ran: a shape change landed late
    volatile uint32_t cycleBreaks{0}; ///< stamp cycle != previous + 1
    volatile uint32_t resyncs{0};     ///< continuity re-seeded after a blocked cursor
    volatile uint32_t stopFlag{0};

    // M2.8-C: explicit cadence (the daemon's replay shaper); null = the
    // encoder's ideal machine, the proven tool path.
    ITxPlan* plan{nullptr};

    // M2.8-B1 IR observation (--ir-observe only; irRing == nullptr otherwise).
    NuDclRxRing* irRing{nullptr};
    IIrSink* irSink{nullptr};
    uint32_t irCursor{0};
    std::vector<uint32_t> irLastStamp; // pre-sized before Start
};

/// True when alternate `alt` of `slot` holds a stamp written since the slot's
/// last refill by a DCL that ran; *outDistance = cycles past the expected one.
bool ProbeStamp(const FillerContext* ctx, uint32_t slot, uint32_t alt, uint32_t* outStamp,
                uint32_t* outDistance) {
    const uint32_t stamp = ctx->ring->TimestampAt(slot, alt);
    if (stamp == NuDclTxRing::kInvalidStamp || ctx->ring->StatusAt(slot, alt) == 0) {
        return false;
    }
    *outStamp = stamp;
    *outDistance = ctx->haveExpect ? (StampCycle(stamp) + kCyclesPerSecond - ctx->expectCycle) %
                                         kCyclesPerSecond
                                   : 0;
    return true;
}

bool FillerTick(void* context, uint64_t /*nowAbs*/, uint64_t /*deadlineAbs*/) {
    auto* ctx = static_cast<FillerContext*>(context);
    NuDclTxRing* ring = ctx->ring;
    const uint32_t ringSlots = ring->RingSlots();
    for (;;) {
        const uint32_t slot = ctx->cursor;
        const uint32_t planned = ctx->sentAlt[slot];
        if (ring->TimestampAt(slot, planned) == NuDclTxRing::kInvalidStamp) {
            // The kernel has not updated this slot's group since the refill.
            // (The twin's cell alone proves nothing: a group update that the
            // filler preempted can write it after the invalidation.)
            break;
        }
        uint32_t stampP = 0;
        uint32_t stampO = 0;
        uint32_t distP = 0;
        uint32_t distO = 0;
        const bool okP = ProbeStamp(ctx, slot, planned, &stampP, &distP);
        const bool okO = ProbeStamp(ctx, slot, planned ^ 1u, &stampO, &distO);
        if (!okP && !okO) {
            break; // group update in flight
        }
        const bool useP = okP && (!okO || distP <= distO);
        const uint32_t stamp = useP ? stampP : stampO;
        const uint32_t distance = useP ? distP : distO;
        if (distance >= kMaxCycleSkip) {
            // Not this lap's stamp (a first-lap leftover, or a group update
            // observed half-written). Past the first lap a persistent one is
            // a real cycle discontinuity: re-seed rather than stall.
            if (ctx->refills < ringSlots || ++ctx->suspectTicks < kResyncTicks) {
                break;
            }
            ctx->resyncs = ctx->resyncs + 1;
        } else if (distance != 0) {
            ctx->cycleBreaks = ctx->cycleBreaks + 1;
        }
        ctx->suspectTicks = 0;
        if (!useP) {
            ctx->lateFlips = ctx->lateFlips + 1;
        }
        ctx->expectCycle = (StampCycle(stamp) + 1) % kCyclesPerSecond;
        ctx->haveExpect = true;

        const uint32_t nextCycle = (StampCycle(stamp) + ringSlots) % kCyclesPerSecond;
        if (ctx->plan != nullptr) {
            // The plan owns the slot shape: it re-points the DCL branch from
            // the run-loop thread after this refill (ITxPlan::Service).
            uint32_t sytOffset = 0;
            const bool data = ctx->plan->NextCycle(slot, nextCycle, &sytOffset);
            (void)ctx->encoder->EncodeCycleExplicit(ring->SlotPayload(slot), nextCycle, data,
                                                    sytOffset);
            ctx->plan->Encoded(slot, nextCycle, stamp, data, sytOffset);
            ctx->sentAlt[slot] = data ? 1 : 0;
        } else {
            const uint32_t bytes =
                ctx->encoder->EncodeNextCycle(ring->SlotPayload(slot), nextCycle);
            if (bytes != ring->AltBytes(planned)) {
                // Encoder/ring pattern drift -- fatal by design (BUILD_PLAN.md
                // M2.5 decision 4). Stop filling; main notices and aborts.
                ctx->sizeMismatches = ctx->sizeMismatches + 1;
                return false;
            }
        }
        ring->InvalidateStamps(slot);
        ctx->refills = ctx->refills + 1;
        ctx->cursor = (slot + 1) % ringSlots;
    }

    // IR observation rides the same tick: walk freshly stamped receive slots
    // and hand each to the sink. Read barrier between the stamp load and
    // the slot bytes -- the kernel wrote the buffer before the stamp, and
    // the consumer must not speculate the data load past the stamp check
    // (matters on PPC; free on x86).
    if (ctx->irRing != nullptr) {
        NuDclRxRing* ir = ctx->irRing;
        const uint32_t irSlots = ir->RingSlots();
        ctx->irSink->TickBegin();
        for (;;) {
            const uint32_t slot = ctx->irCursor;
            const uint32_t stamp = ir->TimestampAt(slot);
            if (stamp == ctx->irLastStamp[slot]) {
                break;
            }
            ctx->irLastStamp[slot] = stamp;
            __sync_synchronize();
            ctx->irSink->ConsumeSlot(ir->SlotData(slot), ir->SlotCapacityBytes(), stamp);
            ctx->irCursor = (slot + 1) % irSlots;
        }
        ctx->irSink->TickEnd();
    }
    return ctx->stopFlag == 0;
}

// M2.8-B1: session-scoped IR observation state (--ir-observe). The ring
// config is rate-scoped like the TX slot pattern; the ring OBJECT is
// per-segment like the TX ring; the sink's counters accumulate across
// segments (continuity trackers reset per segment).
struct IrRuntime {
    NuDclRxRingConfig cfg;
    IrObserver observer; ///< the tool's sink (hooks.irSink overrides)
    IIrSink* sink{nullptr};
    uint32_t expectedDbs{0};
    uint32_t txAudio{0}; ///< layout-change guard across recovery
    uint32_t txMidi{0};
};

// ---- device-scoped bring-up (M2.7 decision 12: session vs segment split) ----

/// Everything the device-facing side of a session holds, refreshed by
/// BringUpDevice() at session start and after every bus reset / replug. The
/// four teardown flags gate the final unwind exactly like the M2.5 locals
/// they replace: teardown mirrors what was actually achieved.
struct DeviceState {
    DICE::GeneralSections sections{};
    DICE::GlobalState global{};
    ASFW::Async::FWAddress ownerAddress{};
    ASFW::Async::FWAddress clockSelectAddr{};
    ASFW::Async::FWAddress enableAddr{};
    ASFW::Async::FWAddress rxIsochAddr{};
    ASFW::Async::FWAddress statusAddr{};
    ASFW::Async::FWAddress extStatusAddr{};
    uint64_t ownerValue{0};
    uint32_t originalSelect{0}; ///< pre-session device value; set once, survives recovery
    uint32_t appliedSelect{0};  ///< what the last bring-up left in CLOCK_SELECT
    uint32_t pcmChannels{0};
    uint32_t midiPorts{0};
    // M2.8-B1 duplex arming (--ir-observe only; zero otherwise). TX offsets
    // differ from RX: no SEQ_START quadlet, so NUMBER_AUDIO sits at 0x0C
    // (dice-interface.h:231-283, DICETypes.hpp TxOffset).
    ASFW::Async::FWAddress txIsochAddr{};
    ASFW::Async::FWAddress txSpeedAddr{};
    uint32_t txAudio{0};
    uint32_t txMidi{0};
    bool claimed{false};
    bool selectChanged{false};
    bool deviceEnabled{false};
    bool rxChannelSet{false};
    bool txChannelSet{false};
};

enum class BringUp {
    kOk,
    kRetry, ///< transient (device still waking after a reset) -- try again
    kFatal, ///< foreign owner, refused rate, implausible layout -- stop
};

/// Sections -> global state -> OWNER claim -> clock select -> RX layout: the
/// bring-up sequence shared by session start, recovery and rate changes,
/// mirroring Linux, which runs the same start path after dice_bus_reset
/// re-registers the owner (dice.c:235-244, dice-stream.c:382-468). The owner
/// value is recomputed with the CURRENT local node id, exactly as Linux does
/// (dice-transaction.c:176-181); a stored owner whose low 48 bits carry THIS
/// run's notification-space address is ours from any earlier claim this run
/// (any node id, any number of resets) and is accepted as the CAS expected
/// value alongside NO_OWNER -- the device normally forgets its owner on a
/// bus reset (dice.c:239-240) but is not obliged to have.
BringUp BringUpDevice(Ports::ProtocolRegisterIO& io, FireWireLibBusImpl& bus,
                      const SessionOptions& opts, uint32_t rateHz, NotifyState& notifyState,
                      const InboundAddressSpace& space, const std::string& label,
                      bool recovery, DeviceState& dev, std::string& failure) {
    // -- sections + global state --
    bool done = false;
    IOReturn ioStatus = kIOReturnError;
    DICE::DICETransaction dice(io);
    dice.ReadGeneralSections([&](IOReturn status, DICE::GeneralSections s) {
        ioStatus = status;
        dev.sections = s;
        done = true;
    });
    if (!RunLoopUntil(done, 10.0) || ioStatus != kIOReturnSuccess) {
        failure = "ReadGeneralSections failed";
        return BringUp::kRetry;
    }

    done = false;
    ioStatus = kIOReturnError;
    dice.ReadGlobalState(dev.sections, [&](IOReturn status, DICE::GlobalState g) {
        ioStatus = status;
        dev.global = g;
        done = true;
    });
    if (!RunLoopUntil(done, 10.0) || ioStatus != kIOReturnSuccess) {
        failure = "ReadGlobalState failed";
        return BringUp::kRetry;
    }

    char capsBuf[128];
    std::printf("  %s %s: owner=0x%016llx rate=%u Hz select=0x%08x caps=0x%08x ext=%s\n",
                label.c_str(), recovery ? "re-claim" : "pre-claim",
                static_cast<unsigned long long>(dev.global.owner), dev.global.sampleRate,
                dev.global.clockSelect, dev.global.clockCaps,
                DICE::FormatExtStatus(dev.global.extStatus, capsBuf, sizeof(capsBuf)));
    if (!recovery && dev.global.owner != DICE::kOwnerNoOwner) {
        // The M2-E round-one lesson: a pre-claimed OWNER on a legacy Mac is
        // almost always the vendor kext (WeissFirewireAudio,
        // tc.tctechnologies.driver.WeissFirewire), which re-loads on boot and
        // makes the CAS below fail lock_compare_fail. Say so up front.
        std::printf("  NOTE: OWNER is already claimed. If the claim below fails, unload the\n"
                    "  vendor driver first: sudo kextunload -b tc.tctechnologies.driver.WeissFirewire\n");
    }

    dev.ownerAddress =
        DICE::MakeDICEAddress(dev.sections.global.offset + DICE::GlobalOffset::kOwnerHi);
    dev.clockSelectAddr =
        DICE::MakeDICEAddress(dev.sections.global.offset + DICE::GlobalOffset::kClockSelect);
    dev.enableAddr =
        DICE::MakeDICEAddress(dev.sections.global.offset + DICE::GlobalOffset::kEnable);
    dev.statusAddr =
        DICE::MakeDICEAddress(dev.sections.global.offset + DICE::GlobalOffset::kStatus);
    dev.extStatusAddr =
        DICE::MakeDICEAddress(dev.sections.global.offset + DICE::GlobalOffset::kExtStatus);

    // -- OWNER claim (legacydice recipe; the stale-claim reassert generalized
    //    to the recovery case, M2.7 decision 8) --
    const uint64_t base48 =
        (static_cast<uint64_t>(space.address.addressHi) << 32) | space.address.addressLo;
    const uint64_t localNodeId =
        0xFFC0ULL | (static_cast<uint64_t>(bus.GetLocalNodeID().value) & 0x3FULL);
    dev.ownerValue = (localNodeId << DICE::kOwnerNodeShift) | base48;
    // Ours iff the low 48 bits are THIS run's kernel-chosen notification
    // address: covers the same-run reassert AND any intermediate recovery
    // claim under a since-renumbered node id. Other hosts and other runs
    // carry a different address and stay foreign.
    uint64_t expectedOwner = DICE::kOwnerNoOwner;
    if (dev.global.owner != DICE::kOwnerNoOwner &&
        (dev.global.owner & ((1ULL << DICE::kOwnerNodeShift) - 1)) == base48) {
        expectedOwner = dev.global.owner;
    }

    done = false;
    ASFW::Async::AsyncStatus casStatus{};
    uint64_t previousOwner = 0;
    (void)io.CompareSwap64BE(dev.ownerAddress, expectedOwner, dev.ownerValue,
                             [&](ASFW::Async::AsyncStatus status, uint64_t previous) {
                                 casStatus = status;
                                 previousOwner = previous;
                                 done = true;
                             });
    if (!RunLoopUntil(done, 10.0) || casStatus != ASFW::Async::AsyncStatus::kSuccess) {
        failure = std::string("OWNER CompareSwap64BE failed (") +
                  ASFW::Async::ToString(casStatus) + ")";
        return BringUp::kRetry;
    }
    if (previousOwner != expectedOwner && previousOwner != dev.ownerValue) {
        char buf[96];
        std::snprintf(buf, sizeof(buf), "OWNER held by 0x%016llx -- not claiming",
                      static_cast<unsigned long long>(previousOwner));
        failure = buf;
        return BringUp::kFatal;
    }
    dev.claimed = true;
    if (!recovery) {
        std::printf("  OWNER claimed (notification space 0x%04x:%08x)\n",
                    space.address.addressHi, space.address.addressLo);
    } else {
        std::printf("  OWNER re-claimed at node %u (device held 0x%016llx)\n",
                    static_cast<unsigned>(bus.GetLocalNodeID().value & 0x3F),
                    static_cast<unsigned long long>(previousOwner));
    }

    // -- clock select: rate (and optionally source), Linux select_clock --
    uint32_t targetRateIdx = 0;
    {
        bool inTable = false;
        for (const auto& entry : DICE::kDiceRateTable) {
            if (entry.hz == rateHz) {
                targetRateIdx = entry.rateIndex;
                inTable = true;
                break;
            }
        }
        if (!inTable) {
            failure = "rate not in the DICE rate table";
            return BringUp::kFatal;
        }
    }
    if (!DICE::DiceClockCapsSupportRate(dev.global.clockCaps, rateHz)) {
        failure = "device caps lack the requested rate";
        return BringUp::kFatal;
    }
    if (!recovery) {
        // The restore target for teardown. On recovery the device usually
        // kept our select across the reset (only streaming and the owner are
        // cleared, dice-stream.c:592-599) -- the pre-session value must not
        // be overwritten with our own setting.
        dev.originalSelect = dev.global.clockSelect;
    }
    const uint32_t currentSelect = dev.global.clockSelect;
    uint32_t targetSelect = (currentSelect & ~DICE::ClockSelect::kRateMask) |
                            (targetRateIdx << DICE::ClockSelect::kRateShift);
    if (opts.sourceArx1) {
        if (!recovery && (dev.global.clockCaps & kClockCapSourceArx1) == 0) {
            // This firmware does not advertise the bit, but snd-firewire-ctl-
            // services documents arx1 as a real INT202/INT203 clock-source cap
            // (protocols/dice/src/weiss/normal.rs, WeissInt203Protocol), so
            // attempt the write anyway; the readback below arbitrates, and a
            // refusal falls back to the rate-only select.
            std::printf("  --source-arx1: caps 0x%08x do not advertise ARX1 -- attempting anyway\n",
                        dev.global.clockCaps);
        }
        targetSelect = (targetSelect & ~DICE::ClockSelect::kSourceMask) |
                       static_cast<uint32_t>(DICE::ClockSource::ARX1);
    }
    if (targetSelect != currentSelect) {
        const unsigned acceptedBefore = notifyState.acceptedCount;
        if (!WriteQuad(io, dev.clockSelectAddr, targetSelect)) {
            failure = "CLOCK_SELECT write failed";
            return BringUp::kRetry;
        }
        // Linux waits NOTIFICATION_TIMEOUT_MS=100 for NOTIFY_CLOCK_ACCEPTED
        // and treats a value-unchanged write's missing notification as
        // success (dice-stream.c:92-96); generous 2 s here.
        bool sawAccepted = false;
        for (int i = 0; i < 20 && !sawAccepted; ++i) {
            CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.1, true);
            sawAccepted = notifyState.acceptedCount > acceptedBefore;
        }
        uint32_t readback = 0;
        if (!ReadQuad(io, dev.clockSelectAddr, readback)) {
            failure = "CLOCK_SELECT readback failed";
            return BringUp::kRetry;
        }
        if (readback != targetSelect) {
            const uint32_t rateOnly = (currentSelect & ~DICE::ClockSelect::kRateMask) |
                                      (targetRateIdx << DICE::ClockSelect::kRateShift);
            if (opts.sourceArx1 && readback == rateOnly) {
                std::printf("  device refused ARX1 source (readback 0x%08x) -- "
                            "continuing on the original source\n",
                            readback);
                targetSelect = rateOnly;
            } else {
                failure = "CLOCK_SELECT readback mismatch";
                return BringUp::kFatal;
            }
        }
        std::printf("  clock select 0x%08x -> 0x%08x (accepted=%s)\n", currentSelect,
                    targetSelect, sawAccepted ? "yes" : "NO");
    }
    dev.appliedSelect = targetSelect;
    dev.selectChanged = (targetSelect != dev.originalSelect);

    // -- RX stream 0 parameters (dice-stream.c get_register_params). Re-read
    //    on EVERY bring-up: the layout registers can change with the rate
    //    (dice-stream.c:298-302) --
    const uint32_t rxBase = dev.sections.rxStreamFormat.offset;
    uint32_t rxCount = 0;
    uint32_t rxSizeQuads = 0;
    if (!ReadQuad(io, DICE::MakeDICEAddress(rxBase + DICE::RxOffset::kNumber), rxCount) ||
        !ReadQuad(io, DICE::MakeDICEAddress(rxBase + DICE::RxOffset::kSize), rxSizeQuads)) {
        failure = "RX_NUMBER/RX_SIZE read failed";
        return BringUp::kRetry;
    }
    if (rxCount == 0) {
        failure = "device reports zero RX streams";
        return BringUp::kRetry;
    }
    uint32_t pcmChannels = 0;
    uint32_t midiPorts = 0;
    if (!ReadQuad(io, DICE::MakeDICEAddress(rxBase + DICE::RxOffset::kNumberAudio),
                  pcmChannels) ||
        !ReadQuad(io, DICE::MakeDICEAddress(rxBase + DICE::RxOffset::kNumberMidi), midiPorts)) {
        failure = "RX stream 0 audio/midi count read failed";
        return BringUp::kRetry;
    }
    dev.rxIsochAddr = DICE::MakeDICEAddress(rxBase + DICE::RxOffset::kIsochronous);
    std::printf("  RX: %u stream(s) (stride %u quadlets), stream 0: %u audio + %u MIDI\n",
                rxCount, rxSizeQuads, pcmChannels, midiPorts);
    if (pcmChannels == 0 || pcmChannels > 16) {
        failure = "implausible RX PCM channel count";
        return BringUp::kFatal;
    }
    dev.pcmChannels = pcmChannels;
    dev.midiPorts = midiPorts;

    // -- TX stream 0 parameters (M2.8-B1, --ir-observe only): the device's
    //    own transmit stream, same get_register_params shape, same
    //    re-read-on-every-bring-up rule (the layout is rate-dependent) --
    if (opts.irObserve) {
        const uint32_t txBase = dev.sections.txStreamFormat.offset;
        uint32_t txCount = 0;
        uint32_t txSizeQuads = 0;
        if (!ReadQuad(io, DICE::MakeDICEAddress(txBase + DICE::TxOffset::kNumber), txCount) ||
            !ReadQuad(io, DICE::MakeDICEAddress(txBase + DICE::TxOffset::kSize), txSizeQuads)) {
            failure = "TX_NUMBER/TX_SIZE read failed";
            return BringUp::kRetry;
        }
        if (txCount == 0) {
            failure = "--ir-observe: device reports zero TX streams";
            return BringUp::kFatal;
        }
        uint32_t txAudio = 0;
        uint32_t txMidi = 0;
        if (!ReadQuad(io, DICE::MakeDICEAddress(txBase + DICE::TxOffset::kNumberAudio),
                      txAudio) ||
            !ReadQuad(io, DICE::MakeDICEAddress(txBase + DICE::TxOffset::kNumberMidi), txMidi)) {
            failure = "TX stream 0 audio/midi count read failed";
            return BringUp::kRetry;
        }
        dev.txIsochAddr = DICE::MakeDICEAddress(txBase + DICE::TxOffset::kIsochronous);
        dev.txSpeedAddr = DICE::MakeDICEAddress(txBase + DICE::TxOffset::kSpeed);
        std::printf("  TX: %u stream(s) (stride %u quadlets), stream 0: %u audio + %u MIDI\n",
                    txCount, txSizeQuads, txAudio, txMidi);
        if (txAudio > 16) {
            failure = "implausible TX PCM channel count";
            return BringUp::kFatal;
        }
        dev.txAudio = txAudio;
        dev.txMidi = txMidi;
    }
    return BringUp::kOk;
}

/// Refresh discovery after a bus reset / replug: the pre-reset
/// DeviceRouteToken is permanently stale once the generation bumps, so
/// recovery re-scans and re-routes by GUID (M2.7 decision 8), rebinding `io`
/// on success. Linux's equivalent is fw_iso_resources_update plus the core's
/// re-enumeration; here the ROM scan + registry upsert carry that weight.
bool RescanAndRoute(FireWireLibBusImpl& bus, Discovery::DeviceRegistry& registry,
                    Discovery::Guid64 guid,
                    std::optional<Ports::ProtocolRegisterIO>& io) {
    const std::vector<uint8_t> nodes = bus.DiscoveredRemoteNodes();
    if (nodes.empty()) {
        return false;
    }
    Discovery::SpeedPolicy speedPolicy;
    const Discovery::ROMScannerParams params;
    Discovery::ROMScanner scanner(bus, speedPolicy, params);
    Discovery::ROMScanRequest request;
    request.gen = bus.GetGeneration();
    request.localNodeId = bus.GetLocalNodeID().value;
    request.targetNodes = nodes;
    bool scanDone = false;
    std::vector<Discovery::ConfigROM> roms;
    if (!scanner.Start(request,
                       [&](Discovery::Generation, std::vector<Discovery::ConfigROM> r, bool) {
                           roms = std::move(r);
                           scanDone = true;
                       })) {
        return false;
    }
    if (!RunLoopUntil(scanDone, 10.0)) {
        scanner.Abort(request.gen); // the callback captures locals -- never leave it armed
        return false;
    }
    for (const auto& rom : roms) {
        (void)registry.UpsertFromROM(rom,
                                     speedPolicy.ForNode(static_cast<uint8_t>(rom.nodeId)));
    }
    const auto routeOpt = registry.CurrentRoute(guid);
    if (!routeOpt || !*routeOpt) {
        return false;
    }
    // A replug brings a new device nub; the session's hold is by GUID.
    (void)bus.AcquireDeviceSession(guid);
    io.emplace(bus, bus, registry, *routeOpt);
    return true;
}

void PublishDeviceInfo(const SessionHooks& hooks, const DeviceState& dev, uint32_t rateHz,
                       const AmdtpTxEncoder& encoder, uint32_t ringSlots) {
    if (!hooks.onDeviceInfo) {
        return;
    }
    SessionDeviceInfo info;
    info.rateHz = rateHz;
    info.wireRateHz = encoder.WireRateHz();
    info.sytInterval = encoder.SytInterval();
    info.framesPerPacket = encoder.FramesPerPacket();
    info.dualWire = encoder.DualWire();
    info.dataPacketBytes = encoder.DataPacketBytes();
    info.emptyPacketBytes = encoder.EmptyPacketBytes();
    info.transferDelayTicks = encoder.TransferDelayTicks();
    info.ringSlots = ringSlots;
    info.pcmChannels = dev.pcmChannels;
    info.midiPorts = dev.midiPorts;
    info.txAudio = dev.txAudio;
    info.txMidi = dev.txMidi;
    info.clockCaps = dev.global.clockCaps;
    info.clockSelect = dev.appliedSelect;
    std::memcpy(info.nickname, dev.global.nickname, sizeof(info.nickname));
    info.nickname[sizeof(info.nickname) - 1] = '\0';
    hooks.onDeviceInfo(info);
}

// ---- one streaming segment: ring build -> enable -> monitor -> quiesce ----

enum class SegmentEnd {
    kStartFailed, ///< before the device was enabled -- retriable after recovery
    kFatal,       ///< encoder/ring drift or source binding -- never retried
    kInterrupted,
    kStopCommand, ///< control plane asked for a clean stop (M2.8-C)
    kReconfigure, ///< control plane asked for a rate change (M2.8-C)
    kPlaylistDone,
    kTimeLimit,
    kBusReset, ///< force-stop or generation bump -- recovery re-arms
    kDeparted, ///< device left the bus -- recovery waits for it
};

struct SegmentStats {
    uint32_t refills{0};
    uint32_t callbacks{0};
    uint32_t forceStops{0};
    uint32_t mismatches{0};
    uint32_t lateFlips{0};
    uint32_t cycleBreaks{0};
    uint32_t resyncs{0};
    double seconds{0.0}; ///< wall time from enable to quiesce
};

SegmentEnd RunStreamSegment(Ports::ProtocolRegisterIO& io, FireWireLibBusImpl& bus,
                            const SessionOptions& opts, uint32_t rateHz, DeviceState& dev,
                            AmdtpTxEncoder& encoder, FilePlayback* playback,
                            ISampleSource* enableSource, IrRuntime* ir,
                            const NuDclTxRingConfig& ringCfgBase, bool attachDispatcher,
                            double remainingSeconds, const bool& departed,
                            const SessionHooks& hooks, SegmentStats& stats,
                            uint32_t& outPendingRate, std::string& failure) {
    const bool fileMode = (playback != nullptr);
    const bool bindAtEnable = (enableSource != nullptr);
    ITxPlan* plan = hooks.txPlan;
    std::string error;

    // Session-long sources: silence through prefill and the sync lap; the
    // source is reattached exactly at GLOBAL_ENABLE (M2.6 decision 7). On a
    // recovery segment this is also what keeps the not-yet-played audio
    // waiting in the FIFO instead of draining into a ring the device cannot
    // hear.
    if (bindAtEnable && !encoder.SetSource(nullptr, error)) {
        failure = "silencing the source: " + error;
        return SegmentEnd::kFatal;
    }

    NuDclTxRingConfig ringCfg = ringCfgBase;
    ringCfg.attachIsochDispatcher = attachDispatcher;
    const uint32_t ringSlots = ringCfg.ringSlots;

    // A fresh ring object per segment: NuDclTxRing is one-shot by contract
    // (M2.7 decision 9).
    NuDclTxRing ring;
    if (!ring.Build(bus.LocalDeviceInterface(), ringCfg, error)) {
        failure = "ring Build: " + error;
        return SegmentEnd::kStartFailed;
    }
    if (plan != nullptr) {
        plan->SegmentStart(ring, ringCfg.slotBytes, encoder.DataPacketBytes(),
                           encoder.EmptyPacketBytes());
    }

    // Prefill lap 0: real stream shape, SYT_NO_INFO (cycle unknown until
    // stamps flow; the device is not enabled yet and never sees this lap).
    encoder.ResetStream();
    for (uint32_t i = 0; i < ringSlots; ++i) {
        uint32_t bytes = 0;
        if (plan != nullptr) {
            uint32_t sytOffset = 0;
            const bool data = plan->NextCycle(i, AmdtpTxEncoder::kCycleUnknown, &sytOffset);
            bytes = encoder.EncodeCycleExplicit(ring.SlotPayload(i),
                                                AmdtpTxEncoder::kCycleUnknown, data, sytOffset);
            plan->Encoded(i, AmdtpTxEncoder::kCycleUnknown, 0, data, sytOffset);
        } else {
            bytes = encoder.EncodeNextCycle(ring.SlotPayload(i), AmdtpTxEncoder::kCycleUnknown);
        }
        if (bytes != ring.SlotBytes(i)) {
            if (plan != nullptr) {
                plan->SegmentStop();
            }
            failure = "prefill size mismatch -- encoder/ring drift";
            return SegmentEnd::kFatal;
        }
    }

    if (!ring.Start(error)) {
        if (plan != nullptr) {
            plan->SegmentStop();
        }
        failure = "ring Start: " + error;
        return SegmentEnd::kStartFailed;
    }
    std::printf("  ring started: %u slots, channel %u at speed S%s (generation %u)\n",
                ringSlots, ring.AllocatedChannel(),
                ring.NegotiatedSpeed() == 0   ? "100"
                : ring.NegotiatedSpeed() == 1 ? "200"
                : ring.NegotiatedSpeed() == 2 ? "400"
                : ring.NegotiatedSpeed() == 3 ? "800"
                                              : "?",
                ring.StartGeneration());
    if (ring.NegotiatedSpeed() != 2) {
        // The S8 lesson: never let a non-S400 negotiation stand.
        if (plan != nullptr) {
            plan->SegmentStop();
        }
        ring.Stop();
        failure = "negotiated speed is not S400 -- refusing to stream";
        return SegmentEnd::kStartFailed;
    }

    // -- M2.8-B1: the IR ring (the device's TX stream listener). Built and
    //    started BEFORE any enable, extending START-BEFORE-ENABLE to both
    //    rings: the device transmits immediately on GLOBAL_ENABLE
    //    (dice-stream.c:449-450), so the listener must already be running.
    //    A fresh one-shot object per segment, like the TX ring; the isoch
    //    dispatcher is already attached (the TX ring's Build did it), so
    //    the IR config never re-attaches. Declared after `ring` so scope
    //    exit stops it first on the early-return paths (Stop is idempotent).
    NuDclRxRing irRing;
    if (ir != nullptr) {
        if (!irRing.Build(bus.LocalDeviceInterface(), ir->cfg, error)) {
            if (plan != nullptr) {
                plan->SegmentStop();
            }
            ring.Stop();
            failure = "IR ring Build: " + error;
            return SegmentEnd::kStartFailed;
        }
        if (!irRing.Start(error)) {
            if (plan != nullptr) {
                plan->SegmentStop();
            }
            ring.Stop();
            failure = "IR ring Start: " + error;
            return SegmentEnd::kStartFailed;
        }
        std::printf("  IR ring started: %u slots x %u B, channel %u at speed S%s\n",
                    irRing.RingSlots(), irRing.SlotCapacityBytes(), irRing.AllocatedChannel(),
                    irRing.NegotiatedSpeed() == 2 ? "400" : "?");
        if (irRing.NegotiatedSpeed() != 2) {
            if (plan != nullptr) {
                plan->SegmentStop();
            }
            irRing.Stop();
            ring.Stop();
            failure = "IR ring negotiated speed is not S400 -- refusing";
            return SegmentEnd::kStartFailed;
        }
        ir->sink->Configure(irRing.AllocatedChannel(), ir->expectedDbs);
        ir->sink->BeginSegment();
    }

    // -- wait for timestamps (cycle lock) --
    bool stamped = false;
    for (int i = 0; i < 100 && !stamped; ++i) {
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.01, true);
        for (uint32_t s = 0; s < ringSlots && !stamped; ++s) {
            stamped = ring.StatusAt(s, ringCfg.slotBytes[s] == ringCfg.altBytes[1] ? 1 : 0) != 0;
        }
    }
    if (!stamped) {
        if (plan != nullptr) {
            plan->SegmentStop();
        }
        ring.Stop();
        failure = "no timestamps within 1 s -- ring did not execute";
        return SegmentEnd::kStartFailed;
    }

    // -- RT filler: rewrite every slot with cycle-accurate SYT --
    dclprobe::MachTimebase timebase;
    const uint64_t periodNs = 750000ULL;
    dclprobe::TimeConstraintThread rt(timebase, periodNs, periodNs / 4, periodNs);
    FillerContext filler;
    filler.ring = &ring;
    filler.encoder = &encoder;
    filler.plan = plan;
    filler.sentAlt.resize(ringSlots);
    for (uint32_t i = 0; i < ringSlots; ++i) {
        filler.sentAlt[i] = ringCfg.slotBytes[i] == ringCfg.altBytes[1] ? 1 : 0;
    }
    if (ir != nullptr) {
        filler.irRing = &irRing;
        filler.irSink = ir->sink;
        filler.irLastStamp.assign(irRing.RingSlots(), 0);
    }
    // Everything after this point must stop the filler before the plan and
    // the ring go away: the RT thread dereferences both.
    auto stopFiller = [&]() {
        filler.stopFlag = 1;
        rt.RequestStop();
        rt.Join();
        if (plan != nullptr) {
            plan->SegmentStop();
        }
    };
    if (!rt.Start(&FillerTick, &filler)) {
        if (plan != nullptr) {
            plan->SegmentStop();
        }
        ring.Stop();
        failure = "RT filler thread failed to start";
        return SegmentEnd::kStartFailed;
    }
    // One full valid lap before the device may listen.
    const CFAbsoluteTime lapDeadline = CFAbsoluteTimeGetCurrent() + 2.0;
    while (filler.refills < ringSlots && CFAbsoluteTimeGetCurrent() < lapDeadline) {
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.05, true);
        if (plan != nullptr) {
            plan->Service(ring, filler.cursor, filler.refills);
        }
    }
    if (filler.refills < ringSlots) {
        stopFiller();
        ring.Stop();
        failure = "filler did not complete a lap -- stamps stalled?";
        return SegmentEnd::kStartFailed;
    }
    // Reported only now: the thread applies the policy itself once it runs.
    std::printf("  RT filler: time-constraint policy %s\n",
                rt.PolicyApplied() ? "GRANTED" : "REFUSED (running best-effort)");

    // -- point the device at the channels and enable (dice-stream.c order:
    //    the device's TX stream is armed FIRST -- start_streams(IN) writes
    //    TX_ISOCHRONOUS + TX_SPEED at :346-366 -- then RX, then the single
    //    GLOBAL_ENABLE that covers both directions) --
    if (opts.noEnable) {
        std::printf("  --no-enable: rings and filler only, the device stays disabled\n");
    } else {
        if (ir != nullptr) {
            if (!WriteQuad(io, dev.txIsochAddr, irRing.AllocatedChannel())) {
                stopFiller();
                irRing.Stop();
                ring.Stop();
                failure = "TX_ISOCHRONOUS write failed";
                return SegmentEnd::kStartFailed;
            }
            dev.txChannelSet = true;
            if (!WriteQuad(io, dev.txSpeedAddr, 2 /* S400 */)) {
                stopFiller();
                irRing.Stop();
                ring.Stop();
                failure = "TX_SPEED write failed";
                return SegmentEnd::kStartFailed;
            }
        }
        if (!WriteQuad(io, dev.rxIsochAddr, ring.AllocatedChannel())) {
            stopFiller();
            ring.Stop();
            failure = "RX_ISOCHRONOUS write failed";
            return SegmentEnd::kStartFailed;
        }
        dev.rxChannelSet = true;
        if (!WriteQuad(io, dev.enableAddr, 1)) {
            stopFiller();
            ring.Stop();
            failure = "GLOBAL_ENABLE write failed";
            return SegmentEnd::kStartFailed;
        }
        dev.deviceEnabled = true;
        if (bindAtEnable) {
            // The device is listening now: hand the encoder the real audio (M2.6
            // decision 7). A FIFO has been filling since StartThread() -- and
            // across a recovery it holds exactly where playback left off.
            if (!encoder.SetSource(enableSource, error)) {
                stopFiller();
                ring.Stop();
                failure = "binding the session source: " + error;
                return SegmentEnd::kFatal;
            }
            if (fileMode) {
                std::printf("  device enabled -- playing %u file(s) at %u Hz\n",
                            static_cast<unsigned>(playback->producer.Entries().size()), rateHz);
            } else {
                std::printf("  device enabled -- streaming the session source at %u Hz\n", rateHz);
            }
        } else {
            std::printf("  device enabled -- streaming %u s of %u Hz tone at %u Hz sample rate\n",
                        opts.runSeconds, opts.toneHz, rateHz);
        }
    }
    ReportState(hooks, SessionState::kStreaming);

    // -- run + monitor --
    const CFAbsoluteTime startTime = CFAbsoluteTimeGetCurrent();
    const double monitorPeriod = hooks.monitorPeriodSeconds > 0.0 ? hooks.monitorPeriodSeconds
                                 : fileMode                       ? 0.25
                                                                  : 2.0;
    double lastReport = 0.0;
    bool playlistDone = false;
    uint32_t irBlocksPrev = 0;   // heartbeat-window baseline for the rate estimate
    double irBlocksPrevAt = 0.0; // elapsed seconds at that baseline
    SegmentEnd end = SegmentEnd::kInterrupted;
    for (;;) {
        // File mode polls finer so the end of the playlist is noticed promptly;
        // the heartbeat below still prints every 2 s either way.
        PumpRunLoop(monitorPeriod);
        const double elapsed = CFAbsoluteTimeGetCurrent() - startTime;

        if (Interrupted(hooks)) {
            std::printf("  interrupted -- stopping and tearing down cleanly\n");
            end = SegmentEnd::kInterrupted;
            break;
        }
        if (filler.sizeMismatches != 0) {
            failure = "encoder/ring drift detected on the hot path";
            end = SegmentEnd::kFatal;
            break;
        }
        if (ring.ForceStopCount() != 0) {
            end = SegmentEnd::kBusReset;
            break;
        }
        if (ir != nullptr && irRing.ForceStopCount() != 0) {
            // A reset force-stops both channels; whichever edge lands first
            // ends the segment.
            end = SegmentEnd::kBusReset;
            break;
        }
        if (departed) {
            end = SegmentEnd::kDeparted;
            break;
        }
        if (ring.CurrentGeneration() != ring.StartGeneration()) {
            // Belt over the force-stop braces: a reset whose force-stop
            // callback was somehow missed must still not keep streaming
            // into the new generation.
            end = SegmentEnd::kBusReset;
            break;
        }
        if (hooks.pollCommand) {
            const SessionCommand cmd = hooks.pollCommand();
            if (cmd.kind == SessionCommand::Kind::kStop) {
                std::printf("  stop requested -- stopping and tearing down cleanly\n");
                end = SegmentEnd::kStopCommand;
                break;
            }
            if (cmd.kind == SessionCommand::Kind::kSetRate && cmd.rateHz != rateHz) {
                std::printf("  rate change requested: %u -> %u Hz -- quiescing the segment\n",
                            rateHz, cmd.rateHz);
                outPendingRate = cmd.rateHz;
                end = SegmentEnd::kReconfigure;
                break;
            }
        }

        if (plan != nullptr) {
            plan->Service(ring, filler.cursor, filler.refills);
        }
        if (hooks.onMonitor) {
            MonitorInfo info;
            info.deviceInterface = bus.LocalDeviceInterface();
            info.elapsedSeconds = elapsed;
            info.rateHz = rateHz;
            info.deviceEnabled = dev.deviceEnabled;
            info.fillerRefills = filler.refills;
            info.fillerCursor = filler.cursor;
            info.ringSlots = ringSlots;
            hooks.onMonitor(info);
        }

        if (elapsed - lastReport >= 2.0) {
            lastReport = elapsed;
            uint32_t status = 0;
            uint32_t extStatus = 0;
            char statusBuf[40];
            char extBuf[128];
            char fileBuf[64];
            char irBuf[160];
            char txBuf[80];
            fileBuf[0] = '\0';
            irBuf[0] = '\0';
            txBuf[0] = '\0';
            if (filler.lateFlips != 0 || filler.cycleBreaks != 0 || filler.resyncs != 0) {
                std::snprintf(txBuf, sizeof(txBuf), " tx[lateFlips=%u cycleBreaks=%u resyncs=%u]",
                              filler.lateFlips, filler.cycleBreaks, filler.resyncs);
            }
            if (fileMode) {
                std::snprintf(fileBuf, sizeof(fileBuf), " fifo=%u/%u under=%u",
                              playback->fifo.ReadableFrames(), playback->fifo.CapacityFrames(),
                              playback->source.UnderrunFrames());
            }
            if (ir != nullptr) {
                // Estimated device PCM rate over the heartbeat window: data
                // blocks are the device's sample clock made countable (one
                // block = one PCM frame; two under dual-wire). This is the
                // first Strategy B observable -- at --keep-source it shows
                // the device crystal's ppm offset against the host clock.
                const IrObserver& obs = ir->sink->Stats();
                const uint32_t blocksNow = obs.blocksAccum_;
                const double window = elapsed - irBlocksPrevAt;
                double estHz = 0.0;
                if (window > 0.0 && irBlocksPrevAt > 0.0) {
                    const uint32_t delta = blocksNow - irBlocksPrev; // wrap-safe
                    estHz = static_cast<double>(delta) *
                            (encoder.DualWire() ? 2.0 : 1.0) / window;
                }
                irBlocksPrev = blocksNow;
                irBlocksPrevAt = elapsed;
                std::snprintf(irBuf, sizeof(irBuf),
                              " ir[pkts=%u data=%u empty=%u bad=%u syt=%u/%u dbc!=%u "
                              "burst=%u est=%.1fHz]",
                              obs.packets_, obs.dataPackets_, obs.emptyPackets_,
                              obs.badPackets_, obs.sytValid_, obs.sytNoInfo_, obs.dbcBreaks_,
                              obs.maxBurst_, estHz);
            }
            const bool statusOk = ReadQuad(io, dev.statusAddr, status) &&
                                  ReadQuad(io, dev.extStatusAddr, extStatus);
            std::printf(
                "  t=%3us refills=%u callbacks=%u forceStops=%u gen=%u status=%s ext=%s%s%s%s\n",
                static_cast<unsigned>(elapsed + 0.5), filler.refills, ring.CallbackCount(),
                ring.ForceStopCount(), ring.CurrentGeneration(),
                statusOk ? DICE::FormatGlobalStatus(status, statusBuf, sizeof(statusBuf))
                         : "(read failed)",
                statusOk ? DICE::FormatExtStatus(extStatus, extBuf, sizeof(extBuf)) : "",
                fileBuf, irBuf, txBuf);
        }

        if (fileMode && playback->fifo.Drained()) {
            playlistDone = true;
            end = SegmentEnd::kPlaylistDone;
            break;
        }
        if (remainingSeconds > 0.0 && elapsed >= remainingSeconds) {
            end = SegmentEnd::kTimeLimit;
            break;
        }
    }
    stats.seconds = CFAbsoluteTimeGetCurrent() - startTime;

    if (playlistDone) {
        // The filler writes each slot a full lap ahead of its transmission, so
        // the last real frames are still in the ring at this point. Let them
        // leave before anything is torn down.
        PumpRunLoop(2.0 * static_cast<double>(ringSlots) / 8000.0 + 0.05);
        std::printf("  playlist finished\n");
    }

    // -- segment quiesce (M2.5 decision 7 order; the producer is
    //    session-scoped and survives segments) --
    stopFiller();
    if (end == SegmentEnd::kBusReset || end == SegmentEnd::kDeparted) {
        // The device disabled itself and dropped the owner on the reset
        // (dice.c:239-240, dice-stream.c:592-599) and our route is stale:
        // no writes into a stale generation (M2.7 decision 8). Recovery
        // re-establishes both on the fresh route.
        dev.rxChannelSet = false;
        dev.txChannelSet = false;
        dev.deviceEnabled = false;
        std::printf("  %s -- quiesced (filler + ring stopped; the FIFO holds position)\n",
                    end == SegmentEnd::kBusReset ? "bus reset" : "device departed");
    } else {
        // Linux finish_session order: stop the device's TX stream first
        // (stop_streams(IN), dice-stream.c:259), then RX, then clear enable.
        if (dev.txChannelSet) {
            (void)WriteQuad(io, dev.txIsochAddr, 0xFFFFFFFFu);
            dev.txChannelSet = false;
        }
        if (dev.rxChannelSet) {
            (void)WriteQuad(io, dev.rxIsochAddr, 0xFFFFFFFFu);
            dev.rxChannelSet = false;
        }
        if (dev.deviceEnabled) {
            (void)WriteQuad(io, dev.enableAddr, 0);
            dev.deviceEnabled = false;
        }
    }
    if (ir != nullptr) {
        irRing.Stop();
        const IrObserver& obs = ir->sink->Stats();
        std::printf("  ir segment: pkts=%u data=%u empty=%u bad=%u oversized=%u wrongCh=%u "
                    "wrongDbs=%u dbcBreaks=%u syt=%u/%u burst=%u callbacks=%u\n",
                    obs.packets_, obs.dataPackets_, obs.emptyPackets_, obs.badPackets_,
                    obs.oversized_, obs.wrongChannel_, obs.wrongDbs_, obs.dbcBreaks_,
                    obs.sytValid_, obs.sytNoInfo_, obs.maxBurst_, irRing.CallbackCount());
    }
    ring.Stop();

    // Scheduling report (dclprobe format, abbreviated) -- per segment, since
    // the RT thread's life is the segment's.
    const auto lateness = rt.Lateness().Summarize();
    std::printf("  RT: ticks=%llu overruns=%llu wake lateness p50=%lld p99=%lld max=%lld ns\n",
                static_cast<unsigned long long>(rt.Ticks()),
                static_cast<unsigned long long>(rt.Overruns()),
                static_cast<long long>(lateness.p50), static_cast<long long>(lateness.p99),
                static_cast<long long>(lateness.max));
    stats.refills = filler.refills;
    stats.callbacks = ring.CallbackCount();
    stats.forceStops = ring.ForceStopCount();
    stats.mismatches = filler.sizeMismatches;
    stats.lateFlips = filler.lateFlips;
    stats.cycleBreaks = filler.cycleBreaks;
    stats.resyncs = filler.resyncs;
    std::printf("  TX stamps: lateFlips=%u cycleBreaks=%u resyncs=%u\n", stats.lateFlips,
                stats.cycleBreaks, stats.resyncs);
    return end;
}

} // namespace

SessionResult RunAudioSession(FireWireLibBusImpl& bus, Discovery::DeviceRegistry& registry,
                              const SessionIdentity& identity, const SessionOptions& opts,
                              FilePlayback* playback, const SessionHooks& hooks) {
    SessionResult result;
    const Discovery::Guid64 guid = identity.guid;
    const std::string& label = identity.label;
    const auto routeOpt = registry.CurrentRoute(guid);
    if (!routeOpt || !*routeOpt) {
        result.failure = "no live route";
        return result;
    }
    const ScopedDeviceSession hold(bus, guid);
    // Rebound by RescanAndRoute after every bus reset / replug: the route
    // token is permanently stale once the generation bumps.
    std::optional<Ports::ProtocolRegisterIO> io;
    io.emplace(bus, bus, registry, *routeOpt);

    DICE::NotificationMailbox::Reset();
    NotifyState notifyState;
    DICE::NotificationMailbox::SetObserver(&notifyState, &OnDiceNotification);

    const InboundAddressSpace space = bus.RegisterInboundAddressSpace(
        4, [](const InboundWrite& write) {
            if (!DICE::NotificationMailbox::PublishInboundNotification(write.data.data(),
                                                                       write.data.size())) {
                std::fprintf(stderr, "  inbound write was not a lone quadlet -- ignored\n");
            }
        });
    if (!space.handle.IsValid()) {
        result.failure = "RegisterInboundAddressSpace failed";
        DICE::NotificationMailbox::ClearObserver(&notifyState);
        return result;
    }

    // Hot-plug edges (M2.7 decision 7): forwarded from the backend's IOKit
    // matching thunks, so they fire on this thread inside the run-loop
    // pumps. `departed` fires for ANY tracked device on the bound bus -- a
    // false positive just costs one quiesce + rescan + re-arm.
    bool departed = false;
    bus.SetBusEventObserver(
        []() { std::printf("  [bus] device arrival\n"); },
        [&departed]() {
            std::printf("  [bus] device departure\n");
            departed = true;
        });

    DeviceState dev;
    std::string failure;
    std::string error;
    uint32_t recoveries = 0;
    uint32_t reconfigures = 0;
    SegmentStats totals{};
    bool sessionOk = false;
    uint32_t rateHz = opts.rateHz; // mutable: rate changes (M2.8 decision 12)

    const bool fileMode = (playback != nullptr);
    AmdtpTxEncoder encoder;
    EncoderConfig encCfg;
    ToneSource tone;
    NuDclTxRingConfig ringCfg;
    IrRuntime ir; // M2.8-B1; configured below iff --ir-observe
    const bool irActive = opts.irObserve;
    ir.sink = hooks.irSink != nullptr ? hooks.irSink : &ir.observer;
    // The session-long source bound at GLOBAL_ENABLE: the file FIFO, or the
    // daemon's ring (M2.8-C). Tone mode binds before prefill (M2.5 verbatim).
    ISampleSource* const enableSource = fileMode ? &playback->source : hooks.source;
    const bool toneMode = (enableSource == nullptr);

    // Stops and joins the decoding thread on every exit path below -- it
    // must never outlive this scope (the M2.6 lifetime rule).
    struct ProducerGuard {
        FileProducer* producer;
        ~ProducerGuard() {
            if (producer != nullptr) {
                producer->RequestStop();
                producer->Join();
            }
        }
    } producerGuard = {fileMode ? &playback->producer : nullptr};

    // Rate-scoped wire geometry: encoder, ring slot pattern, IR ring config.
    // Run at session start and again after every accepted rate change.
    auto configureGeometry = [&](std::string& why) -> bool {
        encCfg.rateHz = rateHz;
        encCfg.pcmChannels = dev.pcmChannels;
        encCfg.midiPorts = dev.midiPorts;
        encCfg.sid = static_cast<uint8_t>(bus.GetLocalNodeID().value & 0x3F);
        if (!encoder.Configure(encCfg, error)) {
            why = "encoder Configure: " + error;
            return false;
        }
        if (irActive) {
            // The device's TX stream shares the session's PCM rate, so its
            // wire geometry (dual-wire, SYT_INTERVAL) is the encoder's own
            // derivation; the DBS prediction uses the TX layout registers.
            // Dual-wire applies to the device's TX too: Linux keep_resources
            // runs the same doubling for both directions
            // (dice-stream.c:155-195), and the layout registers do NOT
            // pre-double (the M2.7-E hardware finding, RX side).
            const uint32_t midiQuads = (dev.txMidi + 7u) / 8u;
            const uint32_t dbsTx =
                dev.txAudio * (encoder.DualWire() ? 2u : 1u) + midiQuads;
            // Slot capacity = predicted data packet (CIP + dbsTx quadlets x
            // SYT_INTERVAL blocks), doubled for headroom -- a bigger packet
            // is detected per-slot via the captured data_length and counted,
            // never parsed. The floor keeps a zero-audio TX observable.
            uint32_t capacity = 8u + 4u * dbsTx * encoder.SytInterval();
            capacity *= 2u;
            if (capacity < 96u) {
                capacity = 96u;
            }
            ir.cfg.ringSlots = 512;  // 64 ms lap; receive has no closure constraint
            ir.cfg.groupSlots = 16;    // one interrupt + stamp batch every 2 ms
            ir.cfg.callbackGroups = 4; // liveness only
            ir.cfg.slotCapacityBytes = capacity;
            ir.cfg.attachIsochDispatcher = false; // the TX ring's Build attaches it
            ir.expectedDbs = dbsTx;
            ir.txAudio = dev.txAudio;
            ir.txMidi = dev.txMidi;
            std::printf("  ir-observe: expecting DBS %u (%u audio%s + %u MIDI quadlet(s)), "
                        "slot capacity %u B, ring %u slots (groups of %u)\n",
                        dbsTx, dev.txAudio, encoder.DualWire() ? " dual-wire x2" : "",
                        midiQuads, capacity, ir.cfg.ringSlots, ir.cfg.groupSlots);
        }
        // Ring geometry: wire-family property (M2.7 plan, "rate-matrix
        // gift") -- the 44.1k family (44.1/88.2/176.4k) closes only at 640
        // cycles, the 48k family (48/96/192k) every 4 (64 = 16 periods, the
        // proven length). Built once per rate: the slot pattern is
        // rate-scoped and survives recovery; only the ring objects are
        // per-segment. The daemon overrides the length (M2.8-C: one 640-slot
        // geometry for both families, so the replay shaper's lead is 40 ms).
        ringCfg.ringSlots = hooks.ringSlotsOverride != 0 ? hooks.ringSlotsOverride
                            : (rateHz % 44100u == 0)     ? 640u
                                                         : 64u;
        ringCfg.groupSlots = 8;     // one interrupt + stamp batch per ms
        ringCfg.callbackGroups = 8; // liveness only
        // Alternate 0 = empty packet, alternate 1 = data packet (the filler
        // and the plan rely on this order).
        ringCfg.altBytes[0] = encoder.EmptyPacketBytes();
        ringCfg.altBytes[1] = encoder.DataPacketBytes();
        if (!encoder.BuildSlotPattern(ringCfg.ringSlots, ringCfg.slotBytes, error)) {
            why = "BuildSlotPattern: " + error;
            return false;
        }
        return true;
    };

    do {
        ReportState(hooks, SessionState::kBringingUp);
        if (BringUpDevice(*io, bus, opts, rateHz, notifyState, space, label, false, dev,
                          failure) != BringUp::kOk) {
            break;
        }

        // -- encoder + sample source --
        if (!configureGeometry(failure)) {
            break;
        }
        PublishDeviceInfo(hooks, dev, rateHz, encoder, ringCfg.ringSlots);

        if (toneMode) {
            // Tone mode is the M2.5 bring-up path verbatim: the tone is bound
            // before prefill, so what the ring carries from the first cycle is
            // exactly what M2.5 proved on both targets.
            if (!tone.Configure(dev.pcmChannels, rateHz, opts.toneHz, opts.toneAmplitude,
                                error)) {
                failure = "tone source: " + error;
                break;
            }
            if (!encoder.SetSource(&tone, error)) {
                failure = "tone source: " + error;
                break;
            }
        } else if (fileMode) {
            const uint32_t fifoFrames = static_cast<uint32_t>(
                (static_cast<uint64_t>(rateHz) * opts.fifoMs) / 1000ull);
            if (!playback->fifo.Configure(dev.pcmChannels, fifoFrames, error)) {
                failure = "sample FIFO: " + error;
                break;
            }
            if (!playback->producer.Bind(playback->fifo, dev.pcmChannels, error)) {
                failure = error;
                break;
            }
            std::printf("  producer FIFO: %u frames (%.0f ms) for %u channel(s)\n",
                        playback->fifo.CapacityFrames(),
                        1000.0 * playback->fifo.CapacityFrames() / rateHz,
                        dev.pcmChannels);
            // The encoder stays on silence until GLOBAL_ENABLE (M2.6 decision 7).
        } else if (enableSource->Channels() != dev.pcmChannels) {
            failure = "session source width does not match the device's PCM channel count";
            break;
        }

        if (fileMode && !playback->producer.StartThread(error)) {
            failure = "decoding thread: " + error;
            break;
        }

        // A playlist ends when it ends; --seconds only ever shortens it, and
        // the tone (which never ends by itself) keeps its M2.5 default
        // (decision 9). Counts time actually streamed, not time spent in
        // recovery.
        const double limitSeconds = (opts.runSeconds == 0 || (fileMode && !opts.secondsGiven))
                                        ? 0.0
                                        : static_cast<double>(opts.runSeconds);
        double streamedSeconds = 0.0;
        bool attachDispatcher = true; // once per process; false for recovery rings
        bool recoverySegment = false;

        for (;;) {
            if (limitSeconds > 0.0 && streamedSeconds >= limitSeconds) {
                sessionOk = true;
                break;
            }
            departed = false; // consume any stale edge before arming the segment
            SegmentStats stats;
            uint32_t pendingRate = 0;
            const double remaining = limitSeconds > 0.0 ? limitSeconds - streamedSeconds : 0.0;
            const SegmentEnd end =
                RunStreamSegment(*io, bus, opts, rateHz, dev, encoder, playback, enableSource,
                                 irActive ? &ir : nullptr, ringCfg, attachDispatcher, remaining,
                                 departed, hooks, stats, pendingRate, failure);
            attachDispatcher = false;
            totals.refills += stats.refills;
            totals.callbacks += stats.callbacks;
            totals.forceStops += stats.forceStops;
            totals.mismatches += stats.mismatches;
            streamedSeconds += stats.seconds;

            if (end == SegmentEnd::kPlaylistDone || end == SegmentEnd::kTimeLimit ||
                end == SegmentEnd::kInterrupted || end == SegmentEnd::kStopCommand) {
                sessionOk = true;
                break;
            }
            if (end == SegmentEnd::kFatal) {
                break;
            }
            if (end == SegmentEnd::kStartFailed && !recoverySegment) {
                break; // session start: fail fast, exactly the M2.5/M2.6 behavior
            }

            if (end == SegmentEnd::kReconfigure) {
                // -- rate change (M2.8 decision 12): the segment quiesced in
                //    Linux's finish_session order (both channels cleared,
                //    enable off, rings released); now select the new rate,
                //    re-read both layouts, rebuild the geometry, re-arm.
                //    Linux reserve order, dice-stream.c:265-324. --
                ++reconfigures;
                ReportState(hooks, SessionState::kReconfiguring);
                const uint32_t previousRate = rateHz;
                rateHz = pendingRate;
                std::string rateFailure;
                bool applied = false;
                BringUp st = BringUpDevice(*io, bus, opts, rateHz, notifyState, space, label,
                                           true, dev, rateFailure);
                if (st == BringUp::kOk &&
                    (dev.pcmChannels != encCfg.pcmChannels || dev.midiPorts != encCfg.midiPorts ||
                     (irActive && (dev.txAudio != ir.txAudio || dev.txMidi != ir.txMidi)))) {
                    rateFailure = "device stream layout changed with the rate -- not supported";
                    st = BringUp::kFatal;
                }
                if (st == BringUp::kOk && !configureGeometry(rateFailure)) {
                    st = BringUp::kFatal;
                }
                if (st == BringUp::kOk) {
                    applied = true;
                    if (toneMode && !tone.Configure(dev.pcmChannels, rateHz, opts.toneHz,
                                                    opts.toneAmplitude, error)) {
                        failure = "tone source: " + error;
                        break;
                    }
                    std::printf("  rate change applied: %u Hz\n", rateHz);
                } else {
                    std::printf("  rate change to %u Hz REFUSED (%s) -- restoring %u Hz\n",
                                rateHz, rateFailure.c_str(), previousRate);
                    rateHz = previousRate;
                    std::string restoreFailure;
                    BringUp back = BringUpDevice(*io, bus, opts, rateHz, notifyState, space,
                                                 label, true, dev, restoreFailure);
                    if (back == BringUp::kOk && !configureGeometry(restoreFailure)) {
                        back = BringUp::kFatal;
                    }
                    if (back != BringUp::kOk) {
                        failure = "could not restore the previous rate: " + restoreFailure;
                        if (hooks.onRateChangeDone) {
                            hooks.onRateChangeDone(rateHz, false, rateFailure);
                        }
                        break;
                    }
                }
                PublishDeviceInfo(hooks, dev, rateHz, encoder, ringCfg.ringSlots);
                if (hooks.onRateChangeDone) {
                    hooks.onRateChangeDone(rateHz, applied, rateFailure);
                }
                recoverySegment = true; // a failed re-arm is retried, never fail-fast
                continue;
            }

            if (opts.noRecover) {
                // Only reset/departure reach here (kStartFailed fails fast
                // above, and recovery segments cannot exist w/o recovery).
                // The reset cleared enable + owner device-side and the route
                // is stale: skip the device-facing teardown rather than
                // write into the old generation (decision 8).
                if (end == SegmentEnd::kBusReset) {
                    failure = "channel force-stopped (bus reset?) -- see counters above";
                } else if (end == SegmentEnd::kDeparted) {
                    failure = "device departed";
                }
                dev.claimed = false;
                dev.selectChanged = false;
                break;
            }

            // -- recovery (M2.7 decisions 7/8): one path for bus reset,
            //    replug, and a failed restart attempt --
            ++recoveries;
            ReportState(hooks, SessionState::kRecovering);
            const char* cause = end == SegmentEnd::kBusReset   ? "bus reset"
                                : end == SegmentEnd::kDeparted ? "device departed"
                                                               : failure.c_str();
            std::printf("  RECOVERY %u (%s): re-arming per the Linux dice_bus_reset sequence\n",
                        recoveries, cause);
            if (end == SegmentEnd::kBusReset || end == SegmentEnd::kDeparted) {
                // The reset cleared the claim device-side (dice.c:239-240).
                // A failed restart attempt (kStartFailed) saw NO reset: the
                // claim is still live and must survive to teardown if this
                // recovery is aborted -- clearing it here would leak the
                // OWNER (per-run address, unmatchable by any later run)
                // until a device power-cycle.
                dev.claimed = false;
            }

            bool recovered = false;
            const CFAbsoluteTime recoverStart = CFAbsoluteTimeGetCurrent();
            double nextNote = 5.0;
            for (;;) {
                if (Interrupted(hooks)) {
                    failure = "interrupted during recovery";
                    break;
                }
                if (hooks.pollCommand) {
                    // A stop while waiting for the device: no route to tear
                    // down against, same as the interrupt case.
                    const SessionCommand cmd = hooks.pollCommand();
                    if (cmd.kind == SessionCommand::Kind::kStop) {
                        failure = "stopped during recovery";
                        break;
                    }
                    if (cmd.kind == SessionCommand::Kind::kSetRate && cmd.rateHz != 0) {
                        // Adopt the new rate for the re-arm itself; the
                        // control plane learns the outcome from onDeviceInfo
                        // / onRateChangeDone below.
                        rateHz = cmd.rateHz;
                    }
                }
                // The firmware contemplates its navel for hundreds of ms
                // after a reset (dice-stream.c:592-596), and a replug takes
                // as long as the user takes: both look like scan misses.
                // Phases are time-bounded, attempts are not (decision 11).
                if (RescanAndRoute(bus, registry, guid, io)) {
                    BringUp st = BringUpDevice(*io, bus, opts, rateHz, notifyState, space, label,
                                               true, dev, failure);
                    if (st == BringUp::kOk && (dev.pcmChannels != encCfg.pcmChannels ||
                                               dev.midiPorts != encCfg.midiPorts)) {
                        failure = "device stream layout changed across recovery -- not resuming";
                        st = BringUp::kFatal;
                    }
                    if (st == BringUp::kOk && irActive &&
                        (dev.txAudio != ir.txAudio || dev.txMidi != ir.txMidi)) {
                        failure = "device TX layout changed across recovery -- not resuming";
                        st = BringUp::kFatal;
                    }
                    if (st == BringUp::kOk) {
                        // The CIP SID is the local node number, which the
                        // reset may have renumbered -- refresh it (Linux
                        // does the same in amdtp_stream_update). Configure
                        // also resets the SYT/DBC machines for the fresh
                        // segment; the bound source is untouched. A rate
                        // adopted during the wait rebuilds the geometry.
                        if (rateHz != encCfg.rateHz) {
                            if (!configureGeometry(failure)) {
                                st = BringUp::kFatal;
                            }
                        } else {
                            encCfg.sid = static_cast<uint8_t>(bus.GetLocalNodeID().value & 0x3F);
                            if (!encoder.Configure(encCfg, error)) {
                                failure = "encoder reconfigure: " + error;
                                st = BringUp::kFatal;
                            }
                        }
                        if (st == BringUp::kOk && toneMode &&
                            (!tone.Configure(dev.pcmChannels, rateHz, opts.toneHz,
                                             opts.toneAmplitude, error) ||
                             !encoder.SetSource(&tone, error))) {
                            failure = "tone source: " + error;
                            st = BringUp::kFatal;
                        }
                    }
                    if (st == BringUp::kOk) {
                        recovered = true;
                        break;
                    }
                    if (st == BringUp::kFatal) {
                        break;
                    }
                }
                const double waited = CFAbsoluteTimeGetCurrent() - recoverStart;
                if (waited >= nextNote) {
                    nextNote += 5.0;
                    std::printf(
                        "  waiting for the device (%.0f s) -- replug is fine, Ctrl-C aborts\n",
                        waited);
                }
                PumpRunLoop(0.25);
            }
            if (!recovered) {
                const auto liveRoute = registry.CurrentRoute(guid);
                if (!liveRoute || !*liveRoute) {
                    // The device never came back: device-facing teardown
                    // would only time out against a dead route, and the
                    // reset already cleared enable + owner device-side.
                    dev.claimed = false;
                    dev.selectChanged = false;
                }
                break;
            }
            std::printf("  recovered (attempt %u, %.1f s) -- restarting the stream\n",
                        recoveries, CFAbsoluteTimeGetCurrent() - recoverStart);
            PublishDeviceInfo(hooks, dev, rateHz, encoder, ringCfg.ringSlots);
            recoverySegment = true;
        }
    } while (false);

    // -- session teardown (M2.5 decision 7 order; each step gated on what
    //    was actually achieved -- the fail() unwind and the clean path are
    //    now one path, M2.7 decision 12) --
    ReportState(hooks, SessionState::kStopped);
    if (fileMode) {
        playback->producer.RequestStop();
        playback->producer.Join();
    }
    if (io) {
        // Linux finish_session order: the device's TX stream first, then RX,
        // then clear enable (dice-stream.c:256-263).
        if (dev.txChannelSet) {
            (void)WriteQuad(*io, dev.txIsochAddr, 0xFFFFFFFFu);
            dev.txChannelSet = false;
        }
        if (dev.rxChannelSet) {
            (void)WriteQuad(*io, dev.rxIsochAddr, 0xFFFFFFFFu);
            dev.rxChannelSet = false;
        }
        if (dev.deviceEnabled) {
            (void)WriteQuad(*io, dev.enableAddr, 0);
            dev.deviceEnabled = false;
        }
        if (dev.selectChanged) {
            (void)WriteQuad(*io, dev.clockSelectAddr, dev.originalSelect);
            PumpRunLoop(0.5);
            dev.selectChanged = false;
        }
        if (dev.claimed) {
            bool done = false;
            (void)io->CompareSwap64BE(dev.ownerAddress, dev.ownerValue, DICE::kOwnerNoOwner,
                                      [&](ASFW::Async::AsyncStatus status, uint64_t) {
                                          if (status != ASFW::Async::AsyncStatus::kSuccess) {
                                              std::fprintf(stderr,
                                                           "  OWNER release failed (%s)\n",
                                                           ASFW::Async::ToString(status));
                                          }
                                          done = true;
                                      });
            RunLoopUntil(done, 10.0);
            dev.claimed = false;
        }
    }
    bus.UnregisterInboundAddressSpace(space.handle);
    bus.SetBusEventObserver(nullptr, nullptr);
    DICE::NotificationMailbox::ClearObserver(&notifyState);

    std::printf("  totals: refills=%u callbacks=%u forceStops=%u mismatches=%u recoveries=%u",
                totals.refills, totals.callbacks, totals.forceStops, totals.mismatches,
                recoveries);
    if (reconfigures != 0) {
        std::printf(" reconfigures=%u", reconfigures);
    }
    std::printf("\n");
    if (irActive) {
        // B1 rung record. The recent ring is only read here, after every
        // segment's RT thread has been joined (the IrObserver contract).
        const IrObserver& obs = ir.sink->Stats();
        std::printf("  ir totals: pkts=%u data=%u empty=%u bad=%u oversized=%u wrongCh=%u "
                    "wrongDbs=%u dbcBreaks=%u syt=%u/%u (valid/noinfo) burst=%u\n",
                    obs.packets_, obs.dataPackets_, obs.emptyPackets_, obs.badPackets_,
                    obs.oversized_, obs.wrongChannel_, obs.wrongDbs_, obs.dbcBreaks_,
                    obs.sytValid_, obs.sytNoInfo_, obs.maxBurst_);
        const uint32_t recentCount = obs.RecentCount();
        if (recentCount != 0) {
            std::printf("  ir recent (oldest first; stamp=CYCLE_TIMER, hex fields):\n");
            for (uint32_t k = 0; k < recentCount; ++k) {
                const IrRecent& r = obs.Recent()[(obs.RecentStart() + k) % kIrRecentEntries];
                std::printf("    stamp=%08x syt=%04x dbc=%02x fdf=%02x len=%u blk=%u\n",
                            r.stamp, r.syt, r.dbc, r.fdf, r.lengthBytes, r.blocks);
            }
        }
    }
    bool streamHealthy = sessionOk;
    result.failure = failure;
    if (fileMode) {
        std::printf("  source: decoded=%u frames played=%u underruns=%u frames in %u event(s) "
                    "tail=%u files=%u\n",
                    playback->producer.FramesDecoded(), playback->fifo.PoppedFrames(),
                    playback->source.UnderrunFrames(), playback->source.UnderrunEvents(),
                    playback->source.TailFrames(), playback->producer.FilesCompleted());
        if (!playback->producer.LastError().empty() && streamHealthy) {
            streamHealthy = false;
            result.failure = "decode failed: " + playback->producer.LastError();
        }
        if (playback->source.UnderrunFrames() != 0 && streamHealthy) {
            // The milestone bar is gapless playback, and every underrun frame
            // is silence the device actually received. Not a warning. (A
            // recovery gap is NOT an underrun: the filler is stopped while
            // recovering, so nothing is pulled from the FIFO.)
            char buf[128];
            std::snprintf(buf, sizeof(buf),
                          "producer underran: %u frames of silence in %u event(s) -- playback "
                          "was not gapless",
                          playback->source.UnderrunFrames(), playback->source.UnderrunEvents());
            streamHealthy = false;
            result.failure = buf;
        }
    }

    result.ok = streamHealthy;
    if (result.ok) {
        result.failure.clear();
    }
    return result;
}

} // namespace legacyaudio::session
