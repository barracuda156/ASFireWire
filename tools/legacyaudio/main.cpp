// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 ASFireWire Project
//
// main.cpp -- tools/legacyaudio: the M2.5/M2.6/M2.7 composition root. Streams
// audio -- a host-generated test tone, or a WAV/AIFF playlist -- to a DICE
// audio device's RX stream 0 over a NuDCL isochronous ring at S400, per the
// frozen designs in ASFWDriver/Async/Legacy/BUILD_PLAN.md ("M2.5 plan",
// "M2.6 plan" and "M2.7 plan" -- read those first; every decision below is
// recorded there, this file is wiring).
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
// Source order (M2.6 decision 7): in file mode the encoder pulls silence
// through prefill and the sync lap and is switched to the FIFO exactly at
// GLOBAL_ENABLE, so playback starts where the device starts listening rather
// than a lap or two into the album.

#include "amdtp_tx_encoder.hpp"
#include "file_producer.hpp"
#include "ir_observer.hpp"
#include "sample_fifo.hpp"
#include "sample_source.hpp"

#include "../../ASFWDriver/Async/Legacy/FireWireLibBusImpl.hpp"
#include "../../ASFWDriver/Async/Interfaces/IInboundAddressSpacePort.hpp"
#include "../../ASFWDriver/Audio/Protocols/DICE/Core/DICENotificationMailbox.hpp"
#include "../../ASFWDriver/Audio/Protocols/DICE/Core/DICETransaction.hpp"
#include "../../ASFWDriver/Audio/Protocols/DICE/Core/DICETypes.hpp"
#include "../../ASFWDriver/ConfigROM/ROMScanner.hpp"
#include "../../ASFWDriver/Discovery/DeviceManager.hpp"
#include "../../ASFWDriver/Discovery/DeviceRegistry.hpp"
#include "../../ASFWDriver/Discovery/SpeedPolicy.hpp"
#include "../../ASFWDriver/Isoch/Legacy/NuDclRxRing.hpp"
#include "../../ASFWDriver/Isoch/Legacy/NuDclTxRing.hpp"
#include "../../ASFWDriver/Protocols/Ports/ProtocolRegisterIO.hpp"
#include "../dclprobe/rt_thread.hpp"

#include <CoreFoundation/CoreFoundation.h>

#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <string>
#include <vector>

using ASFW::Async::Legacy::FireWireLibBusImpl;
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

namespace {

// GLOBAL_CLOCK_CAPABILITIES source bit for ARX1 (sync to audio RX stream 1):
// Linux dice-interface.h:209 (CLOCK_CAP_SOURCE_ARX1). DICETypes.hpp has no
// source-cap constants yet; rate caps live in its low bits.
constexpr uint32_t kClockCapSourceArx1 = 0x01000000u;

// CYCLE_TIMER stamp decoding, proven on both targets (AVS_DIFF.md "PROBE
// COMPLETE"): seconds[31:25] | cycle[24:12] | offset[11:0], offset zeroed.
constexpr uint32_t StampCycle(uint32_t stamp) { return (stamp >> 12) & 0x1FFFu; }

// Ctrl-C must reach the teardown path, not kill the process: an unbounded run
// (--loop, or a long album) that dies mid-stream leaves OWNER claimed and
// GLOBAL_ENABLE set, which the next run then has to fight (the M2-E round-one
// lesson, self-inflicted).
volatile std::sig_atomic_t gInterrupted = 0;

extern "C" void OnInterrupt(int /*signal*/) {
    if (gInterrupted != 0) {
        // Second Ctrl-C: the user wants out now, dirty teardown and all.
        (void)std::signal(SIGINT, SIG_DFL);
        (void)std::raise(SIGINT);
        return;
    }
    gInterrupted = 1;
}

struct Options {
    unsigned settleSeconds = 2;
    // 0 means "no limit": with a playlist the natural end is the end of the
    // audio, and --seconds only ever shortens it (M2.6 decision 9).
    unsigned runSeconds = 30;
    bool secondsGiven = false;
    uint32_t rateHz = 48000;
    uint32_t toneHz = 440;
    double toneAmplitude = 0.1;
    std::vector<std::string> files; ///< empty = the M2.5 test tone
    bool loop = false;
    unsigned fifoMs = 250;
    // Sync-to-stream is the default (BUILD_PLAN.md M2.5 decision-6
    // amendment): a cycle-timer-paced sender has exactly one clean clock
    // topology. TEMPORARY policy -- the HAL-tier end state is device-master
    // (Strategy B); do not propagate the host clock once HAL lands.
    bool sourceArx1 = true;
    // M2.7 decision 11: recovery on by default; this restores the fail-fast
    // M2.5/M2.6 behavior for debugging.
    bool noRecover = false;
    // M2.8-B1: also listen to the device's TX stream (duplex arming + IR
    // ring + CIP observation). Off by default -- the proven M2.5-M2.7
    // behavior is byte-identical without it.
    bool irObserve = false;
};

void PrintUsage(const char* argv0) {
    std::printf(
        "usage: %s [options] [file.wav|file.aiff ...]\n"
        "\n"
        "Streams audio to the first DICE audio candidate on the bus (RX stream\n"
        "0) over a NuDCL isoch ring at S400: a test tone by default, or the\n"
        "given PCM files. Survives bus resets and yank/replug mid-play. See\n"
        "ASFWDriver/Async/Legacy/BUILD_PLAN.md, \"M2.5\"/\"M2.6\"/\"M2.7 plan\".\n"
        "\n"
        "  --file PATH    add a file to the playlist (repeatable; bare paths work too)\n"
        "                 WAV PCM 16/24-bit LE, AIFF/AIFF-C 16/24-bit (NONE/twos/sowt).\n"
        "                 No resampling: the file rate must equal --rate.\n"
        "  --loop         repeat the playlist (ends on --seconds, or Ctrl-C)\n"
        "  --fifo-ms N    producer buffer depth in ms (default 250)\n"
        "  --settle N     seconds to wait after Open() before scanning (default 2)\n"
        "  --seconds N    streaming duration; default 30 for the tone, and\n"
        "                 \"until the playlist ends\" for files (0 = no limit)\n"
        "  --rate R       48000 (default), 44100, 88200, 96000, 176400, 192000\n"
        "                 (caps-gated on the device; >96k runs the DICE dual-wire\n"
        "                 layout: AMDTP at half rate, two frames per data block)\n"
        "  --tone HZ      sine frequency (default 440; ignored in file mode)\n"
        "  --amp A        linear amplitude 0..1 (default 0.1 = -20 dBFS)\n"
        "  --keep-source  leave the device clock SOURCE untouched (Linux snd-dice\n"
        "                 behavior). The device may then free-run its internal\n"
        "                 clock against our bus-locked stream and slip audibly.\n"
        "                 DEFAULT selects ARX1 (device slaves to our stream) for\n"
        "                 the session and restores the original source on exit;\n"
        "                 attempted even when caps do not advertise ARX1 (readback\n"
        "                 arbitrates, refusal falls back to the original source).\n"
        "                 --source-arx1 is accepted for compatibility (default).\n"
        "  --no-recover   fail fast on a bus reset or unplug (default: quiesce,\n"
        "                 re-claim, re-arm and resume from the FIFO -- yank and\n"
        "                 replug mid-play is expected to recover by itself)\n"
        "  --ir-observe   (M2.8-B1 probe) also listen to the device's TX stream:\n"
        "                 claim a second isoch channel, arm TX_ISOCHRONOUS +\n"
        "                 TX_SPEED before the single GLOBAL_ENABLE, and record\n"
        "                 CIP observations (SYT validity, DBC continuity, packet\n"
        "                 cadence, estimated device rate). Observation only --\n"
        "                 no audio is consumed from the stream yet\n"
        "  --help\n",
        argv0);
}

bool ParseArgs(int argc, char** argv, Options& opts, bool& wantHelp) {
    for (int i = 1; i < argc; ++i) {
        const std::string arg(argv[i]);
        auto numeric = [&](unsigned long& out) -> bool {
            if (i + 1 >= argc) {
                return false;
            }
            char* end = nullptr;
            out = std::strtoul(argv[++i], &end, 10);
            return end != argv[i] && *end == '\0';
        };
        unsigned long value = 0;
        if (arg == "--help" || arg == "-h") {
            wantHelp = true;
            return true;
        } else if (arg == "--settle" && numeric(value)) {
            opts.settleSeconds = static_cast<unsigned>(value);
        } else if (arg == "--seconds" && numeric(value)) {
            opts.runSeconds = static_cast<unsigned>(value);
            opts.secondsGiven = true;
        } else if (arg == "--fifo-ms" && numeric(value)) {
            opts.fifoMs = static_cast<unsigned>(value);
        } else if (arg == "--file" && (i + 1) < argc) {
            opts.files.push_back(argv[++i]);
        } else if (arg == "--loop") {
            opts.loop = true;
        } else if (arg == "--rate" && numeric(value)) {
            opts.rateHz = static_cast<uint32_t>(value);
        } else if (arg == "--tone" && numeric(value)) {
            opts.toneHz = static_cast<uint32_t>(value);
        } else if (arg == "--amp" && (i + 1) < argc) {
            char* end = nullptr;
            opts.toneAmplitude = std::strtod(argv[++i], &end);
            if (end == argv[i] || *end != '\0') {
                return false;
            }
        } else if (arg == "--source-arx1") {
            opts.sourceArx1 = true; // compatibility: now the default
        } else if (arg == "--keep-source") {
            opts.sourceArx1 = false;
        } else if (arg == "--no-recover") {
            opts.noRecover = true;
        } else if (arg == "--ir-observe") {
            opts.irObserve = true;
        } else if (!arg.empty() && arg[0] != '-') {
            opts.files.push_back(arg); // bare path: `legacyaudio side-a.wav`
        } else {
            std::fprintf(stderr, "unrecognised argument: %s\n", arg.c_str());
            return false;
        }
    }
    return true;
}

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
// Refill-on-consume, the dclprobe-proven pattern: each tick walks the ring
// from its cursor over freshly stamped slots (the hardware stamps them in
// ring order) and re-encodes each for its next lap. The slot's OWN stamp
// gives the cycle it just transmitted in; + ringSlots = the cycle its next
// transmission lands on. Hot path is buffer writes only -- zero Notify().
struct FillerContext {
    NuDclTxRing* ring{nullptr};
    legacyaudio::AmdtpTxEncoder* encoder{nullptr};
    uint32_t cursor{0};
    std::vector<uint32_t> lastStamp; // pre-sized before Start; RT never allocates
    volatile uint32_t refills{0};
    volatile uint32_t sizeMismatches{0};
    volatile uint32_t stopFlag{0};

    // M2.8-B1 IR observation (--ir-observe only; irRing == nullptr otherwise).
    // Same stamp-change walk as the TX loop, on the same tick.
    NuDclRxRing* irRing{nullptr};
    legacyaudio::IrObserver* irObserver{nullptr};
    uint32_t irCursor{0};
    std::vector<uint32_t> irLastStamp; // pre-sized before Start
};

bool FillerTick(void* context, uint64_t /*nowAbs*/, uint64_t /*deadlineAbs*/) {
    auto* ctx = static_cast<FillerContext*>(context);
    NuDclTxRing* ring = ctx->ring;
    const uint32_t ringSlots = ring->RingSlots();
    for (;;) {
        const uint32_t slot = ctx->cursor;
        const uint32_t stamp = ring->TimestampAt(slot);
        if (stamp == ctx->lastStamp[slot]) {
            break; // hardware hasn't reached this slot again yet
        }
        ctx->lastStamp[slot] = stamp;
        const uint32_t nextCycle = (StampCycle(stamp) + ringSlots) & 0x1FFFu;
        const uint32_t bytes =
            ctx->encoder->EncodeNextCycle(ring->SlotPayload(slot), nextCycle);
        if (bytes != ring->SlotBytes(slot)) {
            // Encoder/ring pattern drift -- fatal by design (BUILD_PLAN.md
            // M2.5 decision 4). Stop filling; main notices and aborts.
            ctx->sizeMismatches = ctx->sizeMismatches + 1;
            return false;
        }
        ctx->refills = ctx->refills + 1;
        ctx->cursor = (slot + 1) % ringSlots;
    }

    // IR observation rides the same tick: walk freshly stamped receive slots
    // and hand each to the observer. Read barrier between the stamp load and
    // the slot bytes -- the kernel wrote the buffer before the stamp, and
    // the consumer must not speculate the data load past the stamp check
    // (matters on PPC; free on x86).
    if (ctx->irRing != nullptr) {
        NuDclRxRing* ir = ctx->irRing;
        const uint32_t irSlots = ir->RingSlots();
        ctx->irObserver->TickBegin();
        for (;;) {
            const uint32_t slot = ctx->irCursor;
            const uint32_t stamp = ir->TimestampAt(slot);
            if (stamp == ctx->irLastStamp[slot]) {
                break;
            }
            ctx->irLastStamp[slot] = stamp;
            __sync_synchronize();
            ctx->irObserver->ConsumeSlot(ir->SlotData(slot), ir->SlotCapacityBytes(), stamp);
            ctx->irCursor = (slot + 1) % irSlots;
        }
        ctx->irObserver->TickEnd();
    }
    return ctx->stopFlag == 0;
}

// M2.8-B1: session-scoped IR observation state (--ir-observe). The ring
// config is rate-scoped like the TX slot pattern; the ring OBJECT is
// per-segment like the TX ring; the observer's counters accumulate across
// segments (continuity trackers reset per segment).
struct IrRuntime {
    NuDclRxRingConfig cfg;
    legacyaudio::IrObserver observer;
    uint32_t expectedDbs{0};
    uint32_t txAudio{0}; ///< layout-change guard across recovery
    uint32_t txMidi{0};
};

// ---- the audio session against one routed device ----

/// File-mode state, owned by main() so the decoding thread can never outlive
/// the FIFO it pushes into. Declaration order is the lifetime contract:
/// producer destructs (stop + join) before the FIFO it writes to.
struct FilePlayback {
    legacyaudio::SampleFifo fifo;
    legacyaudio::FifoSource source;
    legacyaudio::FileProducer producer;

    FilePlayback() : fifo(), source(fifo), producer() {}
};

struct SessionResult {
    bool ok{false};
    std::string failure;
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
/// bring-up sequence shared by session start and recovery, mirroring Linux,
/// which runs the same start path after dice_bus_reset re-registers the
/// owner (dice.c:235-244, dice-stream.c:382-468). The owner value is
/// recomputed with the CURRENT local node id, exactly as Linux does
/// (dice-transaction.c:176-181); a stored owner whose low 48 bits carry THIS
/// run's notification-space address is ours from any earlier claim this run
/// (any node id, any number of resets) and is accepted as the CAS expected
/// value alongside NO_OWNER -- the device normally forgets its owner on a
/// bus reset (dice.c:239-240) but is not obliged to have.
BringUp BringUpDevice(Ports::ProtocolRegisterIO& io, FireWireLibBusImpl& bus,
                      const Options& opts, NotifyState& notifyState,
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
            if (entry.hz == opts.rateHz) {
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
    if (!DICE::DiceClockCapsSupportRate(dev.global.clockCaps, opts.rateHz)) {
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
    io.emplace(bus, bus, registry, *routeOpt);
    return true;
}

// ---- one streaming segment: ring build -> enable -> monitor -> quiesce ----

enum class SegmentEnd {
    kStartFailed, ///< before the device was enabled -- retriable after recovery
    kFatal,       ///< encoder/ring drift or source binding -- never retried
    kInterrupted,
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
    double seconds{0.0}; ///< wall time from enable to quiesce
};

SegmentEnd RunStreamSegment(Ports::ProtocolRegisterIO& io, FireWireLibBusImpl& bus,
                            const Options& opts, DeviceState& dev,
                            legacyaudio::AmdtpTxEncoder& encoder, FilePlayback* playback,
                            IrRuntime* ir, const NuDclTxRingConfig& ringCfgBase,
                            bool attachDispatcher, double remainingSeconds,
                            const bool& departed, SegmentStats& stats,
                            std::string& failure) {
    const bool fileMode = (playback != nullptr);
    std::string error;

    // File mode: silence through prefill and the sync lap; the FIFO is
    // reattached exactly at GLOBAL_ENABLE (M2.6 decision 7). On a recovery
    // segment this is also what keeps the not-yet-played audio waiting in
    // the FIFO instead of draining into a ring the device cannot hear.
    if (fileMode && !encoder.SetSource(nullptr, error)) {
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

    // Prefill lap 0: real stream shape, SYT_NO_INFO (cycle unknown until
    // stamps flow; the device is not enabled yet and never sees this lap).
    encoder.ResetStream();
    for (uint32_t i = 0; i < ringSlots; ++i) {
        const uint32_t bytes = encoder.EncodeNextCycle(
            ring.SlotPayload(i), legacyaudio::AmdtpTxEncoder::kCycleUnknown);
        if (bytes != ring.SlotBytes(i)) {
            failure = "prefill size mismatch -- encoder/ring drift";
            return SegmentEnd::kFatal;
        }
    }

    if (!ring.Start(error)) {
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
            ring.Stop();
            failure = "IR ring Build: " + error;
            return SegmentEnd::kStartFailed;
        }
        if (!irRing.Start(error)) {
            ring.Stop();
            failure = "IR ring Start: " + error;
            return SegmentEnd::kStartFailed;
        }
        std::printf("  IR ring started: %u slots x %u B, channel %u at speed S%s\n",
                    irRing.RingSlots(), irRing.SlotCapacityBytes(), irRing.AllocatedChannel(),
                    irRing.NegotiatedSpeed() == 2 ? "400" : "?");
        if (irRing.NegotiatedSpeed() != 2) {
            irRing.Stop();
            ring.Stop();
            failure = "IR ring negotiated speed is not S400 -- refusing";
            return SegmentEnd::kStartFailed;
        }
        ir->observer.Configure(irRing.AllocatedChannel(), ir->expectedDbs);
        ir->observer.BeginSegment();
    }

    // -- wait for timestamps (cycle lock) --
    bool stamped = false;
    for (int i = 0; i < 100 && !stamped; ++i) {
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.01, true);
        for (uint32_t s = 0; s < ringSlots && !stamped; ++s) {
            stamped = ring.TimestampAt(s) != 0;
        }
    }
    if (!stamped) {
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
    filler.lastStamp.assign(ringSlots, 0);
    if (ir != nullptr) {
        filler.irRing = &irRing;
        filler.irObserver = &ir->observer;
        filler.irLastStamp.assign(irRing.RingSlots(), 0);
    }
    if (!rt.Start(&FillerTick, &filler)) {
        ring.Stop();
        failure = "RT filler thread failed to start";
        return SegmentEnd::kStartFailed;
    }
    std::printf("  RT filler: time-constraint policy %s\n",
                rt.PolicyApplied() ? "GRANTED" : "REFUSED (running best-effort)");

    // One full valid lap before the device may listen.
    const CFAbsoluteTime lapDeadline = CFAbsoluteTimeGetCurrent() + 2.0;
    while (filler.refills < ringSlots && CFAbsoluteTimeGetCurrent() < lapDeadline) {
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.05, true);
    }
    if (filler.refills < ringSlots) {
        filler.stopFlag = 1;
        rt.RequestStop();
        rt.Join();
        ring.Stop();
        failure = "filler did not complete a lap -- stamps stalled?";
        return SegmentEnd::kStartFailed;
    }

    // -- point the device at the channels and enable (dice-stream.c order:
    //    the device's TX stream is armed FIRST -- start_streams(IN) writes
    //    TX_ISOCHRONOUS + TX_SPEED at :346-366 -- then RX, then the single
    //    GLOBAL_ENABLE that covers both directions) --
    if (ir != nullptr) {
        if (!WriteQuad(io, dev.txIsochAddr, irRing.AllocatedChannel())) {
            filler.stopFlag = 1;
            rt.RequestStop();
            rt.Join();
            irRing.Stop();
            ring.Stop();
            failure = "TX_ISOCHRONOUS write failed";
            return SegmentEnd::kStartFailed;
        }
        dev.txChannelSet = true;
        if (!WriteQuad(io, dev.txSpeedAddr, 2 /* S400 */)) {
            filler.stopFlag = 1;
            rt.RequestStop();
            rt.Join();
            irRing.Stop();
            ring.Stop();
            failure = "TX_SPEED write failed";
            return SegmentEnd::kStartFailed;
        }
    }
    if (!WriteQuad(io, dev.rxIsochAddr, ring.AllocatedChannel())) {
        filler.stopFlag = 1;
        rt.RequestStop();
        rt.Join();
        ring.Stop();
        failure = "RX_ISOCHRONOUS write failed";
        return SegmentEnd::kStartFailed;
    }
    dev.rxChannelSet = true;
    if (!WriteQuad(io, dev.enableAddr, 1)) {
        filler.stopFlag = 1;
        rt.RequestStop();
        rt.Join();
        ring.Stop();
        failure = "GLOBAL_ENABLE write failed";
        return SegmentEnd::kStartFailed;
    }
    dev.deviceEnabled = true;
    if (fileMode) {
        // The device is listening now: hand the encoder the real audio (M2.6
        // decision 7). The FIFO has been filling since StartThread() -- and
        // across a recovery it holds exactly where playback left off.
        if (!encoder.SetSource(&playback->source, error)) {
            filler.stopFlag = 1;
            rt.RequestStop();
            rt.Join();
            ring.Stop();
            failure = "binding the file source: " + error;
            return SegmentEnd::kFatal;
        }
        std::printf("  device enabled -- playing %u file(s) at %u Hz\n",
                    static_cast<unsigned>(playback->producer.Entries().size()), opts.rateHz);
    } else {
        std::printf("  device enabled -- streaming %u s of %u Hz tone at %u Hz sample rate\n",
                    opts.runSeconds, opts.toneHz, opts.rateHz);
    }

    // -- run + monitor --
    const CFAbsoluteTime startTime = CFAbsoluteTimeGetCurrent();
    double lastReport = 0.0;
    bool playlistDone = false;
    uint32_t irBlocksPrev = 0;   // heartbeat-window baseline for the rate estimate
    double irBlocksPrevAt = 0.0; // elapsed seconds at that baseline
    SegmentEnd end = SegmentEnd::kInterrupted;
    for (;;) {
        // File mode polls finer so the end of the playlist is noticed promptly;
        // the heartbeat below still prints every 2 s either way.
        PumpRunLoop(fileMode ? 0.25 : 2.0);
        const double elapsed = CFAbsoluteTimeGetCurrent() - startTime;

        if (gInterrupted != 0) {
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

        if (elapsed - lastReport >= 2.0) {
            lastReport = elapsed;
            uint32_t status = 0;
            uint32_t extStatus = 0;
            char statusBuf[40];
            char extBuf[128];
            char fileBuf[64];
            char irBuf[160];
            fileBuf[0] = '\0';
            irBuf[0] = '\0';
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
                const uint32_t blocksNow = ir->observer.blocksAccum_;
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
                              ir->observer.packets_, ir->observer.dataPackets_,
                              ir->observer.emptyPackets_, ir->observer.badPackets_,
                              ir->observer.sytValid_, ir->observer.sytNoInfo_,
                              ir->observer.dbcBreaks_, ir->observer.maxBurst_, estHz);
            }
            const bool statusOk = ReadQuad(io, dev.statusAddr, status) &&
                                  ReadQuad(io, dev.extStatusAddr, extStatus);
            std::printf(
                "  t=%3us refills=%u callbacks=%u forceStops=%u gen=%u status=%s ext=%s%s%s\n",
                static_cast<unsigned>(elapsed + 0.5), filler.refills, ring.CallbackCount(),
                ring.ForceStopCount(), ring.CurrentGeneration(),
                statusOk ? DICE::FormatGlobalStatus(status, statusBuf, sizeof(statusBuf))
                         : "(read failed)",
                statusOk ? DICE::FormatExtStatus(extStatus, extBuf, sizeof(extBuf)) : "",
                fileBuf, irBuf);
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
    filler.stopFlag = 1;
    rt.RequestStop();
    rt.Join();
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
        std::printf("  ir segment: pkts=%u data=%u empty=%u bad=%u oversized=%u wrongCh=%u "
                    "wrongDbs=%u dbcBreaks=%u syt=%u/%u burst=%u callbacks=%u\n",
                    ir->observer.packets_, ir->observer.dataPackets_,
                    ir->observer.emptyPackets_, ir->observer.badPackets_,
                    ir->observer.oversized_, ir->observer.wrongChannel_,
                    ir->observer.wrongDbs_, ir->observer.dbcBreaks_, ir->observer.sytValid_,
                    ir->observer.sytNoInfo_, ir->observer.maxBurst_, irRing.CallbackCount());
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
    return end;
}

SessionResult RunAudioSession(FireWireLibBusImpl& bus, Discovery::DeviceRegistry& registry,
                              Discovery::Guid64 guid, const std::string& label,
                              const Options& opts, FilePlayback* playback) {
    SessionResult result;
    const auto routeOpt = registry.CurrentRoute(guid);
    if (!routeOpt || !*routeOpt) {
        result.failure = "no live route";
        return result;
    }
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
    SegmentStats totals{};
    bool sessionOk = false;

    const bool fileMode = (playback != nullptr);
    legacyaudio::AmdtpTxEncoder encoder;
    legacyaudio::EncoderConfig encCfg;
    legacyaudio::ToneSource tone;
    NuDclTxRingConfig ringCfg;
    IrRuntime ir; // M2.8-B1; configured below iff --ir-observe
    const bool irActive = opts.irObserve;

    // Stops and joins the decoding thread on every exit path below -- it
    // must never outlive this scope (the M2.6 lifetime rule).
    struct ProducerGuard {
        legacyaudio::FileProducer* producer;
        ~ProducerGuard() {
            if (producer != nullptr) {
                producer->RequestStop();
                producer->Join();
            }
        }
    } producerGuard = {fileMode ? &playback->producer : nullptr};

    do {
        if (BringUpDevice(*io, bus, opts, notifyState, space, label, false, dev, failure) !=
            BringUp::kOk) {
            break;
        }

        // -- encoder + sample source --
        encCfg.rateHz = opts.rateHz;
        encCfg.pcmChannels = dev.pcmChannels;
        encCfg.midiPorts = dev.midiPorts;
        encCfg.sid = static_cast<uint8_t>(bus.GetLocalNodeID().value & 0x3F);
        if (!encoder.Configure(encCfg, error)) {
            failure = "encoder Configure: " + error;
            break;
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
            ir.cfg.groupSlots = 16;  // guaranteed update + liveness every 2 ms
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

        if (!fileMode) {
            // Tone mode is the M2.5 bring-up path verbatim: the tone is bound
            // before prefill, so what the ring carries from the first cycle is
            // exactly what M2.5 proved on both targets.
            if (!tone.Configure(dev.pcmChannels, opts.rateHz, opts.toneHz, opts.toneAmplitude,
                                error)) {
                failure = "tone source: " + error;
                break;
            }
            if (!encoder.SetSource(&tone, error)) {
                failure = "tone source: " + error;
                break;
            }
        } else {
            const uint32_t fifoFrames = static_cast<uint32_t>(
                (static_cast<uint64_t>(opts.rateHz) * opts.fifoMs) / 1000ull);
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
                        1000.0 * playback->fifo.CapacityFrames() / opts.rateHz,
                        dev.pcmChannels);
            // The encoder stays on silence until GLOBAL_ENABLE (M2.6 decision 7).
        }

        if (fileMode && !playback->producer.StartThread(error)) {
            failure = "decoding thread: " + error;
            break;
        }

        // Ring geometry: wire-family property (M2.7 plan, "rate-matrix
        // gift") -- the 44.1k family (44.1/88.2/176.4k) closes only at 640
        // cycles, the 48k family (48/96/192k) every 4 (64 = 16 periods, the
        // proven length). Built once: the slot pattern is rate-scoped and
        // survives recovery; only the ring objects are per-segment.
        ringCfg.ringSlots = (opts.rateHz % 44100u == 0) ? 640u : 64u;
        ringCfg.groupSlots = 6; // dclprobe's proven liveness-callback granularity
        if (!encoder.BuildSlotPattern(ringCfg.ringSlots, ringCfg.slotBytes, error)) {
            failure = "BuildSlotPattern: " + error;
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
            const double remaining = limitSeconds > 0.0 ? limitSeconds - streamedSeconds : 0.0;
            const SegmentEnd end =
                RunStreamSegment(*io, bus, opts, dev, encoder, playback,
                                 irActive ? &ir : nullptr, ringCfg, attachDispatcher,
                                 remaining, departed, stats, failure);
            attachDispatcher = false;
            totals.refills += stats.refills;
            totals.callbacks += stats.callbacks;
            totals.forceStops += stats.forceStops;
            totals.mismatches += stats.mismatches;
            streamedSeconds += stats.seconds;

            if (end == SegmentEnd::kPlaylistDone || end == SegmentEnd::kTimeLimit ||
                end == SegmentEnd::kInterrupted) {
                sessionOk = true;
                break;
            }
            if (end == SegmentEnd::kFatal) {
                break;
            }
            if (end == SegmentEnd::kStartFailed && !recoverySegment) {
                break; // session start: fail fast, exactly the M2.5/M2.6 behavior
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
                if (gInterrupted != 0) {
                    failure = "interrupted during recovery";
                    break;
                }
                // The firmware contemplates its navel for hundreds of ms
                // after a reset (dice-stream.c:592-596), and a replug takes
                // as long as the user takes: both look like scan misses.
                // Phases are time-bounded, attempts are not (decision 11).
                if (RescanAndRoute(bus, registry, guid, io)) {
                    BringUp st = BringUpDevice(*io, bus, opts, notifyState, space, label, true,
                                               dev, failure);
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
                        // segment; the bound source is untouched.
                        encCfg.sid = static_cast<uint8_t>(bus.GetLocalNodeID().value & 0x3F);
                        if (!encoder.Configure(encCfg, error)) {
                            failure = "encoder reconfigure: " + error;
                            st = BringUp::kFatal;
                        } else if (!fileMode && !encoder.SetSource(&tone, error)) {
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
            recoverySegment = true;
        }
    } while (false);

    // -- session teardown (M2.5 decision 7 order; each step gated on what
    //    was actually achieved -- the fail() unwind and the clean path are
    //    now one path, M2.7 decision 12) --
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

    std::printf("  totals: refills=%u callbacks=%u forceStops=%u mismatches=%u recoveries=%u\n",
                totals.refills, totals.callbacks, totals.forceStops, totals.mismatches,
                recoveries);
    if (irActive) {
        // B1 rung record. The recent ring is only read here, after every
        // segment's RT thread has been joined (the IrObserver contract).
        std::printf("  ir totals: pkts=%u data=%u empty=%u bad=%u oversized=%u wrongCh=%u "
                    "wrongDbs=%u dbcBreaks=%u syt=%u/%u (valid/noinfo) burst=%u\n",
                    ir.observer.packets_, ir.observer.dataPackets_, ir.observer.emptyPackets_,
                    ir.observer.badPackets_, ir.observer.oversized_, ir.observer.wrongChannel_,
                    ir.observer.wrongDbs_, ir.observer.dbcBreaks_, ir.observer.sytValid_,
                    ir.observer.sytNoInfo_, ir.observer.maxBurst_);
        const uint32_t recentCount = ir.observer.RecentCount();
        if (recentCount != 0) {
            std::printf("  ir recent (oldest first; stamp=CYCLE_TIMER, hex fields):\n");
            for (uint32_t k = 0; k < recentCount; ++k) {
                const legacyaudio::IrRecent& r =
                    ir.observer.Recent()[(ir.observer.RecentStart() + k) %
                                         legacyaudio::kIrRecentEntries];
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

} // namespace

int main(int argc, char** argv) {
    // Line-buffer stdout even into a pipe (`| tee`): the session record must
    // reach the log as it happens. Fully-buffered stdout lost two M2.7-E rung
    // records -- a Ctrl-C'd run dies via SIG_DFL re-raise (OnInterrupt), which
    // never flushes stdio, and the first press's feedback was itself sitting
    // invisible in the buffer, inviting the fatal second press.
    (void)std::setvbuf(stdout, nullptr, _IOLBF, 0);
    Options opts;
    bool wantHelp = false;
    if (!ParseArgs(argc, argv, opts, wantHelp)) {
        PrintUsage(argv[0]);
        return 2;
    }
    if (wantHelp) {
        PrintUsage(argv[0]);
        return 0;
    }
    switch (opts.rateHz) {
    case 44100:
    case 48000:
    case 88200:
    case 96000:
    case 176400:
    case 192000:
        break;
    default:
        std::fprintf(stderr,
                     "--rate must be one of 44100/48000/88200/96000/176400/192000\n");
        return 2;
    }

    std::printf("legacyaudio -- AMDTP audio streamer (M2.5/M2.6/M2.7)\n");
    (void)std::signal(SIGINT, &OnInterrupt);

    // Playlist pre-flight BEFORE the bus is opened (M2.6 decision 10): a typo'd
    // path or an out-of-rate file must not cost an OWNER claim on the device.
    FilePlayback playback;
    const bool fileMode = !opts.files.empty();
    if (fileMode) {
        std::string error;
        if (!playback.producer.Prepare(opts.files, opts.rateHz, opts.loop, error)) {
            std::fprintf(stderr, "playlist: %s\n", error.c_str());
            return 2;
        }
        const std::vector<legacyaudio::PlaylistEntry>& entries = playback.producer.Entries();
        std::printf("playlist: %u file(s), %.1f s at %u Hz%s\n",
                    static_cast<unsigned>(entries.size()),
                    static_cast<double>(playback.producer.TotalFrames()) / opts.rateHz,
                    opts.rateHz, opts.loop ? " (looping)" : "");
        for (std::size_t i = 0; i < entries.size(); ++i) {
            const legacyaudio::PcmFormat& format = entries[i].format;
            std::printf("  %s: %s %u-bit %s, %u ch, %llu frames\n", entries[i].path.c_str(),
                        format.container, static_cast<unsigned>(format.bitsPerSample),
                        format.littleEndian ? "LE" : "BE",
                        static_cast<unsigned>(format.channels),
                        static_cast<unsigned long long>(format.frameCount));
        }
    }

    FireWireLibBusImpl bus;
    std::string error;
    if (!bus.Open(error)) {
        std::fprintf(stderr, "Open() failed: %s\n", error.c_str());
        return 1;
    }
    std::printf("Open() ok. localNodeID=%u generation=%u\n",
                static_cast<unsigned>(bus.GetLocalNodeID().value),
                static_cast<unsigned>(bus.GetGeneration().value));

    if (opts.settleSeconds != 0) {
        std::printf("settling %u s for bus reset + node discovery...\n", opts.settleSeconds);
        PumpRunLoop(opts.settleSeconds);
    }

    const std::vector<uint8_t> nodes = bus.DiscoveredRemoteNodes();
    if (nodes.empty()) {
        std::printf("no remote nodes found -- is the device attached and powered?\n");
        bus.Close();
        return 0;
    }

    Discovery::SpeedPolicy speedPolicy;
    const Discovery::ROMScannerParams params;
    Discovery::ROMScanner scanner(bus, speedPolicy, params);
    Discovery::ROMScanRequest request;
    request.gen = bus.GetGeneration();
    request.localNodeId = bus.GetLocalNodeID().value;
    request.targetNodes = nodes;

    bool scanDone = false;
    std::vector<Discovery::ConfigROM> scannedRoms;
    if (!scanner.Start(request, [&](Discovery::Generation, std::vector<Discovery::ConfigROM> roms,
                                    bool) {
            scannedRoms = std::move(roms);
            scanDone = true;
        })) {
        std::fprintf(stderr, "ROMScanner::Start() returned false\n");
        bus.Close();
        return 1;
    }
    if (!RunLoopUntil(scanDone, 30.0)) {
        std::fprintf(stderr, "scan TIMEOUT\n");
        bus.Close();
        return 1;
    }

    Discovery::DeviceRegistry registry;
    Discovery::DeviceManager deviceManager;
    int exitCode = 0;
    bool ranSession = false;

    for (const auto& rom : scannedRoms) {
        const Discovery::LinkPolicy link = speedPolicy.ForNode(static_cast<uint8_t>(rom.nodeId));
        const Discovery::DeviceRecord record = registry.UpsertFromROM(rom, link);
        const auto device = deviceManager.UpsertDevice(record, rom);
        if (!device || !device->IsAudioCandidate()) {
            continue;
        }
        const std::string label =
            "node " + std::to_string(rom.nodeId) + " (" + std::string(device->GetModelName()) + ")";
        std::printf("\n== %s: GUID=0x%016llx -- streaming ==\n", label.c_str(),
                    static_cast<unsigned long long>(record.guid));
        ranSession = true;
        const SessionResult sr =
            RunAudioSession(bus, registry, record.guid, label, opts, fileMode ? &playback : nullptr);
        if (sr.ok) {
            std::printf("== %s: session completed cleanly ==\n", label.c_str());
        } else {
            std::printf("== %s: session FAILED: %s ==\n", label.c_str(), sr.failure.c_str());
            exitCode = 1;
        }
        break; // one device per run: this is a bring-up tool, not a mixer
    }

    if (!ranSession) {
        std::printf("no DICE audio candidate found -- nothing to stream to.\n");
    }
    bus.Close();
    return exitCode;
}
