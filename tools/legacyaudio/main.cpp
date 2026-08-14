// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 ASFireWire Project
//
// main.cpp -- tools/legacyaudio: the M2.5/M2.6 composition root. Streams
// audio -- a host-generated test tone, or a WAV/AIFF playlist -- to a DICE
// audio device's RX stream 0 over a NuDCL isochronous ring at S400, per the
// frozen designs in ASFWDriver/Async/Legacy/BUILD_PLAN.md ("M2.5 plan" and
// "M2.6 plan" -- read those first; every decision below is recorded there,
// this file is wiring).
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
#include "../../ASFWDriver/Isoch/Legacy/NuDclTxRing.hpp"
#include "../../ASFWDriver/Protocols/Ports/ProtocolRegisterIO.hpp"
#include "../dclprobe/rt_thread.hpp"

#include <CoreFoundation/CoreFoundation.h>

#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

using ASFW::Async::Legacy::FireWireLibBusImpl;
using ASFW::Async::InboundAddressSpace;
using ASFW::Async::InboundWrite;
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
};

void PrintUsage(const char* argv0) {
    std::printf(
        "usage: %s [options] [file.wav|file.aiff ...]\n"
        "\n"
        "Streams audio to the first DICE audio candidate on the bus (RX stream\n"
        "0) over a NuDCL isoch ring at S400: a test tone by default, or the\n"
        "given PCM files. See ASFWDriver/Async/Legacy/BUILD_PLAN.md, \"M2.5\n"
        "plan\" and \"M2.6 plan\".\n"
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
    return ctx->stopFlag == 0;
}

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

SessionResult RunAudioSession(FireWireLibBusImpl& bus, Discovery::DeviceRegistry& registry,
                              Discovery::Guid64 guid, const std::string& label,
                              const Options& opts, FilePlayback* playback) {
    SessionResult result;
    const auto routeOpt = registry.CurrentRoute(guid);
    if (!routeOpt || !*routeOpt) {
        result.failure = "no live route";
        return result;
    }
    Ports::ProtocolRegisterIO io(bus, bus, registry, *routeOpt);
    DICE::DICETransaction dice(io);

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

    // Everything below funnels through this cleanup path; state accumulates
    // so teardown mirrors exactly what was set up (BUILD_PLAN.md M2.5
    // decision 7 ordering).
    bool claimed = false;
    bool selectChanged = false;
    bool deviceEnabled = false;
    bool rxChannelSet = false;
    uint32_t originalSelect = 0;
    uint64_t ownerValue = 0;
    DICE::GeneralSections sections{};
    ASFW::Async::FWAddress ownerAddress{};
    ASFW::Async::FWAddress clockSelectAddr{};
    ASFW::Async::FWAddress enableAddr{};
    ASFW::Async::FWAddress rxIsochAddr{};

    auto fail = [&](const std::string& why) -> SessionResult {
        result.failure = why;
        if (rxChannelSet) {
            (void)WriteQuad(io, rxIsochAddr, 0xFFFFFFFFu);
        }
        if (deviceEnabled) {
            (void)WriteQuad(io, enableAddr, 0);
        }
        if (selectChanged) {
            (void)WriteQuad(io, clockSelectAddr, originalSelect);
            PumpRunLoop(0.5);
        }
        if (claimed) {
            bool done = false;
            (void)io.CompareSwap64BE(ownerAddress, ownerValue, DICE::kOwnerNoOwner,
                                     [&](ASFW::Async::AsyncStatus, uint64_t) { done = true; });
            RunLoopUntil(done, 10.0);
        }
        bus.UnregisterInboundAddressSpace(space.handle);
        DICE::NotificationMailbox::ClearObserver(&notifyState);
        return result;
    };

    // -- sections + global state --
    bool done = false;
    IOReturn ioStatus = kIOReturnError;
    dice.ReadGeneralSections([&](IOReturn status, DICE::GeneralSections s) {
        ioStatus = status;
        sections = s;
        done = true;
    });
    if (!RunLoopUntil(done, 10.0) || ioStatus != kIOReturnSuccess) {
        return fail("ReadGeneralSections failed");
    }

    done = false;
    ioStatus = kIOReturnError;
    DICE::GlobalState global{};
    dice.ReadGlobalState(sections, [&](IOReturn status, DICE::GlobalState g) {
        ioStatus = status;
        global = g;
        done = true;
    });
    if (!RunLoopUntil(done, 10.0) || ioStatus != kIOReturnSuccess) {
        return fail("ReadGlobalState failed");
    }

    char capsBuf[128];
    std::printf("  %s pre-claim: owner=0x%016llx rate=%u Hz select=0x%08x caps=0x%08x ext=%s\n",
                label.c_str(), static_cast<unsigned long long>(global.owner),
                global.sampleRate, global.clockSelect, global.clockCaps,
                DICE::FormatExtStatus(global.extStatus, capsBuf, sizeof(capsBuf)));
    if (global.owner != DICE::kOwnerNoOwner) {
        // The M2-E round-one lesson: a pre-claimed OWNER on a legacy Mac is
        // almost always the vendor kext (WeissFirewireAudio,
        // tc.tctechnologies.driver.WeissFirewire), which re-loads on boot and
        // makes the CAS below fail lock_compare_fail. Say so up front.
        std::printf("  NOTE: OWNER is already claimed. If the claim below fails, unload the\n"
                    "  vendor driver first: sudo kextunload -b tc.tctechnologies.driver.WeissFirewire\n");
    }

    ownerAddress = DICE::MakeDICEAddress(sections.global.offset + DICE::GlobalOffset::kOwnerHi);
    clockSelectAddr =
        DICE::MakeDICEAddress(sections.global.offset + DICE::GlobalOffset::kClockSelect);
    enableAddr = DICE::MakeDICEAddress(sections.global.offset + DICE::GlobalOffset::kEnable);

    // -- OWNER claim (legacydice recipe, incl. the stale-claim reassert) --
    const uint64_t base48 =
        (static_cast<uint64_t>(space.address.addressHi) << 32) | space.address.addressLo;
    const uint64_t localNodeId =
        0xFFC0ULL | (static_cast<uint64_t>(bus.GetLocalNodeID().value) & 0x3FULL);
    ownerValue = (localNodeId << DICE::kOwnerNodeShift) | base48;
    const uint64_t expectedOwner =
        (global.owner == ownerValue) ? ownerValue : DICE::kOwnerNoOwner;

    done = false;
    ASFW::Async::AsyncStatus casStatus{};
    uint64_t previousOwner = 0;
    (void)io.CompareSwap64BE(ownerAddress, expectedOwner, ownerValue,
                             [&](ASFW::Async::AsyncStatus status, uint64_t previous) {
                                 casStatus = status;
                                 previousOwner = previous;
                                 done = true;
                             });
    if (!RunLoopUntil(done, 10.0) || casStatus != ASFW::Async::AsyncStatus::kSuccess) {
        return fail(std::string("OWNER CompareSwap64BE failed (") +
                    ASFW::Async::ToString(casStatus) + ")");
    }
    if (previousOwner != DICE::kOwnerNoOwner && previousOwner != ownerValue) {
        char buf[96];
        std::snprintf(buf, sizeof(buf), "OWNER held by 0x%016llx -- not claiming",
                      static_cast<unsigned long long>(previousOwner));
        return fail(buf);
    }
    claimed = true;
    std::printf("  OWNER claimed (notification space 0x%04x:%08x)\n", space.address.addressHi,
                space.address.addressLo);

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
            return fail("rate not in the DICE rate table");
        }
    }
    if (!DICE::DiceClockCapsSupportRate(global.clockCaps, opts.rateHz)) {
        return fail("device caps lack the requested rate");
    }
    originalSelect = global.clockSelect;
    uint32_t targetSelect = (originalSelect & ~DICE::ClockSelect::kRateMask) |
                            (targetRateIdx << DICE::ClockSelect::kRateShift);
    if (opts.sourceArx1) {
        if ((global.clockCaps & kClockCapSourceArx1) == 0) {
            // This firmware does not advertise the bit, but snd-firewire-ctl-
            // services documents arx1 as a real INT202/INT203 clock-source cap
            // (protocols/dice/src/weiss/normal.rs, WeissInt203Protocol), so
            // attempt the write anyway; the readback below arbitrates, and a
            // refusal falls back to the rate-only select.
            std::printf("  --source-arx1: caps 0x%08x do not advertise ARX1 -- attempting anyway\n",
                        global.clockCaps);
        }
        targetSelect = (targetSelect & ~DICE::ClockSelect::kSourceMask) |
                       static_cast<uint32_t>(DICE::ClockSource::ARX1);
    }
    if (targetSelect != originalSelect) {
        const unsigned acceptedBefore = notifyState.acceptedCount;
        if (!WriteQuad(io, clockSelectAddr, targetSelect)) {
            return fail("CLOCK_SELECT write failed");
        }
        selectChanged = true;
        // Linux waits NOTIFICATION_TIMEOUT_MS=100 for NOTIFY_CLOCK_ACCEPTED
        // and treats a value-unchanged write's missing notification as
        // success (dice-stream.c:92-96); generous 2 s here.
        bool sawAccepted = false;
        for (int i = 0; i < 20 && !sawAccepted; ++i) {
            CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.1, true);
            sawAccepted = notifyState.acceptedCount > acceptedBefore;
        }
        uint32_t readback = 0;
        if (!ReadQuad(io, clockSelectAddr, readback)) {
            return fail("CLOCK_SELECT readback failed");
        }
        if (readback != targetSelect) {
            const uint32_t rateOnly = (originalSelect & ~DICE::ClockSelect::kRateMask) |
                                      (targetRateIdx << DICE::ClockSelect::kRateShift);
            if (opts.sourceArx1 && readback == rateOnly) {
                std::printf("  device refused ARX1 source (readback 0x%08x) -- "
                            "continuing on the original source\n",
                            readback);
                targetSelect = rateOnly;
            } else {
                return fail("CLOCK_SELECT readback mismatch");
            }
        }
        std::printf("  clock select 0x%08x -> 0x%08x (accepted=%s)\n", originalSelect,
                    targetSelect, sawAccepted ? "yes" : "NO");
    }

    // -- RX stream 0 parameters (dice-stream.c get_register_params) --
    const uint32_t rxBase = sections.rxStreamFormat.offset;
    uint32_t rxCount = 0;
    uint32_t rxSizeQuads = 0;
    if (!ReadQuad(io, DICE::MakeDICEAddress(rxBase + DICE::RxOffset::kNumber), rxCount) ||
        !ReadQuad(io, DICE::MakeDICEAddress(rxBase + DICE::RxOffset::kSize), rxSizeQuads)) {
        return fail("RX_NUMBER/RX_SIZE read failed");
    }
    if (rxCount == 0) {
        return fail("device reports zero RX streams");
    }
    uint32_t pcmChannels = 0;
    uint32_t midiPorts = 0;
    if (!ReadQuad(io, DICE::MakeDICEAddress(rxBase + DICE::RxOffset::kNumberAudio),
                  pcmChannels) ||
        !ReadQuad(io, DICE::MakeDICEAddress(rxBase + DICE::RxOffset::kNumberMidi), midiPorts)) {
        return fail("RX stream 0 audio/midi count read failed");
    }
    rxIsochAddr = DICE::MakeDICEAddress(rxBase + DICE::RxOffset::kIsochronous);
    std::printf("  RX: %u stream(s) (stride %u quadlets), stream 0: %u audio + %u MIDI\n",
                rxCount, rxSizeQuads, pcmChannels, midiPorts);
    if (pcmChannels == 0 || pcmChannels > 16) {
        return fail("implausible RX PCM channel count");
    }

    // -- encoder + sample source --
    legacyaudio::AmdtpTxEncoder encoder;
    legacyaudio::EncoderConfig encCfg;
    encCfg.rateHz = opts.rateHz;
    encCfg.pcmChannels = pcmChannels;
    encCfg.midiPorts = midiPorts;
    encCfg.sid = static_cast<uint8_t>(bus.GetLocalNodeID().value & 0x3F);
    std::string error;
    if (!encoder.Configure(encCfg, error)) {
        return fail("encoder Configure: " + error);
    }

    const bool fileMode = (playback != nullptr);
    legacyaudio::ToneSource tone;
    if (!fileMode) {
        // Tone mode is the M2.5 bring-up path verbatim: the tone is bound
        // before prefill, so what the ring carries from the first cycle is
        // exactly what M2.5 proved on both targets.
        if (!tone.Configure(pcmChannels, opts.rateHz, opts.toneHz, opts.toneAmplitude, error)) {
            return fail("tone source: " + error);
        }
        if (!encoder.SetSource(&tone, error)) {
            return fail("tone source: " + error);
        }
    } else {
        const uint32_t fifoFrames = static_cast<uint32_t>(
            (static_cast<uint64_t>(opts.rateHz) * opts.fifoMs) / 1000ull);
        if (!playback->fifo.Configure(pcmChannels, fifoFrames, error)) {
            return fail("sample FIFO: " + error);
        }
        if (!playback->producer.Bind(playback->fifo, pcmChannels, error)) {
            return fail(error);
        }
        std::printf("  producer FIFO: %u frames (%.0f ms) for %u channel(s)\n",
                    playback->fifo.CapacityFrames(),
                    1000.0 * playback->fifo.CapacityFrames() / opts.rateHz, pcmChannels);
        // The encoder stays on silence until GLOBAL_ENABLE (M2.6 decision 7).
    }

    // Stops and joins the decoding thread on every exit path below, including
    // the `return fail(...)`s -- it must never outlive this scope.
    struct ProducerGuard {
        legacyaudio::FileProducer* producer;
        ~ProducerGuard() {
            if (producer != nullptr) {
                producer->RequestStop();
                producer->Join();
            }
        }
    } producerGuard = {fileMode ? &playback->producer : nullptr};

    if (fileMode && !playback->producer.StartThread(error)) {
        return fail("decoding thread: " + error);
    }

    // Ring geometry: both wire-proven on both targets (48k: 64 DCLs = 8 ms;
    // 44.1k: 640 DCLs = 80 ms -- the cadence closure forces the big ring).
    // Ring length is a wire-family property (M2.7 plan, "rate-matrix gift"):
    // the 44.1k family (44.1/88.2/176.4k) closes only at 640 cycles, the 48k
    // family (48/96/192k) every 4 (64 = 16 periods, the proven length).
    const uint32_t ringSlots = (opts.rateHz % 44100u == 0) ? 640u : 64u;
    NuDclTxRingConfig ringCfg;
    ringCfg.ringSlots = ringSlots;
    ringCfg.groupSlots = 6; // dclprobe's proven liveness-callback granularity
    if (!encoder.BuildSlotPattern(ringSlots, ringCfg.slotBytes, error)) {
        return fail("BuildSlotPattern: " + error);
    }

    NuDclTxRing ring;
    if (!ring.Build(bus.LocalDeviceInterface(), ringCfg, error)) {
        return fail("ring Build: " + error);
    }

    // Prefill lap 0: real stream shape, SYT_NO_INFO (cycle unknown until
    // stamps flow; the device is not enabled yet and never sees this lap).
    encoder.ResetStream();
    for (uint32_t i = 0; i < ringSlots; ++i) {
        const uint32_t bytes =
            encoder.EncodeNextCycle(ring.SlotPayload(i), legacyaudio::AmdtpTxEncoder::kCycleUnknown);
        if (bytes != ring.SlotBytes(i)) {
            return fail("prefill size mismatch -- encoder/ring drift");
        }
    }

    if (!ring.Start(error)) {
        return fail("ring Start: " + error);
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
        return fail("negotiated speed is not S400 -- refusing to stream");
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
        return fail("no timestamps within 1 s -- ring did not execute");
    }

    // -- RT filler: rewrite every slot with cycle-accurate SYT --
    dclprobe::MachTimebase timebase;
    const uint64_t periodNs = 750000ULL;
    dclprobe::TimeConstraintThread rt(timebase, periodNs, periodNs / 4, periodNs);
    FillerContext filler;
    filler.ring = &ring;
    filler.encoder = &encoder;
    filler.lastStamp.assign(ringSlots, 0);
    if (!rt.Start(&FillerTick, &filler)) {
        ring.Stop();
        return fail("RT filler thread failed to start");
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
        return fail("filler did not complete a lap -- stamps stalled?");
    }

    // -- point the device at the channel and enable (dice-stream.c order) --
    if (!WriteQuad(io, rxIsochAddr, ring.AllocatedChannel())) {
        filler.stopFlag = 1;
        rt.RequestStop();
        rt.Join();
        ring.Stop();
        return fail("RX_ISOCHRONOUS write failed");
    }
    rxChannelSet = true;
    if (!WriteQuad(io, enableAddr, 1)) {
        filler.stopFlag = 1;
        rt.RequestStop();
        rt.Join();
        ring.Stop();
        return fail("GLOBAL_ENABLE write failed");
    }
    deviceEnabled = true;
    if (fileMode) {
        // The device is listening now: hand the encoder the real audio (M2.6
        // decision 7). The FIFO has been filling since StartThread(), so the
        // first pull is already served from a full buffer.
        if (!encoder.SetSource(&playback->source, error)) {
            filler.stopFlag = 1;
            rt.RequestStop();
            rt.Join();
            ring.Stop();
            return fail("binding the file source: " + error);
        }
        std::printf("  device enabled -- playing %u file(s) at %u Hz\n",
                    static_cast<unsigned>(playback->producer.Entries().size()), opts.rateHz);
    } else {
        std::printf("  device enabled -- streaming %u s of %u Hz tone at %u Hz sample rate\n",
                    opts.runSeconds, opts.toneHz, opts.rateHz);
    }

    // -- run + monitor --
    const ASFW::Async::FWAddress statusAddr =
        DICE::MakeDICEAddress(sections.global.offset + DICE::GlobalOffset::kStatus);
    const ASFW::Async::FWAddress extStatusAddr =
        DICE::MakeDICEAddress(sections.global.offset + DICE::GlobalOffset::kExtStatus);
    // A playlist ends when it ends; --seconds only ever shortens it, and the
    // tone (which never ends by itself) keeps its M2.5 default (decision 9).
    const double limitSeconds = (opts.runSeconds == 0 || (fileMode && !opts.secondsGiven))
                                    ? 0.0
                                    : static_cast<double>(opts.runSeconds);
    const CFAbsoluteTime startTime = CFAbsoluteTimeGetCurrent();
    double lastReport = 0.0;
    bool streamHealthy = true;
    bool playlistDone = false;
    for (;;) {
        // File mode polls finer so the end of the playlist is noticed promptly;
        // the heartbeat below still prints every 2 s either way.
        PumpRunLoop(fileMode ? 0.25 : 2.0);
        const double elapsed = CFAbsoluteTimeGetCurrent() - startTime;

        if (gInterrupted != 0) {
            std::printf("  interrupted -- stopping and tearing down cleanly\n");
            break;
        }
        if (filler.sizeMismatches != 0) {
            streamHealthy = false;
            result.failure = "encoder/ring drift detected on the hot path";
            break;
        }
        if (ring.ForceStopCount() != 0) {
            streamHealthy = false;
            result.failure = "channel force-stopped (bus reset?) -- see counters above";
            break;
        }

        if (elapsed - lastReport >= 2.0) {
            lastReport = elapsed;
            uint32_t status = 0;
            uint32_t extStatus = 0;
            char statusBuf[40];
            char extBuf[128];
            char fileBuf[64];
            fileBuf[0] = '\0';
            if (fileMode) {
                std::snprintf(fileBuf, sizeof(fileBuf), " fifo=%u/%u under=%u",
                              playback->fifo.ReadableFrames(), playback->fifo.CapacityFrames(),
                              playback->source.UnderrunFrames());
            }
            const bool statusOk =
                ReadQuad(io, statusAddr, status) && ReadQuad(io, extStatusAddr, extStatus);
            std::printf(
                "  t=%3us refills=%u callbacks=%u forceStops=%u gen=%u status=%s ext=%s%s\n",
                static_cast<unsigned>(elapsed + 0.5), filler.refills, ring.CallbackCount(),
                ring.ForceStopCount(), ring.CurrentGeneration(),
                statusOk ? DICE::FormatGlobalStatus(status, statusBuf, sizeof(statusBuf))
                         : "(read failed)",
                statusOk ? DICE::FormatExtStatus(extStatus, extBuf, sizeof(extBuf)) : "",
                fileBuf);
        }

        if (fileMode && playback->fifo.Drained()) {
            playlistDone = true;
            break;
        }
        if (limitSeconds > 0.0 && elapsed >= limitSeconds) {
            break;
        }
    }

    if (playlistDone) {
        // The filler writes each slot a full lap ahead of its transmission, so
        // the last real frames are still in the ring at this point. Let them
        // leave before anything is torn down.
        PumpRunLoop(2.0 * static_cast<double>(ringSlots) / 8000.0 + 0.05);
        std::printf("  playlist finished\n");
    }

    // -- teardown (M2.5 decision 7 order) --
    filler.stopFlag = 1;
    rt.RequestStop();
    rt.Join();
    if (fileMode) {
        playback->producer.RequestStop();
        playback->producer.Join();
    }
    (void)WriteQuad(io, rxIsochAddr, 0xFFFFFFFFu);
    rxChannelSet = false;
    (void)WriteQuad(io, enableAddr, 0);
    deviceEnabled = false;
    ring.Stop();
    if (selectChanged) {
        (void)WriteQuad(io, clockSelectAddr, originalSelect);
        PumpRunLoop(0.5);
        selectChanged = false;
    }
    done = false;
    (void)io.CompareSwap64BE(ownerAddress, ownerValue, DICE::kOwnerNoOwner,
                             [&](ASFW::Async::AsyncStatus status, uint64_t) {
                                 if (status != ASFW::Async::AsyncStatus::kSuccess) {
                                     std::fprintf(stderr, "  OWNER release failed (%s)\n",
                                                  ASFW::Async::ToString(status));
                                 }
                                 done = true;
                             });
    RunLoopUntil(done, 10.0);
    claimed = false;
    bus.UnregisterInboundAddressSpace(space.handle);
    DICE::NotificationMailbox::ClearObserver(&notifyState);

    // Scheduling report (dclprobe format, abbreviated).
    const auto lateness = rt.Lateness().Summarize();
    std::printf("  RT: ticks=%llu overruns=%llu wake lateness p50=%lld p99=%lld max=%lld ns\n",
                static_cast<unsigned long long>(rt.Ticks()),
                static_cast<unsigned long long>(rt.Overruns()),
                static_cast<long long>(lateness.p50), static_cast<long long>(lateness.p99),
                static_cast<long long>(lateness.max));
    std::printf("  totals: refills=%u callbacks=%u forceStops=%u mismatches=%u\n",
                filler.refills, ring.CallbackCount(), ring.ForceStopCount(),
                filler.sizeMismatches);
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
            // is silence the device actually received. Not a warning.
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

    std::printf("legacyaudio -- AMDTP audio streamer (M2.5/M2.6)\n");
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
