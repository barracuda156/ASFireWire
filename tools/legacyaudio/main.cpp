// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 ASFireWire Project
//
// main.cpp -- tools/legacyaudio: the M2.5/M2.6/M2.7/M2.8-B1 CLI. Streams
// audio -- a host-generated test tone, or a WAV/AIFF playlist -- to a DICE
// audio device's RX stream 0 over a NuDCL isochronous ring at S400, per the
// frozen designs in ASFWDriver/Async/Legacy/BUILD_PLAN.md ("M2.5 plan",
// "M2.6 plan", "M2.7 plan", "M2.8 plan" -- read those first; every decision
// is recorded there). Since M2.8-C the session machinery lives in
// audio_session.{hpp,cpp} (shared by reference with tools/legacyhal/daemon);
// this file is the thin CLI over it: argument parsing, playlist pre-flight,
// bus open + scan + audio-candidate selection, one session, exit code.

#include "audio_session.hpp"
#include "flip_burn_plan.hpp"
#include "file_producer.hpp"

#include "../../ASFWDriver/Async/Legacy/FireWireLibBusImpl.hpp"
#include "../../ASFWDriver/ConfigROM/ROMScanner.hpp"
#include "../../ASFWDriver/Discovery/DeviceManager.hpp"
#include "../../ASFWDriver/Discovery/DeviceRegistry.hpp"
#include "../../ASFWDriver/Discovery/SpeedPolicy.hpp"

#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

using ASFW::Async::Legacy::FireWireLibBusImpl;
namespace Discovery = ASFW::Discovery;
namespace session = legacyaudio::session;

namespace {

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
    std::vector<std::string> files; ///< empty = the M2.5 test tone
    bool loop = false;
    bool flipBurn = false;
    session::SessionOptions session;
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
        "  --no-enable    (debug) run the ring and the filler but never arm or\n"
        "                 enable the device\n"
        "  --flip-burn    (debug, implies --no-enable) ring burn-down: invert every\n"
        "                 slot's packet shape on every lap, i.e. re-point every DCL\n"
        "                 branch once per lap; pass = zero lateFlips / resyncs /\n"
        "                 commit errors and no force stop\n"
        "  --help\n",
        argv0);
}

bool ParseArgs(int argc, char** argv, Options& opts, bool& wantHelp) {
    session::SessionOptions& so = opts.session;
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
            so.runSeconds = static_cast<unsigned>(value);
            so.secondsGiven = true;
        } else if (arg == "--fifo-ms" && numeric(value)) {
            so.fifoMs = static_cast<unsigned>(value);
        } else if (arg == "--file" && (i + 1) < argc) {
            opts.files.push_back(argv[++i]);
        } else if (arg == "--loop") {
            opts.loop = true;
        } else if (arg == "--rate" && numeric(value)) {
            so.rateHz = static_cast<uint32_t>(value);
        } else if (arg == "--tone" && numeric(value)) {
            so.toneHz = static_cast<uint32_t>(value);
        } else if (arg == "--amp" && (i + 1) < argc) {
            char* end = nullptr;
            so.toneAmplitude = std::strtod(argv[++i], &end);
            if (end == argv[i] || *end != '\0') {
                return false;
            }
        } else if (arg == "--source-arx1") {
            so.sourceArx1 = true; // compatibility: now the default
        } else if (arg == "--keep-source") {
            so.sourceArx1 = false;
        } else if (arg == "--no-recover") {
            so.noRecover = true;
        } else if (arg == "--ir-observe") {
            so.irObserve = true;
        } else if (arg == "--no-enable") {
            so.noEnable = true;
        } else if (arg == "--flip-burn") {
            opts.flipBurn = true;
            so.noEnable = true;
        } else if (!arg.empty() && arg[0] != '-') {
            opts.files.push_back(arg); // bare path: `legacyaudio side-a.wav`
        } else {
            std::fprintf(stderr, "unrecognised argument: %s\n", arg.c_str());
            return false;
        }
    }
    return true;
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
    switch (opts.session.rateHz) {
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
    session::FilePlayback playback;
    const bool fileMode = !opts.files.empty();
    if (fileMode) {
        std::string error;
        if (!playback.producer.Prepare(opts.files, opts.session.rateHz, opts.loop, error)) {
            std::fprintf(stderr, "playlist: %s\n", error.c_str());
            return 2;
        }
        const std::vector<legacyaudio::PlaylistEntry>& entries = playback.producer.Entries();
        std::printf("playlist: %u file(s), %.1f s at %u Hz%s\n",
                    static_cast<unsigned>(entries.size()),
                    static_cast<double>(playback.producer.TotalFrames()) / opts.session.rateHz,
                    opts.session.rateHz, opts.loop ? " (looping)" : "");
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
        session::PumpRunLoop(opts.settleSeconds);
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
    if (!session::RunLoopUntil(scanDone, 30.0)) {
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
        session::SessionIdentity identity;
        identity.guid = record.guid;
        identity.label =
            "node " + std::to_string(rom.nodeId) + " (" + std::string(device->GetModelName()) + ")";
        identity.vendor = std::string(device->GetVendorName());
        identity.model = std::string(device->GetModelName());
        std::printf("\n== %s: GUID=0x%016llx -- streaming ==\n", identity.label.c_str(),
                    static_cast<unsigned long long>(record.guid));
        ranSession = true;
        session::SessionHooks hooks;
        hooks.interrupted = &gInterrupted;
        legacyaudio::FlipBurnPlan burn;
        if (opts.flipBurn) {
            hooks.txPlan = &burn;
            hooks.monitorPeriodSeconds = 0.005;
        }
        const session::SessionResult sr = session::RunAudioSession(
            bus, registry, identity, opts.session, fileMode ? &playback : nullptr, hooks);
        if (opts.flipBurn) {
            const legacyaudio::FlipBurnPlan::Stats& bs = burn.GetStats();
            std::printf("  flip burn: flips=%u commitErrors=%u late=%u%s%s\n", bs.flips,
                        bs.commitErrors, bs.late, bs.lastError.empty() ? "" : " last error: ",
                        bs.lastError.c_str());
        }
        if (sr.ok) {
            std::printf("== %s: session completed cleanly ==\n", identity.label.c_str());
        } else {
            std::printf("== %s: session FAILED: %s ==\n", identity.label.c_str(),
                        sr.failure.c_str());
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
