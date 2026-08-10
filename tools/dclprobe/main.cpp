// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 ASFireWire Project
//
// main.cpp — dclprobe driver and report.
//
// See README.md for what each number means and how to read the verdict.

#include "dcl_probe.hpp"
#include "rt_thread.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include <CoreFoundation/CoreFoundation.h>
#include <unistd.h>

using namespace dclprobe;

namespace {

struct Options {
    IsochConfig isoch;
    uint32_t seconds;
    uint32_t periodUs;   ///< RT service period; 0 = derive from groupPackets.
    uint32_t notifyIters;
    uint32_t settleSeconds;
    bool schedOnly;

    Options()
        : seconds(10), periodUs(0), notifyIters(0), settleSeconds(2),
          schedOnly(false) {}
};

/// Shared between main and the RT thread. Everything the tick touches is
/// pre-sized: the tick allocates nothing and takes no locks.
struct ProbeState {
    DclProbe* probe;
    bool rtRefills; ///< false in AVS-shape mode: the segment callback owns
                    ///< refill there, and the tick must not race it.
    std::vector<uint32_t> lastStamp;
    std::vector<unsigned char> seen;

    SampleSeries newPerTick;
    SampleSeries ohciCycleDelta;
    SampleSeries fullCycleDelta;

    uint64_t totalNewPackets;
    uint32_t maxNewPerTick;
    uint64_t idleTicks;
    uint32_t sequence;
    uint32_t previousIndex;
    bool havePrevious;

    ProbeState()
        : probe(0),
          rtRefills(true),
          // newPerTick is sampled per tick (~1.3 kHz); the lap deltas are
          // sampled per packet (8 kHz), so they need proportionally more room.
          newPerTick(200000),
          ohciCycleDelta(400000),
          fullCycleDelta(400000),
          totalNewPackets(0),
          maxNewPerTick(0),
          idleTicks(0),
          sequence(0),
          previousIndex(0),
          havePrevious(false) {}
};

/// RT tick: poll the shared timestamp words, refill any slot the hardware has
/// passed, and record what we saw. Deliberately never calls Notify() -- proving
/// the steady-state hot path is buffer writes only is the point of the probe.
bool ProbeTick(void* context, uint64_t /*nowAbs*/, uint64_t /*deadlineAbs*/) {
    ProbeState* st = static_cast<ProbeState*>(context);
    DclProbe* probe = st->probe;
    const uint32_t ring = probe->RingPackets();

    uint32_t newThisTick = 0;
    for (uint32_t i = 0; i < ring; ++i) {
        const uint32_t stamp = probe->TimestampAt(i);
        if (stamp == st->lastStamp[i]) {
            continue;
        }

        if (st->seen[i] != 0 || st->lastStamp[i] != 0) {
            const TimestampDecodings now = DecodeTimestamp(stamp);
            const TimestampDecodings prev = DecodeTimestamp(st->lastStamp[i]);
            // Same slot one ring-lap apart: the delta should be exactly `ring`
            // cycles under whichever decoding is correct.
            st->ohciCycleDelta.Record(
                static_cast<int64_t>((now.ohciCycleCount - prev.ohciCycleCount) & 0x1FFF));
            st->fullCycleDelta.Record(
                static_cast<int64_t>((now.fullCycle - prev.fullCycle) & 0x1FFF));
        }

        st->lastStamp[i] = stamp;
        st->seen[i] = 1;
        ++newThisTick;

        // Refill the slot the hardware has just finished with.
        if (st->rtRefills) {
            probe->FillSlotPayload(i, st->sequence++);
        }
    }

    st->totalNewPackets += newThisTick;
    if (newThisTick > st->maxNewPerTick) {
        st->maxNewPerTick = newThisTick;
    }
    if (newThisTick == 0) {
        ++st->idleTicks;
    }
    st->newPerTick.Record(static_cast<int64_t>(newThisTick));
    return true;
}

void PrintUsage(const char* argv0) {
    std::printf(
        "usage: %s [options]\n"
        "\n"
        "  --seconds N        run length (default 10)\n"
        "  --rate HZ          sample rate (default 48000)\n"
        "  --channels N       audio channels (default 2)\n"
        "  --frames N         frames per data packet (default: SYT_INTERVAL\n"
        "                     for the rate -- 8, 16 or 32)\n"
        "  --ring N           DCL ring length; must be a multiple of the\n"
        "                     cadence period (default: derived, >= 64)\n"
        "  --group N          service/callback granularity (default 6)\n"
        "  --period-us N      RT thread period (default: group * 125)\n"
        "  --own-header       claim speed, channel, tcode and data_length in\n"
        "                     the user header instead of leaving them to the\n"
        "                     DCL engine (the default claims SY+TAG only)\n"
        "  --be-headers       write user headers big-endian (PPC question)\n"
        "  --no-callbacks     detach NuDCL callbacks (they are on by default\n"
        "                     and are the liveness signal independent of the\n"
        "                     timestamp mechanism under test)\n"
        "  --notify-cost N    time N Notify() round trips, after start\n"
        "  --branch-all       explicit branch on every DCL (old behaviour);\n"
        "                     default branches only the last DCL to the first\n"
        "  --no-user-header   do not call SetDCLUserHeaderPtr; let the system\n"
        "                     generate the isochronous header\n"
        "  --minimal          barest program: send DCLs + callbacks only, no\n"
        "                     user header, no timestamp/status, no update list.\n"
        "                     If even this does not run, the fault is structural\n"
        "                     (channel binding or start), not per-DCL setup.\n"
        "  --callback-every   callback on every DCL, not just group boundaries\n"
        "  --update-list      give each DCL an update list containing itself,\n"
        "                     so the kernel refreshes its timestamp/status\n"
        "  --dump             print the library's view of the DCL program and\n"
        "                     the port's GetSupported result, then continue\n"
        "  --settle N         seconds to wait after opening the bus before\n"
        "                     starting, so the open-triggered reset is past\n"
        "                     (default 2)\n"
        "  --sched-only       measure RT scheduling only; touch no FireWire\n"
        "\n"
        "AVS experiment ladder (tools/dclprobe/AVS_DIFF.md; independently\n"
        "toggleable, freely composable; run in order, stop at first success):\n"
        "  --start-on-second  S1: arm the talker on the next 1-second boundary\n"
        "                     (kFWDCLCycleEvent / 0 / 0x01FFF000) instead of\n"
        "                     starting immediately -- the known-good client\n"
        "                     never starts immediately\n"
        "  --avs-shape        S2: replicate the known-good program topology --\n"
        "                     open unbranched chain at port creation, overrun\n"
        "                     tail DCL, branches set + full-program notify\n"
        "                     sweep before start, per-segment refill/re-aim at\n"
        "                     runtime (segment = --group cycles). Steady state\n"
        "                     is no longer Notify-free in this mode.\n"
        "  --dcl-flags        S3: kNuDCLDynamic | kNuDCLUpdateBeforeCallback\n"
        "                     on every DCL, as the known-good client sets\n"
        "  (S4, always on: the default user-header mask is now SY+TAG only,\n"
        "   matching the known-good client; --own-header claims the rest)\n"
        "  --remote-port      S5: add an AVS-style remote isoch port to the\n"
        "                     channel as listener (any-channel mask, all five\n"
        "                     handlers); also reports the channel number the\n"
        "                     kernel actually allocated\n"
        "  --no-open          S6: session-less local node -- skip Open(), as\n"
        "                     the known-good client always is\n"
        "  --pump-before-start  S7: service the run loop for 2 s between ring\n"
        "                     build and start -- AVS's run loop is serviced\n"
        "                     continuously by a dedicated thread across that\n"
        "                     span; dclprobe's is otherwise not\n"
        "  --speed N          S8: pin the channel speed, 0..3 = S100..S800.\n"
        "                     Default negotiates the talker's hardware max --\n"
        "                     S800 on FW800 controllers, a speed no known-good\n"
        "                     NuDCL client transmits at (hammer: S400)\n"
        "  --help\n",
        argv0);
}

bool ParseUInt(const char* text, uint32_t& out) {
    if (text == 0 || *text == '\0') {
        return false;
    }
    char* end = 0;
    const unsigned long value = std::strtoul(text, &end, 10);
    if (end == text || *end != '\0') {
        return false;
    }
    out = static_cast<uint32_t>(value);
    return true;
}

bool ParseArgs(int argc, char** argv, Options& opts, bool& wantHelp) {
    for (int i = 1; i < argc; ++i) {
        const std::string arg(argv[i]);
        const bool hasNext = (i + 1) < argc;

        if (arg == "--help" || arg == "-h") {
            wantHelp = true;
            return true;
        } else if (arg == "--sched-only") {
            opts.schedOnly = true;
        } else if (arg == "--own-header") {
            opts.isoch.ownFullHeader = true;
        } else if (arg == "--be-headers") {
            opts.isoch.bigEndianHeaders = true;
        } else if (arg == "--no-callbacks") {
            opts.isoch.enableCallbacks = false;
        } else if (arg == "--seconds" && hasNext) {
            if (!ParseUInt(argv[++i], opts.seconds)) return false;
        } else if (arg == "--rate" && hasNext) {
            if (!ParseUInt(argv[++i], opts.isoch.sampleRateHz)) return false;
        } else if (arg == "--channels" && hasNext) {
            if (!ParseUInt(argv[++i], opts.isoch.channels)) return false;
        } else if (arg == "--frames" && hasNext) {
            if (!ParseUInt(argv[++i], opts.isoch.framesPerDataPacket)) return false;
        } else if (arg == "--ring" && hasNext) {
            if (!ParseUInt(argv[++i], opts.isoch.ringPackets)) return false;
        } else if (arg == "--group" && hasNext) {
            if (!ParseUInt(argv[++i], opts.isoch.groupPackets)) return false;
        } else if (arg == "--period-us" && hasNext) {
            if (!ParseUInt(argv[++i], opts.periodUs)) return false;
        } else if (arg == "--notify-cost" && hasNext) {
            if (!ParseUInt(argv[++i], opts.notifyIters)) return false;
        } else if (arg == "--branch-all") {
            opts.isoch.branchEveryDcl = true;
        } else if (arg == "--callback-every") {
            opts.isoch.callbackEveryDcl = true;
        } else if (arg == "--update-list") {
            opts.isoch.selfUpdateList = true;
        } else if (arg == "--no-user-header") {
            opts.isoch.noUserHeader = true;
        } else if (arg == "--minimal") {
            opts.isoch.minimalProgram = true;
            opts.isoch.callbackEveryDcl = true;
        } else if (arg == "--dump") {
            opts.isoch.dumpProgram = true;
        } else if (arg == "--start-on-second") {
            opts.isoch.startOnSecond = true;
        } else if (arg == "--avs-shape") {
            opts.isoch.avsShape = true;
        } else if (arg == "--dcl-flags") {
            opts.isoch.dclFlags = true;
        } else if (arg == "--remote-port") {
            opts.isoch.remotePort = true;
        } else if (arg == "--no-open") {
            opts.isoch.noOpen = true;
        } else if (arg == "--pump-before-start") {
            opts.isoch.pumpBeforeStart = true;
        } else if (arg == "--speed" && hasNext) {
            if (!ParseUInt(argv[++i], opts.isoch.speedCode)) return false;
            if (opts.isoch.speedCode > 3) return false;
        } else if (arg == "--settle" && hasNext) {
            if (!ParseUInt(argv[++i], opts.settleSeconds)) return false;
        } else {
            std::fprintf(stderr, "unrecognised argument: %s\n", arg.c_str());
            return false;
        }
    }
    return true;
}

void ReportSeries(const char* label, SampleSeries& series, const char* unit) {
    if (series.Empty()) {
        std::printf("  %-22s (no samples)\n", label);
        return;
    }
    const SampleSeries::Summary s = series.Summarize();
    std::printf("  %-22s min=%lld  p50=%lld  p99=%lld  max=%lld  mean=%.1f %s\n",
                label,
                static_cast<long long>(s.min), static_cast<long long>(s.p50),
                static_cast<long long>(s.p99), static_cast<long long>(s.max),
                s.mean, unit);
    if (series.Dropped() != 0) {
        std::printf("  %-22s (%llu samples dropped: capacity reached)\n", "",
                    static_cast<unsigned long long>(series.Dropped()));
    }
}

void ReportScheduling(TimeConstraintThread& rt, uint32_t periodUs) {
    std::printf("\n-- scheduling --\n");
    std::printf("  time-constraint policy: %s\n",
                rt.PolicyApplied() ? "GRANTED" : "REFUSED");
    if (!rt.PolicyApplied()) {
        std::printf("  reason: %s\n", rt.PolicyError());
    }
    std::printf("  requested period:      %lu us\n",
                static_cast<unsigned long>(periodUs));
    std::printf("  ticks:                 %llu (overruns %llu)\n",
                static_cast<unsigned long long>(rt.Ticks()),
                static_cast<unsigned long long>(rt.Overruns()));
    ReportSeries("wake lateness", rt.Lateness(), "ns");
    ReportSeries("observed period", rt.Period(), "ns");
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
    if (opts.isoch.groupPackets == 0) {
        opts.isoch.groupPackets = 6;
    }
    if (opts.periodUs == 0) {
        opts.periodUs = opts.isoch.groupPackets * 125; // 125 us per isoch cycle
    }

    const Cadence cadence = ComputeCadence(opts.isoch);
    const uint32_t framesPerPacket = EffectiveFramesPerDataPacket(opts.isoch);

    std::printf("dclprobe -- NuDCL isochronous transmit probe\n");
    std::printf("  rate=%lu Hz  channels=%lu  frames/packet=%lu%s  group=%lu\n",
                static_cast<unsigned long>(opts.isoch.sampleRateHz),
                static_cast<unsigned long>(opts.isoch.channels),
                static_cast<unsigned long>(framesPerPacket),
                opts.isoch.framesPerDataPacket == 0 ? " (SYT_INTERVAL)" : "",
                static_cast<unsigned long>(opts.isoch.groupPackets));
    if (!cadence.valid) {
        std::fprintf(stderr,
                     "\nno valid cadence: %lu Hz needs %lu frames per cycle but a\n"
                     "packet carries only %lu. An isochronous cycle holds at most one\n"
                     "packet, which is why SYT_INTERVAL grows with the rate.\n",
                     static_cast<unsigned long>(opts.isoch.sampleRateHz),
                     static_cast<unsigned long>(opts.isoch.sampleRateHz / 8000),
                     static_cast<unsigned long>(framesPerPacket));
        return 2;
    }
    std::printf("  cadence period: %lu packets (%lu data, %lu frames) = %.2f ms\n",
                static_cast<unsigned long>(cadence.periodPackets),
                static_cast<unsigned long>(cadence.dataPacketsPerPeriod),
                static_cast<unsigned long>(cadence.framesPerPeriod),
                static_cast<double>(cadence.periodPackets) * 0.125);
    std::printf("  RT period: %lu us   run length: %lu s\n",
                static_cast<unsigned long>(opts.periodUs),
                static_cast<unsigned long>(opts.seconds));

    MachTimebase timebase;
    std::printf("  mach timebase: %lu/%lu\n",
                static_cast<unsigned long>(timebase.Numer()),
                static_cast<unsigned long>(timebase.Denom()));

    const uint64_t periodNs = static_cast<uint64_t>(opts.periodUs) * 1000ULL;
    // Computation/constraint chosen the way an audio IO thread would: a small
    // slice of the period for work, and the whole period as the deadline.
    TimeConstraintThread rt(timebase, periodNs, periodNs / 4, periodNs);

    if (opts.schedOnly) {
        std::printf("\n[sched-only] no FireWire resources will be touched.\n");
        ProbeState idle;
        // A tick that does nothing but let the RT loop measure itself.
        struct Local {
            static bool Tick(void*, uint64_t, uint64_t) { return true; }
        };
        if (!rt.Start(&Local::Tick, &idle)) {
            std::fprintf(stderr, "failed to start RT thread\n");
            return 1;
        }
        ::sleep(opts.seconds);
        rt.RequestStop();
        rt.Join();
        ReportScheduling(rt, opts.periodUs);
        std::printf("\nverdict: this is the scheduling ceiling available to a\n"
                    "userspace driver on this machine. Compare p99 wake lateness\n"
                    "against ASFW's 1.33 ms jitter budget"
                    " (kSchedulingJitterFrames=64 @ 48 kHz).\n");
        return 0;
    }

    DclProbe probe;
    std::string error;

    if (!probe.OpenBus(error, opts.isoch.noOpen)) {
        std::fprintf(stderr, "OpenBus failed: %s\n", error.c_str());
        return 1;
    }
    std::printf("\n-- bus --\n  %s%s\n", probe.BusSummary().c_str(),
                opts.isoch.noOpen ? "  (session-less: Open() skipped)  [S6]" : "");

    // Opening the local node user client provokes a bus reset, and a reset
    // force-stops a running isoch channel. Let it settle before starting,
    // otherwise the ring can be killed microseconds after Start() returns
    // success -- which looks exactly like "never transmitted".
    if (opts.settleSeconds != 0) {
        std::printf("  settling %lu s for the open-triggered bus reset...\n",
                    static_cast<unsigned long>(opts.settleSeconds));
        for (uint32_t i = 0; i < opts.settleSeconds; ++i) {
            CFRunLoopRunInMode(kCFRunLoopDefaultMode, 1.0, false);
        }
        std::printf("  generation after settle: %lu\n",
                    static_cast<unsigned long>(probe.CurrentGeneration()));
    }

    if (!probe.BuildRing(opts.isoch, error)) {
        std::fprintf(stderr, "BuildRing failed: %s\n", error.c_str());
        return 1;
    }
    std::printf("  ring: %lu DCLs = %.2f ms of runway  (branch: %s)\n",
                static_cast<unsigned long>(probe.RingPackets()),
                static_cast<double>(probe.RingPackets()) * 0.125,
                opts.isoch.avsShape
                    ? "AVS virtual ring"
                    : (opts.isoch.branchEveryDcl ? "every DCL"
                                                 : "last -> first only"));
    std::printf("  start condition: %s\n",
                opts.isoch.startOnSecond
                    ? "cycle match, next 1-second boundary "
                      "(kFWDCLCycleEvent / 0 / 0x01FFF000)  [S1]"
                    : "immediate (0 / 0 / 0)");
    if (opts.isoch.dclFlags) {
        std::printf("  DCL flags: kNuDCLDynamic | kNuDCLUpdateBeforeCallback "
                    "on every DCL  [S3]\n");
    }
    if (opts.isoch.remotePort) {
        std::printf("  remote port: AVS-style listener on the channel, "
                    "any-channel mask  [S5]\n");
    }
    if (opts.isoch.avsShape) {
        const uint32_t segs = probe.RingPackets() / opts.isoch.groupPackets;
        std::printf("  AVS shape [S2]: %lu segments x %lu cycles, open tail + "
                    "overrun DCL,\n"
                    "  pre-start notify sweep, per-segment runtime re-aim. "
                    "Timestamps land on\n"
                    "  segment-end DCLs only, and the steady state is NOT "
                    "Notify-free.\n",
                    static_cast<unsigned long>(segs),
                    static_cast<unsigned long>(opts.isoch.groupPackets));
    }
    if (opts.isoch.minimalProgram) {
        std::printf("  MINIMAL program: no user header, no timestamp/status, "
                    "callbacks only.\n"
                    "  (timestamps cannot be reported in this mode -- judge by "
                    "callbacks alone)\n");
    }
    if (opts.isoch.dumpProgram) {
        probe.DumpProgram();
    }

    // S7: AVS never has a moment where isoch objects exist and the run loop
    // is not being serviced (a dedicated thread runs CFRunLoopRun throughout,
    // FireWireUniversalIsoch.cpp:299-347). dclprobe's single-threaded flow
    // leaves the loop unserviced from ring build through Start; if any part
    // of port/program setup completes via the loop, Start would race it.
    if (opts.isoch.pumpBeforeStart) {
        std::printf("  pumping the run loop 2 s before start  [S7]\n");
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, 1.0, false);
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, 1.0, false);
    }

    if (!probe.StartTransmit(error)) {
        std::fprintf(stderr, "StartTransmit failed: %s\n", error.c_str());
        return 1;
    }
    if (opts.isoch.avsShape) {
        std::printf("  pre-start notify sweep: %lu batches, %lu failed",
                    static_cast<unsigned long>(probe.SweepBatches()),
                    static_cast<unsigned long>(probe.SweepFailures()));
        if (probe.SweepFailures() != 0) {
            std::printf(" (first error 0x%08lx)",
                        static_cast<unsigned long>(probe.FirstSweepError()));
        }
        std::printf("\n");
        if (probe.SweepFailures() != 0) {
            std::printf("  (the known-good client also only logs sweep "
                        "failures; whether the branches\n"
                        "  still reached the kernel is part of what this run "
                        "measures)\n");
        }
    }
    std::printf("  transmitting.\n");

    // Only meaningful once the program is running: IOFireWireLibIsoch.h:928-929
    // says a non-running program is updated directly, and the kernel rejects
    // Notify() on one with kIOReturnNotPermitted (0xe00002e2).
    if (opts.notifyIters != 0) {
        double meanNs = 0.0;
        if (probe.MeasureNotifyCost(opts.notifyIters, meanNs, error)) {
            std::printf("  Notify() mean cost: %.0f ns over %lu iterations\n",
                        meanNs, static_cast<unsigned long>(opts.notifyIters));
        } else {
            std::printf("  Notify() cost measurement failed: %s\n", error.c_str());
        }
    }

    ProbeState state;
    state.probe = &probe;
    state.rtRefills = !opts.isoch.avsShape;
    state.lastStamp.assign(probe.RingPackets(), 0u);
    state.seen.assign(probe.RingPackets(), 0u);

    if (!rt.Start(&ProbeTick, &state)) {
        std::fprintf(stderr, "failed to start RT thread\n");
        probe.StopTransmit();
        return 1;
    }

    // Keep the main thread out of the RT thread's way. When callbacks are
    // enabled it must service the run loop, which is precisely the comparison
    // being made: run-loop delivery versus shared-memory polling.
    NudgeCurrentThreadPriority(-1);
    // Always service the run loop: it carries the channel force-stop
    // notification whether or not per-DCL callbacks are enabled.
    for (uint32_t elapsed = 0; elapsed < opts.seconds; ++elapsed) {
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, 1.0, false);
    }

    rt.RequestStop();
    rt.Join();
    probe.StopTransmit();

    // ------------------------------------------------------------ reporting

    ReportScheduling(rt, opts.periodUs);

    const uint64_t expectedPackets =
        static_cast<uint64_t>(opts.seconds) * 8000ULL;
    // In AVS-shape mode only segment-end DCLs carry a timestamp pointer, so
    // the observable stamp rate is 8000 / segmentCycles per second, not 8000.
    const uint64_t expectedStamps =
        opts.isoch.avsShape ? expectedPackets / opts.isoch.groupPackets
                            : expectedPackets;

    std::printf("\n-- packets --\n");
    std::printf("  observed:              %llu%s\n",
                static_cast<unsigned long long>(state.totalNewPackets),
                opts.isoch.avsShape ? "  (segment-end stamps only)" : "");
    std::printf("  expected:              %llu%s\n",
                static_cast<unsigned long long>(expectedStamps),
                opts.isoch.avsShape ? "  (8000/s / segment cycles)"
                                    : "  (8000/s)");
    if (expectedStamps != 0) {
        std::printf("  ratio:                 %.4f\n",
                    static_cast<double>(state.totalNewPackets) /
                        static_cast<double>(expectedStamps));
    }
    std::printf("  max new per tick:      %lu (ring holds %lu)\n",
                static_cast<unsigned long>(state.maxNewPerTick),
                static_cast<unsigned long>(probe.RingPackets()));
    std::printf("  idle ticks:            %llu\n",
                static_cast<unsigned long long>(state.idleTicks));
    ReportSeries("new packets per tick", state.newPerTick, "packets");

    std::printf("\n-- timestamp encoding --\n");
    std::printf("  ring length is %lu, so a correct decoding should show a\n"
                "  per-slot lap delta of exactly %lu cycles.\n",
                static_cast<unsigned long>(probe.RingPackets()),
                static_cast<unsigned long>(probe.RingPackets()));
    ReportSeries("OHCI cycleCount lap", state.ohciCycleDelta, "cycles");
    ReportSeries("CYCLE_TIMER cycle lap", state.fullCycleDelta, "cycles");
    std::printf("  raw samples:");
    for (uint32_t i = 0; i < 4; ++i) {
        // In AVS-shape mode only segment-end slots carry a timestamp pointer;
        // sample those instead of the (always-zero) first slots.
        const uint32_t slot = opts.isoch.avsShape
                                  ? (i + 1) * opts.isoch.groupPackets - 1
                                  : i;
        if (slot >= probe.RingPackets()) {
            break;
        }
        std::printf(" [%lu]=0x%08lx", static_cast<unsigned long>(slot),
                    static_cast<unsigned long>(probe.TimestampAt(slot)));
    }
    std::printf("\n");

    const uint64_t expectedCallbacks =
        opts.isoch.groupPackets != 0 ? expectedPackets / opts.isoch.groupPackets : 0;
    const uint32_t callbacks = probe.CallbackCount();
    if (opts.isoch.enableCallbacks) {
        std::printf("\n-- callbacks (liveness) --\n");
        std::printf("  delivered:             %lu\n",
                    static_cast<unsigned long>(callbacks));
        std::printf("  expected:              %llu\n",
                    static_cast<unsigned long long>(expectedCallbacks));
    }

    const uint32_t endGeneration = probe.CurrentGeneration();
    std::printf("\n-- channel health --\n");
    std::printf("  bus generation:        %lu at open -> %lu at end%s\n",
                static_cast<unsigned long>(probe.StartGeneration()),
                static_cast<unsigned long>(endGeneration),
                endGeneration != probe.StartGeneration() ? "  (BUS RESET)" : "");
    std::printf("  force stops:           %lu%s\n",
                static_cast<unsigned long>(probe.ForceStopCount()),
                probe.ForceStopCount() != 0 ? "  <-- channel was killed" : "");
    if (probe.ForceStopCount() != 0) {
        std::printf("  last stop condition:   0x%08lx\n",
                    static_cast<unsigned long>(probe.LastStopCondition()));
    }
    if (opts.isoch.remotePort) {
        std::printf("  remote port handlers:  GetSupported x%lu  AllocatePort "
                    "x%lu  Start x%lu  Stop x%lu  Release x%lu\n",
                    static_cast<unsigned long>(probe.RemoteGetSupportedCalls()),
                    static_cast<unsigned long>(probe.RemoteAllocateCalls()),
                    static_cast<unsigned long>(probe.RemoteStartCalls()),
                    static_cast<unsigned long>(probe.RemoteStopCalls()),
                    static_cast<unsigned long>(probe.RemoteReleaseCalls()));
        if (probe.RemoteChannel() != 0xFFFFFFFFu) {
            const char* speedNames[4] = {"S100", "S200", "S400", "S800"};
            const uint32_t spd = probe.RemoteSpeed();
            std::printf("  allocated channel:     %lu at speed %s\n",
                        static_cast<unsigned long>(probe.RemoteChannel()),
                        spd < 4 ? speedNames[spd] : "?");
        }
    }
    if (opts.isoch.avsShape) {
        std::printf("  overrun DCL fired:     %lu%s\n",
                    static_cast<unsigned long>(probe.OverrunCount()),
                    probe.OverrunCount() != 0
                        ? "  <-- program EXECUTED; refill/re-aim lost the race"
                        : "");
        std::printf("  runtime notify errors: %lu%s",
                    static_cast<unsigned long>(probe.NotifyErrors()),
                    probe.NotifyErrors() != 0 ? "  (last " : "\n");
        if (probe.NotifyErrors() != 0) {
            std::printf("0x%08lx)\n",
                        static_cast<unsigned long>(probe.LastNotifyError()));
        }
    }

    std::printf("\n-- what to conclude --\n");
    if (state.totalNewPackets == 0 && callbacks == 0 &&
        probe.OverrunCount() != 0) {
        std::printf("  Timestamps and callbacks dark, but the OVERRUN DCL "
                    "fired: the program\n"
                    "  EXECUTED and ran off its tail. The start path works; "
                    "the segment\n"
                    "  callback/notify machinery did not. Look at the runtime "
                    "notify errors.\n");
    } else if (state.totalNewPackets == 0 && callbacks == 0) {
        std::printf("  No timestamps and no callbacks.\n");
        if (!opts.isoch.avsShape) {
            std::printf("  NOTE: these are not fully independent -- both are\n"
                        "  kernel-side refreshes of a DCL. If no DCL carries an\n"
                        "  update list, both can stay dark while the ring is in\n"
                        "  fact transmitting. Re-run with --update-list\n"
                        "  --callback-every --dump before concluding it is dead.\n");
        }
        if (probe.ForceStopCount() != 0) {
            std::printf("  A force stop was delivered -- that is the cause.\n"
                        "  Retry with a larger --settle so the open-triggered\n"
                        "  bus reset lands before the channel starts.\n");
        } else if (endGeneration != probe.StartGeneration()) {
            std::printf("  The bus generation moved but no force stop arrived.\n"
                        "  A reset likely killed the channel while the\n"
                        "  notification path was not yet live.\n");
        } else {
            std::printf("  No reset and no force stop, so the program was\n"
                        "  accepted and simply did not run. Suspect the DCL\n"
                        "  program export or the isoch port start path.\n");
        }
    } else if (state.totalNewPackets == 0 && callbacks != 0) {
        std::printf("  TRANSMITTING, BUT TIMESTAMPS ARE NOT WRITTEN.\n");
        std::printf("  %lu callbacks arrived, so the ring IS running and the\n"
                    "  cadence-baked design works -- Notify() was never called\n"
                    "  on the hot path. Only the timestamp mechanism is wrong:\n"
                    "  a static NuDCL likely needs an update list or the\n"
                    "  dynamic flag before the kernel writes its timestamp.\n",
                    static_cast<unsigned long>(callbacks));
    } else if (opts.isoch.avsShape) {
        std::printf("  THE RING RAN under the AVS shape. This mode proves the\n"
                    "  program executes, not the Notify-free steady state --\n"
                    "  peel differences back toward the plain probe to find\n"
                    "  the one that matters (see AVS_DIFF.md's ladder).\n");
        std::printf("  * a stamp ratio near 1.0 means every segment-end fired\n"
                    "    on cadence for the whole run.\n");
        std::printf("  * overrun DCL fired %lu times; nonzero means the refill\n"
                    "    engine lost the race at some point.\n",
                    static_cast<unsigned long>(probe.OverrunCount()));
        std::printf("  * whichever lap-delta row clusters tightly on %lu\n"
                    "    identifies the timestamp encoding.\n",
                    static_cast<unsigned long>(probe.RingPackets()));
    } else {
        std::printf("  * Notify() was never called on the hot path. A packet\n"
                    "    ratio near 1.0 means a cadence-baked ring transmits\n"
                    "    with buffer writes alone.\n");
        std::printf("  * max-new-per-tick approaching the ring length means the\n"
                    "    RT thread nearly lapped the hardware.\n");
        std::printf("  * whichever lap-delta row clusters tightly on %lu\n"
                    "    identifies the timestamp encoding.\n",
                    static_cast<unsigned long>(probe.RingPackets()));
    }
    return 0;
}
