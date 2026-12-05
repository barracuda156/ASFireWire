// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 ASFireWire Project
//
// main.cpp -- asfwaudiod, the legacy-macOS streaming daemon (BUILD_PLAN.md
// "M2.8 plan"; composition per decisions 1, 2, 5-8, 12-14). One persistent
// process (launchd) owns the FireWire session, the DICE session, both isoch
// rings and the clock discipline; the per-OS CoreAudio HAL shims
// (tools/legacyhal/shim-asp, shim-ahp) talk to it over one shared-memory
// segment plus a Mach control service and never touch the device.
//
// Composition:
//   * discovery + session: tools/legacyaudio/audio_session (by reference) --
//     the proven M2.5-M2.8-B1 session with the daemon's hooks installed:
//     device-master clocking (CLOCK_SELECT source left alone, decision 2),
//     duplex always on, the HAL output ring as the session source (bound at
//     GLOBAL_ENABLE), the IR engine as the device-TX sink, the replay shaper
//     as the TX cadence (decision 3), a 10 ms monitor cadence and a 640-slot
//     ring for both wire families (shaper lead = 40 ms);
//   * clock: DLL-a from GetCycleTime + mach_absolute_time pairs every 200 ms,
//     DLL-b from the TX clock samples the shaper records per data packet,
//     anchors published into the control page every monitor iteration;
//   * control: ControlServer on the same run loop; SET_RATE parks until the
//     session has reconfigured.
//
// The daemon streams whenever a device is present (silence when no client
// holds IO) so the clock is always observed and StartIO is instant; the
// session's recovery loop waits for the device across unplugs. SIGTERM /
// SIGINT end the session cleanly (OWNER released, device disabled).

#include "clock_dll.hpp"
#include "control_server.hpp"
#include "ir_engine.hpp"
#include "replay_planner.hpp"
#include "shm_plane.hpp"
#include "shm_source.hpp"
#include "tx_shaper.hpp"

#include "../../legacyaudio/audio_session.hpp"
#include "../../legacyaudio/sample_source.hpp"
#include "../shared/asfw_hal_proto.h"
#include "../shared/asfw_hal_shm.h"

#include "../../../ASFWDriver/Async/Legacy/FireWireLibBusImpl.hpp"
#include "../../../ASFWDriver/Audio/Protocols/DICE/Core/DICETypes.hpp"
#include "../../../ASFWDriver/ConfigROM/ROMScanner.hpp"
#include "../../../ASFWDriver/Discovery/DeviceManager.hpp"
#include "../../../ASFWDriver/Discovery/DeviceRegistry.hpp"
#include "../../../ASFWDriver/Discovery/SpeedPolicy.hpp"
#include "../../dclprobe/rt_thread.hpp"

#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/firewire/IOFireWireLib.h>
#include <mach/mach_time.h>

#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

using ASFW::Async::Legacy::FireWireLibBusImpl;
namespace Discovery = ASFW::Discovery;
namespace DICE = ASFW::Audio::DICE;
namespace session = legacyaudio::session;

namespace {

volatile std::sig_atomic_t gTerminate = 0;

extern "C" void OnTerminate(int /*signal*/) {
    if (gTerminate != 0) {
        (void)std::signal(SIGINT, SIG_DFL);
        (void)std::raise(SIGINT);
        return;
    }
    gTerminate = 1;
}

struct Options {
    std::string service = ASFW_HAL_SERVICE_NAME;
    unsigned settleSeconds = 2;
    uint32_t rateHz = 48000;
    uint32_t ringFrames = 32768;
    uint32_t ringSlots = 640;
    uint32_t outSafety = 512;
    uint32_t inSafety = 512;
    uint32_t inLead = 256;
    bool noControl = false;
    bool once = false;
    bool tone = false; ///< debug: stream an internal tone instead of the HAL ring
    uint32_t toneHz = 440;
    double toneAmplitude = 0.1;
    bool sourceArx1 = false; ///< debug: the tool-tier clock policy
    uint32_t maxChannels = 16;
};

void PrintUsage(const char* argv0) {
    std::printf(
        "usage: %s [options]\n"
        "\n"
        "asfwaudiod -- the legacy-macOS FireWire audio streaming daemon (M2.8).\n"
        "Owns the DICE device session, both isoch rings and the clock; CoreAudio\n"
        "HAL shims attach over the Mach service + shared memory. Intended to run\n"
        "from launchd (see org.asfw.legacyhal.daemon.plist); a manual run\n"
        "registers the service in the caller's bootstrap namespace instead.\n"
        "\n"
        "  --service NAME   bootstrap service name (default %s)\n"
        "  --rate R         initial nominal rate until a client sets one (default 48000)\n"
        "  --ring-frames N  shm ring size in frames, power of two (default 32768)\n"
        "  --ring-slots N   TX ring length in cycles (default 640; must close the cadence)\n"
        "  --out-safety N   published output safety offset, frames (default 512)\n"
        "  --in-safety N    published input safety offset, frames (default 512)\n"
        "  --in-lead N      input label lead over the pull clock, frames (default 256)\n"
        "  --settle N       seconds to wait after Open() before scanning (default 2)\n"
        "  --once           exit when the device session ends instead of waiting again\n"
        "  --no-control     no Mach service (stream silence / tone only; debugging)\n"
        "  --tone [HZ]      debug: stream an internal tone instead of the HAL ring\n"
        "  --amp A          tone amplitude 0..1 (default 0.1)\n"
        "  --source-arx1    debug: tool-tier clocking (device slaves to our stream)\n"
        "  --help\n",
        argv0, ASFW_HAL_SERVICE_NAME);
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
        } else if (arg == "--service" && (i + 1) < argc) {
            opts.service = argv[++i];
        } else if (arg == "--settle" && numeric(value)) {
            opts.settleSeconds = static_cast<unsigned>(value);
        } else if (arg == "--rate" && numeric(value)) {
            opts.rateHz = static_cast<uint32_t>(value);
        } else if (arg == "--ring-frames" && numeric(value)) {
            opts.ringFrames = static_cast<uint32_t>(value);
        } else if (arg == "--ring-slots" && numeric(value)) {
            opts.ringSlots = static_cast<uint32_t>(value);
        } else if (arg == "--out-safety" && numeric(value)) {
            opts.outSafety = static_cast<uint32_t>(value);
        } else if (arg == "--in-safety" && numeric(value)) {
            opts.inSafety = static_cast<uint32_t>(value);
        } else if (arg == "--in-lead" && numeric(value)) {
            opts.inLead = static_cast<uint32_t>(value);
        } else if (arg == "--once") {
            opts.once = true;
        } else if (arg == "--no-control") {
            opts.noControl = true;
        } else if (arg == "--tone") {
            opts.tone = true;
            if (i + 1 < argc && argv[i + 1][0] != '-') {
                char* end = nullptr;
                const unsigned long hz = std::strtoul(argv[i + 1], &end, 10);
                if (end != argv[i + 1] && *end == '\0') {
                    opts.toneHz = static_cast<uint32_t>(hz);
                    ++i;
                }
            }
        } else if (arg == "--amp" && (i + 1) < argc) {
            char* end = nullptr;
            opts.toneAmplitude = std::strtod(argv[++i], &end);
            if (end == argv[i] || *end != '\0') {
                return false;
            }
        } else if (arg == "--source-arx1") {
            opts.sourceArx1 = true;
        } else {
            std::fprintf(stderr, "unrecognised argument: %s\n", arg.c_str());
            return false;
        }
    }
    return true;
}

uint32_t RateCapsBits(uint32_t diceCaps) {
    uint32_t bits = 0;
    const uint32_t rates[] = {32000, 44100, 48000, 88200, 96000, 176400, 192000};
    for (uint32_t i = 0; i < 7; ++i) {
        if (rates[i] != 32000 && DICE::DiceClockCapsSupportRate(diceCaps, rates[i])) {
            bits |= (1u << i);
        }
    }
    return bits;
}

void CopyName(volatile uint32_t* words, const char* text) {
    char buf[ASFW_HAL_NAME_WORDS * 4];
    std::memset(buf, 0, sizeof(buf));
    std::strncpy(buf, text, sizeof(buf) - 1);
    for (uint32_t i = 0; i < ASFW_HAL_NAME_WORDS; ++i) {
        uint32_t w = 0;
        std::memcpy(&w, buf + 4 * i, 4);
        words[i] = w;
    }
}

/// Everything the hooks share; one instance per daemon.
struct Daemon {
    Options opts;
    dclprobe::MachTimebase timebase;
    uint64_t machBase{0};
    asfwhal::ShmPlane plane;
    asfwhal::ControlServer control;
    asfwhal::ShmOutputSource source;
    asfwhal::ShmInputWriter input;
    asfwhal::ReplayPlanner planner;
    asfwhal::TxShaper shaper;
    asfwhal::IrEngine irEngine;
    asfwhal::DeviceClock clock;
    asfwhal::TickUnwrapper hostUnwrap;
    asfwhal::TickUnwrapper frameUnwrap;
    legacyaudio::ToneSource tone;
    bool haveDevice{false};
    uint32_t epoch{0};
    uint32_t recoveries{0};
    uint32_t reconfigures{0};
    double lastHostSample{-1.0};
    double lastReport{-1e9};
    uint32_t lastCycleTimerTicks{0}; ///< latest CYCLE_TIMER reading, ticks mod 128 s
    bool haveCycleTimer{false};
    double leadTicks{0.0};
    uint32_t nominalRate{48000};
    int64_t lastFrame{0};
    bool anchorPrimed{false};

    double HostSeconds(uint64_t abs) const {
        return static_cast<double>(timebase.AbsDeltaToNanos(
                   static_cast<int64_t>(abs) - static_cast<int64_t>(machBase))) /
               1e9;
    }
    uint64_t HostAbs(double seconds) const {
        if (seconds <= 0.0) {
            return machBase;
        }
        return machBase + timebase.NanosToAbs(static_cast<uint64_t>(seconds * 1e9 + 0.5));
    }
    double HostAbsPerSecond() const {
        return static_cast<double>(timebase.NanosToAbs(1000000000ull));
    }

    void PublishAnchor(uint64_t now, bool nominal);
    void OnDeviceInfo(const session::SessionDeviceInfo& info);
    void OnState(session::SessionState state);
    void OnMonitor(const session::MonitorInfo& info);
};

void Daemon::PublishAnchor(uint64_t now, bool nominal) {
    volatile asfw_hal_control* ctl = plane.Control();
    asfw_hal_anchor_view v;
    std::memset(&v, 0, sizeof(v));
    v.epoch = epoch;
    v.rate_hz = nominalRate;
    v.published = now;
    if (!nominal && clock.Converged()) {
        const asfwhal::DeviceClock::Anchor a = clock.Derive(leadTicks);
        v.valid = 1;
        v.sample = a.sample;
        v.host = HostAbs(a.hostSeconds);
        v.htpf = a.hostSecondsPerFrame * HostAbsPerSecond();
        v.ppm_x1000 = static_cast<int32_t>(a.ppm * 1000.0);
    } else {
        v.valid = 0;
        v.sample = lastFrame;
        v.host = now;
        v.htpf = HostAbsPerSecond() / static_cast<double>(nominalRate);
        v.ppm_x1000 = 0;
    }
    asfw_hal_anchor_write(&ctl->anchor, &v);
}

void Daemon::OnDeviceInfo(const session::SessionDeviceInfo& info) {
    volatile asfw_hal_control* ctl = plane.Control();
    nominalRate = info.rateHz;
    const uint32_t outCh = info.pcmChannels <= opts.maxChannels ? info.pcmChannels : 0;
    const uint32_t inCh = info.txAudio <= opts.maxChannels ? info.txAudio : 0;

    source.Configure(plane.OutputRing(), plane.RingFrames(), outCh, ctl);
    input.Configure(inCh != 0 ? plane.InputRing() : nullptr, plane.RingFrames(), inCh);

    asfwhal::ReplayPlanner::Config pc;
    pc.ringSlots = info.ringSlots;
    pc.dataBytes = info.dataPacketBytes;
    pc.emptyBytes = info.emptyPacketBytes;
    pc.wireRateHz = info.wireRateHz;
    pc.sytInterval = info.sytInterval;
    std::string error;
    if (!planner.Configure(pc, error)) {
        std::fprintf(stderr, "planner: %s\n", error.c_str());
    }
    shaper.Configure(&planner, &source, info.transferDelayTicks, info.framesPerPacket);

    asfwhal::IrEngine::Config ec;
    ec.planner = &planner;
    ec.transferDelayTicks = info.transferDelayTicks;
    ec.dualWire = info.dualWire;
    ec.txAudio = info.txAudio;
    ec.txMidi = info.txMidi;
    ec.input = inCh != 0 ? &input : nullptr;
    ec.pullClock = &source;
    ec.inLead = opts.inLead;
    irEngine.Configure(ec);

    clock.Configure(info.rateHz, info.framesPerPacket);
    hostUnwrap.Reset();
    frameUnwrap.Reset();
    lastHostSample = -1.0;
    haveCycleTimer = false;
    leadTicks = static_cast<double>(info.ringSlots) * asfwhal::kTicksPerCycle +
                static_cast<double>(info.transferDelayTicks);

    // Latencies in frames: output = ring lap + transfer delay (the pull
    // clock runs that far ahead of presentation); input = the label lead +
    // one filler tick of consumption lag.
    const double ticksPerFrame = asfwhal::kTicksPerSecond / static_cast<double>(info.rateHz);
    const uint32_t outLatency = static_cast<uint32_t>(leadTicks / ticksPerFrame + 0.5);
    const uint32_t inLatency = opts.inLead + static_cast<uint32_t>(info.rateHz / 1000u);

    ctl->nominal_rate = info.rateHz;
    ctl->rate_caps = RateCapsBits(info.clockCaps);
    ctl->out_channels = outCh;
    ctl->in_channels = inCh;
    ctl->zero_ts_period = 8192;
    ctl->out_safety = opts.outSafety;
    ctl->in_safety = opts.inSafety;
    ctl->out_latency = outLatency;
    ctl->in_latency = inLatency;
    ctl->flags = inCh != 0 ? ASFW_HAL_FLAG_CAPTURE : 0;
    CopyName(ctl->nickname, info.nickname);
    haveDevice = true;
    control.SetState(ctl->state, nominalRate, true);
    std::printf("daemon: device info published: %u Hz, %u out / %u in, caps=0x%02x, "
                "out latency %u, in latency %u, lead %.0f ticks\n",
                info.rateHz, outCh, inCh, ctl->rate_caps, outLatency, inLatency, leadTicks);
}

void Daemon::OnState(session::SessionState state) {
    volatile asfw_hal_control* ctl = plane.Control();
    uint32_t value = ASFW_HAL_STATE_STOPPED;
    switch (state) {
    case session::SessionState::kBringingUp:
        value = ASFW_HAL_STATE_BRINGING_UP;
        break;
    case session::SessionState::kStreaming:
        value = ASFW_HAL_STATE_STREAMING;
        // A new time line: the HAL must resynchronize (decision 6).
        ++epoch;
        clock.ResetAll();
        hostUnwrap.Reset();
        frameUnwrap.Reset();
        lastHostSample = -1.0;
        haveCycleTimer = false;
        anchorPrimed = false;
        PublishAnchor(mach_absolute_time(), true);
        break;
    case session::SessionState::kRecovering:
        value = ASFW_HAL_STATE_RECOVERING;
        ++recoveries;
        ctl->counters.recoveries = recoveries;
        break;
    case session::SessionState::kReconfiguring:
        value = ASFW_HAL_STATE_RECONFIGURING;
        ++reconfigures;
        ctl->counters.reconfigures = reconfigures;
        break;
    case session::SessionState::kStopped:
        value = ASFW_HAL_STATE_STOPPED;
        haveDevice = false;
        break;
    }
    ctl->state = value;
    control.SetState(value, nominalRate, haveDevice);
}

void Daemon::OnMonitor(const session::MonitorInfo& info) {
    volatile asfw_hal_control* ctl = plane.Control();
    const uint64_t now = mach_absolute_time();
    const double nowSeconds = HostSeconds(now);

    // -- DLL-a: CTR <-> host, every 200 ms, bracketed read (AVS precedent) --
    if (info.deviceInterface != nullptr &&
        (lastHostSample < 0.0 || nowSeconds - lastHostSample >= 0.2)) {
        auto dev = static_cast<IOFireWireLibDeviceRef>(info.deviceInterface);
        UInt32 cycleTime = 0;
        const uint64_t t0 = mach_absolute_time();
        const IOReturn ret = (*dev)->GetCycleTime(dev, &cycleTime);
        const uint64_t t1 = mach_absolute_time();
        if (ret == kIOReturnSuccess) {
            const int64_t bracketNs = timebase.AbsDeltaToNanos(static_cast<int64_t>(t1 - t0));
            if (bracketNs >= 0 && bracketNs < 200000) { // > 200 us: a preempted read, skip
                const uint64_t mid = t0 + (t1 - t0) / 2;
                lastCycleTimerTicks = asfwhal::CycleTimerToTicks(cycleTime);
                haveCycleTimer = true;
                const uint64_t ticks = hostUnwrap.Unwrap(lastCycleTimerTicks);
                clock.SampleHost(HostSeconds(mid), ticks);
                lastHostSample = nowSeconds;
            }
        }
    }

    // -- DLL-b: the TX clock samples the shaper recorded per data packet --
    asfwhal::TxClockSample s;
    while (shaper.ClockSamples().Pop(s)) {
        lastFrame = s.frame;
        if (!haveCycleTimer) {
            continue; // no reference yet to place the 8 s stamp wrap
        }
        const uint64_t ticks = frameUnwrap.Unwrap(
            asfwhal::ExtendStampTicks(s.presentTicksMod8, lastCycleTimerTicks));
        clock.SampleFrames(s.frame, ticks);
    }

    // -- anchor + control page --
    PublishAnchor(now, !info.deviceEnabled);
    ctl->heartbeat = ctl->heartbeat + 1;
    uint32_t lo = 0;
    uint32_t hi = 0;
    asfw_hal_split_u64(static_cast<uint64_t>(lastFrame), &lo, &hi);
    ctl->pull_lo = lo;
    ctl->pull_hi = hi;
    ctl->counters.tx_refills = info.fillerRefills;
    ctl->counters.underrun_frames = source.UnderrunFrames();
    const asfwhal::ReplayStats& rs = planner.Stats();
    ctl->counters.replay_flips = rs.flips;
    ctl->counters.replay_late = rs.late;
    ctl->counters.replay_fallback = rs.fallback + rs.stalePlans;
    ctl->counters.ir_packets = irEngine.Stats().packets_;
    ctl->counters.ir_bad = irEngine.Stats().badPackets_;
    ctl->counters.dll_resets = clock.Resets();

    // Coarse liveness line; every counter but flips/cache is an anomaly.
    if (info.deviceEnabled && nowSeconds - lastReport >= 5.0) {
        lastReport = nowSeconds;
        const bool converged = clock.Converged();
        std::printf("daemon: replay[%s flips=%u late=%u fallback=%u stale=%u cache=%u/%u "
                    "drops=%u] clock[%s ppm=%.1f resets=%u] under=%llu\n",
                    rs.replaying ? "on" : "priming", rs.flips, rs.late, rs.fallback,
                    rs.stalePlans, planner.CacheCount(), rs.cacheHighWater, rs.cacheDrops,
                    converged ? "locked" : "converging",
                    converged ? clock.Derive(leadTicks).ppm : 0.0, clock.Resets(),
                    static_cast<unsigned long long>(source.UnderrunFrames()));
    }
}

} // namespace

int main(int argc, char** argv) {
    (void)std::setvbuf(stdout, nullptr, _IOLBF, 0);
    Daemon d;
    bool wantHelp = false;
    if (!ParseArgs(argc, argv, d.opts, wantHelp)) {
        PrintUsage(argv[0]);
        return 2;
    }
    if (wantHelp) {
        PrintUsage(argv[0]);
        return 0;
    }
    const Options& opts = d.opts;
    switch (opts.rateHz) {
    case 44100:
    case 48000:
    case 88200:
    case 96000:
    case 176400:
    case 192000:
        break;
    default:
        std::fprintf(stderr, "--rate must be one of 44100/48000/88200/96000/176400/192000\n");
        return 2;
    }
    if (opts.ringFrames == 0 || (opts.ringFrames & (opts.ringFrames - 1u)) != 0 ||
        opts.ringFrames < 4096) {
        std::fprintf(stderr, "--ring-frames must be a power of two >= 4096\n");
        return 2;
    }

    std::printf("asfwaudiod -- legacy-macOS FireWire audio daemon (M2.8-C)\n");
    (void)std::signal(SIGINT, &OnTerminate);
    (void)std::signal(SIGTERM, &OnTerminate);
    (void)std::signal(SIGHUP, SIG_IGN);
    d.machBase = mach_absolute_time();
    d.nominalRate = opts.rateHz;

    std::string error;
    if (!d.plane.Create(opts.ringFrames, opts.maxChannels, opts.maxChannels, error)) {
        std::fprintf(stderr, "shm plane: %s\n", error.c_str());
        return 1;
    }
    {
        // Defaults a shim sees before any device: stereo, the six rates
        // (INT202 caps); overwritten at the first bring-up.
        volatile asfw_hal_control* ctl = d.plane.Control();
        ctl->nominal_rate = opts.rateHz;
        ctl->rate_caps = ASFW_HAL_RATE_44100 | ASFW_HAL_RATE_48000 | ASFW_HAL_RATE_88200 |
                         ASFW_HAL_RATE_96000 | ASFW_HAL_RATE_176400 | ASFW_HAL_RATE_192000;
        ctl->out_channels = 2;
        ctl->in_channels = 2;
        ctl->zero_ts_period = 8192;
        ctl->out_safety = opts.outSafety;
        ctl->in_safety = opts.inSafety;
        ctl->out_latency = 4096;
        ctl->in_latency = opts.inLead + 48;
        CopyName(ctl->nickname, "FireWire audio (no device)");
        CopyName(ctl->vendor, "ASFW");
        CopyName(ctl->model, "legacyhal");
        d.PublishAnchor(mach_absolute_time(), true);
    }
    std::printf("shm plane: %u bytes, rings %u frames x %u channels\n", d.plane.Bytes(),
                opts.ringFrames, opts.maxChannels);

    if (!opts.noControl) {
        if (!d.control.Start(opts.service, d.plane, error)) {
            std::fprintf(stderr, "control: %s\n", error.c_str());
            return 1;
        }
    }

    FireWireLibBusImpl bus;
    if (!bus.Open(error)) {
        std::fprintf(stderr, "Open() failed: %s\n", error.c_str());
        return 1;
    }
    std::printf("Open() ok. localNodeID=%u generation=%u\n",
                static_cast<unsigned>(bus.GetLocalNodeID().value),
                static_cast<unsigned>(bus.GetGeneration().value));
    if (opts.settleSeconds != 0) {
        session::PumpRunLoop(opts.settleSeconds);
    }

    Discovery::DeviceRegistry registry;
    Discovery::DeviceManager deviceManager;
    int exitCode = 0;

    while (gTerminate == 0) {
        // -- find a DICE audio candidate (rescans on arrival) --
        const std::vector<uint8_t> nodes = bus.DiscoveredRemoteNodes();
        session::SessionIdentity identity;
        bool found = false;
        if (!nodes.empty()) {
            Discovery::SpeedPolicy speedPolicy;
            const Discovery::ROMScannerParams params;
            Discovery::ROMScanner scanner(bus, speedPolicy, params);
            Discovery::ROMScanRequest request;
            request.gen = bus.GetGeneration();
            request.localNodeId = bus.GetLocalNodeID().value;
            request.targetNodes = nodes;
            bool scanDone = false;
            std::vector<Discovery::ConfigROM> roms;
            if (scanner.Start(request, [&](Discovery::Generation,
                                           std::vector<Discovery::ConfigROM> r, bool) {
                    roms = std::move(r);
                    scanDone = true;
                })) {
                if (!session::RunLoopUntil(scanDone, 30.0)) {
                    scanner.Abort(request.gen);
                }
            }
            for (const auto& rom : roms) {
                const Discovery::LinkPolicy link =
                    speedPolicy.ForNode(static_cast<uint8_t>(rom.nodeId));
                const Discovery::DeviceRecord record = registry.UpsertFromROM(rom, link);
                const auto device = deviceManager.UpsertDevice(record, rom);
                if (!device || !device->IsAudioCandidate()) {
                    continue;
                }
                identity.guid = record.guid;
                identity.label = "node " + std::to_string(rom.nodeId) + " (" +
                                 std::string(device->GetModelName()) + ")";
                identity.vendor = std::string(device->GetVendorName());
                identity.model = std::string(device->GetModelName());
                found = true;
                break;
            }
        }
        if (!found) {
            volatile asfw_hal_control* ctl = d.plane.Control();
            ctl->state = ASFW_HAL_STATE_NO_DEVICE;
            d.control.SetState(ASFW_HAL_STATE_NO_DEVICE, d.nominalRate, false);
            d.PublishAnchor(mach_absolute_time(), true);
            ctl->heartbeat = ctl->heartbeat + 1;
            if (opts.once) {
                std::printf("no DICE audio candidate found -- exiting (--once)\n");
                break;
            }
            session::PumpRunLoop(1.0);
            continue;
        }

        {
            volatile asfw_hal_control* ctl = d.plane.Control();
            uint32_t lo = 0;
            uint32_t hi = 0;
            asfw_hal_split_u64(static_cast<uint64_t>(identity.guid), &lo, &hi);
            ctl->guid_lo = lo;
            ctl->guid_hi = hi;
            CopyName(ctl->vendor, identity.vendor.c_str());
            CopyName(ctl->model, identity.model.c_str());
        }
        std::printf("\n== %s: GUID=0x%016llx -- daemon session ==\n", identity.label.c_str(),
                    static_cast<unsigned long long>(identity.guid));

        session::SessionOptions so;
        so.runSeconds = 0; // unbounded
        so.secondsGiven = true;
        so.rateHz = d.nominalRate;
        so.sourceArx1 = opts.sourceArx1; // decision 2: device master by default
        so.noRecover = false;
        so.irObserve = true;
        so.toneHz = opts.toneHz;
        so.toneAmplitude = opts.toneAmplitude;

        session::SessionHooks hooks;
        hooks.interrupted = &gTerminate;
        if (!opts.noControl) {
            hooks.pollCommand = [&]() { return d.control.PendingCommand(); };
        }
        hooks.monitorPeriodSeconds = 0.01;
        hooks.ringSlotsOverride = opts.ringSlots;
        hooks.source = opts.tone ? nullptr : &d.source;
        hooks.irSink = &d.irEngine;
        hooks.txPlan = &d.shaper;
        hooks.onMonitor = [&](const session::MonitorInfo& info) { d.OnMonitor(info); };
        hooks.onState = [&](session::SessionState st) { d.OnState(st); };
        hooks.onDeviceInfo = [&](const session::SessionDeviceInfo& info) { d.OnDeviceInfo(info); };
        hooks.onRateChangeDone = [&](uint32_t rateHz, bool ok, const std::string& failure) {
            d.nominalRate = rateHz;
            d.plane.Control()->nominal_rate = rateHz;
            d.control.CompleteRateChange(rateHz, ok, failure);
        };
        d.control.onIoActiveChanged = [&](bool active) {
            std::printf("daemon: IO %s\n", active ? "active" : "idle");
        };

        const session::SessionResult sr =
            session::RunAudioSession(bus, registry, identity, so, nullptr, hooks);
        if (sr.ok) {
            std::printf("== %s: session ended cleanly ==\n", identity.label.c_str());
        } else {
            std::printf("== %s: session FAILED: %s ==\n", identity.label.c_str(),
                        sr.failure.c_str());
            exitCode = 1;
        }
        if (d.control.PendingCommand().kind == session::SessionCommand::Kind::kSetRate) {
            // A rate change that arrived during teardown: answer it.
            d.control.CompleteRateChange(d.nominalRate, false, "session ended");
        }
        if (opts.once || gTerminate != 0) {
            break;
        }
        // Device gone for good or a fatal failure: wait before scanning again.
        session::PumpRunLoop(5.0);
    }

    d.plane.Control()->state = ASFW_HAL_STATE_STOPPED;
    d.control.Stop();
    bus.Close();
    std::printf("asfwaudiod: exit %d\n", exitCode);
    return exitCode;
}
