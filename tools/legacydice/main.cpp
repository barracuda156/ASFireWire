// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 ASFireWire Project
//
// main.cpp -- tools/legacydice: the M2 composition root for the legacy-macOS
// port's DICE/TCAT control plane (10.6 PPC / 10.15 x86_64). See
// ASFWDriver/Async/Legacy/BUILD_PLAN.md's "M2 plan" + "M2-A output" +
// "M2-B output" for the frozen design this file wires together -- every
// design decision below (file set, backend surface, mailbox wiring shape,
// OWNER-claim formula) was already made there; this is build wiring, not
// new design (task M2-C).
//
// Scans the bus like tools/legacyscan (ROMScanner + DeviceRegistry +
// DeviceManager), then for every discovered device DeviceProfiles already
// classified as an audio candidate: registers a kernel-allocated inbound
// address space (IInboundAddressSpacePort, "M2-B output") for DICE
// notification quadlets, claims the DICE GLOBAL_OWNER register with a
// 64-bit CAS at the *returned* address -- re-composing the read->CAS
// sequence documented in "M2-A output" (DICEDuplexBringupController::
// OwnerValue()/DoClaimOwner(), DICEDuplexBringupController.cpp:278-282,
// 486-511 -- excluded from this build as stream-coupled, so the sequence is
// re-implemented here directly against ProtocolRegisterIO/DICETransaction,
// substituting the M2-B kernel-allocated address for the dext's fixed
// NotificationMailbox::kHandlerOffset), reads and prints the decoded global
// register block (DICETransaction::ReadGeneralSections + ReadGlobalState --
// owner/clock caps/select/rate/status/nickname), watches for
// device-initiated notifications for a bounded window, then releases
// ownership and unregisters the address space in that order (per "M2-B
// output"'s deferred unregister-while-hot note: release write before
// Unregister).
//
// Control plane only, per the M2 scope fence: no isoch, no stream bring-up,
// no AudioDriverKit. The one mutating operation -- a clock-select rate
// toggle behind the opt-in --toggle-rate flag -- was added as the M2-E
// round-three judgment call: with no external clock gear on the rig, a
// CLOCK_SELECT write (device answers NOTIFY_CLOCK_ACCEPTED to the owner
// address) is the only reachable notification stimulus. Recipe mirrors
// Linux dice-stream.c:60-99 (write with source bits preserved, wait for
// the accept notification, verify by read-back, restore).

#include "../../ASFWDriver/Async/Legacy/FireWireLibBusImpl.hpp"
#include "../../ASFWDriver/Async/Interfaces/IInboundAddressSpacePort.hpp"
#include "../../ASFWDriver/Audio/Protocols/DICE/Core/DICENotificationMailbox.hpp"
#include "../../ASFWDriver/Audio/Protocols/DICE/Core/DICETransaction.hpp"
#include "../../ASFWDriver/Audio/Protocols/DICE/Core/DICETypes.hpp"
#include "../../ASFWDriver/ConfigROM/ROMScanner.hpp"
#include "../../ASFWDriver/Discovery/DeviceManager.hpp"
#include "../../ASFWDriver/Discovery/DeviceRegistry.hpp"
#include "../../ASFWDriver/Discovery/SpeedPolicy.hpp"
#include "../../ASFWDriver/Protocols/Ports/ProtocolRegisterIO.hpp"

#include <CoreFoundation/CoreFoundation.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

using ASFW::Async::Legacy::FireWireLibBusImpl;
using ASFW::Async::Legacy::ScopedDeviceSession;
using ASFW::Async::InboundAddressSpace;
using ASFW::Async::InboundWrite;
namespace FW = ASFW::FW;
namespace Discovery = ASFW::Discovery;
namespace DICE = ASFW::Audio::DICE;
namespace Ports = ASFW::Protocols::Ports;

namespace {

struct Options {
    unsigned settleSeconds = 2;
    unsigned watchSeconds = 5;
    bool toggleRate = false;
};

void PrintUsage(const char* argv0) {
    std::printf(
        "usage: %s [options]\n"
        "\n"
        "Scans the bus for a DICE/TCAT audio device (DeviceProfiles\n"
        "audioCandidate match), claims its GLOBAL_OWNER register, reads and\n"
        "prints the decoded global register block, then watches for device\n"
        "notifications for a bounded window before releasing ownership.\n"
        "Control plane only -- no isoch, no stream bring-up.\n"
        "\n"
        "  --settle N   seconds to wait after Open() before scanning\n"
        "               (default 2, same as tools/legacyscan's --settle).\n"
        "  --watch N    seconds to watch for DICE notifications after the\n"
        "               OWNER claim (default 5; 0 skips the watch phase).\n"
        "  --toggle-rate  MUTATING: toggle the sample rate (48k <-> 44.1k)\n"
        "               via GLOBAL_CLOCK_SELECT and wait for the device's\n"
        "               NOTIFY_CLOCK_ACCEPTED write -- the software-only\n"
        "               notification stimulus. Restores the original rate\n"
        "               before the watch phase.\n"
        "  --help\n",
        argv0);
}

bool ParseArgs(int argc, char** argv, Options& opts, bool& wantHelp) {
    for (int i = 1; i < argc; ++i) {
        const std::string arg(argv[i]);
        if (arg == "--help" || arg == "-h") {
            wantHelp = true;
            return true;
        } else if (arg == "--settle" && (i + 1) < argc) {
            char* end = nullptr;
            const unsigned long value = std::strtoul(argv[++i], &end, 10);
            if (end == argv[i] || *end != '\0') {
                return false;
            }
            opts.settleSeconds = static_cast<unsigned>(value);
        } else if (arg == "--watch" && (i + 1) < argc) {
            char* end = nullptr;
            const unsigned long value = std::strtoul(argv[++i], &end, 10);
            if (end == argv[i] || *end != '\0') {
                return false;
            }
            opts.watchSeconds = static_cast<unsigned>(value);
        } else if (arg == "--toggle-rate") {
            opts.toggleRate = true;
        } else {
            std::fprintf(stderr, "unrecognised argument: %s\n", arg.c_str());
            return false;
        }
    }
    return true;
}

// Same run-loop-pumping idiom as tools/legacyscan's RunLoopUntil: every
// FireWireLibBusImpl completion arrives on whichever CFRunLoop Open() was
// called from, never inline.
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

const char* ClockSourceName(DICE::ClockSource source) {
    switch (source) {
        case DICE::ClockSource::AES1:      return "AES1";
        case DICE::ClockSource::AES2:      return "AES2";
        case DICE::ClockSource::AES3:      return "AES3";
        case DICE::ClockSource::AES4:      return "AES4";
        case DICE::ClockSource::AESAny:    return "AESAny";
        case DICE::ClockSource::ADAT:      return "ADAT";
        case DICE::ClockSource::TDIF:      return "TDIF";
        case DICE::ClockSource::WordClock: return "WordClock";
        case DICE::ClockSource::ARX1:      return "ARX1";
        case DICE::ClockSource::ARX2:      return "ARX2";
        case DICE::ClockSource::ARX3:      return "ARX3";
        case DICE::ClockSource::ARX4:      return "ARX4";
        case DICE::ClockSource::Internal:  return "Internal";
    }
    return "Unknown";
}

void PrintGlobalState(const DICE::GlobalState& state) {
    char statusStr[40];
    char extStr[128];
    char notifyStr[96];
    std::printf("  Owner:     0x%016llx\n", static_cast<unsigned long long>(state.owner));
    std::printf("  Clock:     select=0x%08x source=%s rateIdx=%u %s\n", state.clockSelect,
               ClockSourceName(static_cast<DICE::ClockSource>(state.clockSelect &
                                                               DICE::ClockSelect::kSourceMask)),
               (state.clockSelect & DICE::ClockSelect::kRateMask) >> DICE::ClockSelect::kRateShift,
               DICE::FormatGlobalStatus(state.status, statusStr, sizeof(statusStr)));
    std::printf("  Rate:      %u Hz (caps=0x%08x: %s)\n", state.sampleRate, state.clockCaps,
               state.SupportedRatesDescription());
    std::printf("  ExtStatus: %s\n", DICE::FormatExtStatus(state.extStatus, extStr, sizeof(extStr)));
    std::printf("  Notify:    %s\n",
               DICE::FormatNotification(state.notification, notifyStr, sizeof(notifyStr)));
    std::printf("  Version:   0x%08x  Enabled: %d  Nickname: \"%s\"\n", state.version,
               state.enabled ? 1 : 0, state.nickname);
}

// Context for DICE::NotificationMailbox::SetObserver -- ObserverFn is a raw
// function pointer (see DICENotificationMailbox.hpp), not a std::function, so
// per-run state is threaded through the context pointer instead of a capture.
struct NotifyState {
    unsigned count = 0;
    unsigned acceptedCount = 0;  // notifications carrying NOTIFY_CLOCK_ACCEPTED
};

void OnDiceNotification(void* context, uint32_t bits) {
    char buf[96];
    std::printf("  [notify] %s (raw=0x%08x)\n", DICE::FormatNotification(bits, buf, sizeof(buf)),
               bits);
    if (context != nullptr) {
        auto* state = static_cast<NotifyState*>(context);
        state->count += 1;
        if ((bits & DICE::Notify::kClockAccepted) != 0) {
            state->acceptedCount += 1;
        }
    }
}

// The M2-A/M2-B-frozen DICE control-plane round for one already-routed
// device: register the notification address space, claim GLOBAL_OWNER at
// the returned address, read + print the decoded global register block,
// watch for notifications, then release. See this file's header comment for
// the excluded-source recipe this re-composes.
void RunDiceControl(FireWireLibBusImpl& bus, Discovery::DeviceRegistry& registry,
                    Discovery::Guid64 guid, const std::string& label, unsigned watchSeconds,
                    bool toggleRate) {
    const auto routeOpt = registry.CurrentRoute(guid);
    if (!routeOpt || !*routeOpt) {
        std::fprintf(stderr, "  %s: no live route -- skipping DICE control\n", label.c_str());
        return;
    }
    const Discovery::DeviceRouteToken route = *routeOpt;

    const ScopedDeviceSession hold(bus, guid);
    Ports::ProtocolRegisterIO io(bus, bus, registry, route);
    DICE::DICETransaction dice(io);

    DICE::NotificationMailbox::Reset();
    NotifyState notifyState;
    DICE::NotificationMailbox::SetObserver(&notifyState, &OnDiceNotification);

    // Mailbox wiring shape per "M2-B output": the handler feeds
    // PublishInboundNotification (quadlet-only) and logs on false;
    // MatchesDestOffset() is bypassed by design since the address is
    // kernel-chosen, not the dext's fixed kHandlerOffset.
    const InboundAddressSpace space = bus.RegisterInboundAddressSpace(
        4, [](const InboundWrite& write) {
            if (!DICE::NotificationMailbox::PublishInboundNotification(write.data.data(),
                                                                       write.data.size())) {
                std::fprintf(stderr,
                             "  legacydice: inbound write from node %u was not a lone quadlet"
                             " (%zu bytes) -- ignored\n",
                             write.sourceNode.value, write.data.size());
            }
        });
    if (!space.handle.IsValid()) {
        std::fprintf(stderr, "  %s: RegisterInboundAddressSpace failed\n", label.c_str());
        DICE::NotificationMailbox::ClearObserver(&notifyState);
        return;
    }
    std::printf("  Notification address space: 0x%04x:%08x\n", space.address.addressHi,
               space.address.addressLo);

    bool done = false;
    IOReturn sectionsStatus = kIOReturnError;
    DICE::GeneralSections sections{};
    dice.ReadGeneralSections([&](IOReturn status, DICE::GeneralSections s) {
        sectionsStatus = status;
        sections = s;
        done = true;
    });
    if (!RunLoopUntil(done, 10.0) || sectionsStatus != kIOReturnSuccess) {
        std::fprintf(stderr, "  %s: ReadGeneralSections failed (status=%d)\n", label.c_str(),
                     sectionsStatus);
        bus.UnregisterInboundAddressSpace(space.handle);
        DICE::NotificationMailbox::ClearObserver(&notifyState);
        return;
    }

    done = false;
    IOReturn globalStatus = kIOReturnError;
    DICE::GlobalState global{};
    dice.ReadGlobalState(sections, [&](IOReturn status, DICE::GlobalState g) {
        globalStatus = status;
        global = g;
        done = true;
    });
    if (!RunLoopUntil(done, 10.0) || globalStatus != kIOReturnSuccess) {
        std::fprintf(stderr, "  %s: ReadGlobalState failed (status=%d)\n", label.c_str(),
                     globalStatus);
        bus.UnregisterInboundAddressSpace(space.handle);
        DICE::NotificationMailbox::ClearObserver(&notifyState);
        return;
    }

    std::printf("  -- global register block (pre-claim) --\n");
    PrintGlobalState(global);

    // OwnerValue() recipe, "M2-A output": (0xFFC0|localNode6) << 48 | address,
    // with the M2-B kernel-allocated space's returned address standing in for
    // the dext's fixed NotificationMailbox::kHandlerOffset.
    const uint64_t base48 =
        (static_cast<uint64_t>(space.address.addressHi) << 32) | space.address.addressLo;
    const uint64_t localNodeId =
        0xFFC0ULL | (static_cast<uint64_t>(bus.GetLocalNodeID().value) & 0x3FULL);
    const uint64_t ownerValue = (localNodeId << DICE::kOwnerNodeShift) | base48;
    const ASFW::Async::FWAddress ownerAddress =
        DICE::MakeDICEAddress(sections.global.offset + DICE::GlobalOffset::kOwnerHi);

    // Linux tolerance (register_notification_address, dice-transaction.c:
    // 191-196, "The address seems to be already registered"): a pre-claim
    // owner equal to the value we are about to write means the register
    // already routes notifications to this node+address -- e.g. a prior run
    // that claimed successfully but exited without its release (the G5
    // Locked64 readback bug caused exactly that leak). Reassert by CAS'ing
    // from that value instead of kOwnerNoOwner; the exit release then
    // restores kOwnerNoOwner and un-wedges the device without a power cycle.
    const uint64_t expectedOwner =
        (global.owner == ownerValue) ? ownerValue : DICE::kOwnerNoOwner;
    if (expectedOwner == ownerValue) {
        std::printf("  pre-claim owner already routes to us -- reasserting a stale claim\n");
    }

    done = false;
    ASFW::Async::AsyncStatus casStatus{};
    uint64_t previousOwner = 0;
    (void)io.CompareSwap64BE(ownerAddress, expectedOwner, ownerValue,
                             [&](ASFW::Async::AsyncStatus status, uint64_t previous) {
                                 casStatus = status;
                                 previousOwner = previous;
                                 done = true;
                             });
    bool claimed = false;
    if (!RunLoopUntil(done, 10.0) || casStatus != ASFW::Async::AsyncStatus::kSuccess) {
        std::fprintf(stderr, "  %s: OWNER CompareSwap64BE failed (status=%s)\n", label.c_str(),
                     ASFW::Async::ToString(casStatus));
    } else if (previousOwner != DICE::kOwnerNoOwner && previousOwner != ownerValue) {
        // Matches DoClaimOwner's exclusive-access check: someone else already
        // owns it and it isn't a repeat of our own claim.
        std::fprintf(stderr, "  %s: OWNER already claimed by 0x%016llx -- not ours, refusing\n",
                     label.c_str(), static_cast<unsigned long long>(previousOwner));
    } else {
        claimed = true;
        std::printf("  OWNER claimed: 0x%016llx (was 0x%016llx)\n",
                    static_cast<unsigned long long>(ownerValue),
                    static_cast<unsigned long long>(previousOwner));
    }

    if (claimed && toggleRate) {
        // The M2-E mutating op: toggle the sample rate via GLOBAL_CLOCK_SELECT
        // and wait for the device to write NOTIFY_CLOCK_ACCEPTED to our
        // notification space -- the completion signal Linux blocks on before
        // streaming (dice-stream.c:92, NOTIFICATION_TIMEOUT_MS=100; generous
        // 2 s here). Two steps, target then restore, each expecting its own
        // notification. The target rate is always DIFFERENT from the current
        // one: Linux treats a value-unchanged write's missing notification
        // as success (dice-stream.c:94-95), i.e. no-change writes may not
        // notify -- a same-value write would prove nothing.
        const uint32_t originalSelect = global.clockSelect;
        const uint32_t currentIdx =
            (originalSelect & DICE::ClockSelect::kRateMask) >> DICE::ClockSelect::kRateShift;
        const uint32_t targetIdx = (currentIdx == 2u) ? 1u : 2u;  // 48k <-> 44.1k
        const ASFW::Async::FWAddress clockSelectAddr =
            DICE::MakeDICEAddress(sections.global.offset + DICE::GlobalOffset::kClockSelect);

        // Rate-caps register: one bit per rate index (Linux dice-interface.h
        // CLOCK_CAPS_RATE_*), already decoded in the caps print above.
        if ((global.clockCaps & (1u << targetIdx)) == 0) {
            std::fprintf(stderr,
                         "  %s: --toggle-rate: caps 0x%08x lack rate idx %u -- skipping\n",
                         label.c_str(), global.clockCaps, targetIdx);
        } else {
            auto stepClockSelect = [&](uint32_t newSelect, const char* what) -> bool {
                const unsigned acceptedBefore = notifyState.acceptedCount;

                bool wdone = false;
                ASFW::Async::AsyncStatus wstatus{};
                (void)io.WriteQuadBE(clockSelectAddr, newSelect,
                                     [&](ASFW::Async::AsyncStatus s) {
                                         wstatus = s;
                                         wdone = true;
                                     });
                if (!RunLoopUntil(wdone, 10.0) || wstatus != ASFW::Async::AsyncStatus::kSuccess) {
                    std::fprintf(stderr, "  %s: CLOCK_SELECT write (%s) failed (status=%s)\n",
                                 label.c_str(), what, ASFW::Async::ToString(wstatus));
                    return false;
                }

                // Pump the run loop in short slices until the accept
                // notification lands (or 2 s pass).
                bool sawAccepted = false;
                for (int i = 0; i < 20 && !sawAccepted; ++i) {
                    CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.1, true);
                    sawAccepted = notifyState.acceptedCount > acceptedBefore;
                }

                bool rdone = false;
                ASFW::Async::AsyncStatus rstatus{};
                uint32_t readback = 0;
                (void)io.ReadBlock(clockSelectAddr, 4,
                                   [&](ASFW::Async::AsyncStatus s,
                                       std::span<const uint8_t> payload) {
                                       rstatus = s;
                                       if (s == ASFW::Async::AsyncStatus::kSuccess &&
                                           payload.size() >= 4) {
                                           readback = FW::ReadBE32(payload.data());
                                       }
                                       rdone = true;
                                   });
                if (!RunLoopUntil(rdone, 10.0) || rstatus != ASFW::Async::AsyncStatus::kSuccess) {
                    std::fprintf(stderr, "  %s: CLOCK_SELECT read-back (%s) failed (status=%s)\n",
                                 label.c_str(), what, ASFW::Async::ToString(rstatus));
                    return false;
                }

                std::printf("  toggle-rate %s: wrote 0x%08x, NOTIFY_CLOCK_ACCEPTED=%s,"
                            " read-back 0x%08x (%s)\n",
                            what, newSelect, sawAccepted ? "yes" : "NO",
                            readback, readback == newSelect ? "match" : "MISMATCH");
                return sawAccepted && readback == newSelect;
            };

            const uint32_t targetSelect =
                (originalSelect & ~DICE::ClockSelect::kRateMask) |
                (targetIdx << DICE::ClockSelect::kRateShift);
            std::printf("  -- --toggle-rate: %u -> %u -> %u (rate idx) --\n", currentIdx,
                        targetIdx, currentIdx);
            const bool toStep = stepClockSelect(targetSelect, "target");
            // Restore unconditionally (the write may have taken effect even
            // if the notification or read-back check failed).
            const bool backStep = stepClockSelect(originalSelect, "restore");
            std::printf("  toggle-rate: %s\n",
                        (toStep && backStep) ? "PASS (notification path proven end-to-end)"
                                             : "FAIL (see lines above)");
        }
    }

    if (claimed && watchSeconds != 0) {
        std::printf("  watching for DICE notifications for %u s...\n", watchSeconds);
        for (unsigned i = 0; i < watchSeconds; ++i) {
            CFRunLoopRunInMode(kCFRunLoopDefaultMode, 1.0, false);
        }
        std::printf("  watch complete: %u notification(s) observed\n", notifyState.count);
    }

    if (claimed) {
        // Release before Unregister -- "M2-B output"'s deferred
        // unregister-while-hot note: the protocol needs that order.
        done = false;
        (void)io.CompareSwap64BE(ownerAddress, ownerValue, DICE::kOwnerNoOwner,
                                 [&](ASFW::Async::AsyncStatus status, uint64_t) {
                                     if (status != ASFW::Async::AsyncStatus::kSuccess) {
                                         std::fprintf(stderr,
                                                      "  %s: OWNER release failed (status=%s)\n",
                                                      label.c_str(), ASFW::Async::ToString(status));
                                     }
                                     done = true;
                                 });
        RunLoopUntil(done, 10.0);
    }

    bus.UnregisterInboundAddressSpace(space.handle);
    DICE::NotificationMailbox::ClearObserver(&notifyState);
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

    std::printf("legacydice -- DICE/TCAT control-plane probe\n");

    FireWireLibBusImpl bus;
    std::string error;
    if (!bus.Open(error)) {
        std::fprintf(stderr, "Open() failed: %s\n", error.c_str());
        return 1;
    }
    const FW::NodeId localNode = bus.GetLocalNodeID();
    std::printf("Open() ok. localNodeID=%u generation=%u\n",
                static_cast<unsigned>(localNode.value),
                static_cast<unsigned>(bus.GetGeneration().value));

    // Same reasoning as legacyscan's --settle: opening the local node's user
    // client provokes a bus reset, and remote node discovery needs the run
    // loop serviced to populate.
    if (opts.settleSeconds != 0) {
        std::printf("settling %u s for bus reset + node discovery to land...\n",
                    opts.settleSeconds);
        for (unsigned i = 0; i < opts.settleSeconds; ++i) {
            CFRunLoopRunInMode(kCFRunLoopDefaultMode, 1.0, false);
        }
    }

    const FW::Generation gen = bus.GetGeneration();
    const std::vector<uint8_t> nodes = bus.DiscoveredRemoteNodes();
    std::printf("generation=%u, %zu remote node(s) discovered on the bound bus\n", gen.value,
                nodes.size());
    if (nodes.empty()) {
        std::printf("no remote nodes found -- nothing to scan. Is a device attached?\n");
        bus.Close();
        return 0;
    }

    // Same ROMScanner wiring as legacyscan -- see that tool's main.cpp header
    // comment for why request.topology stays default and targetNodes comes
    // from DiscoveredRemoteNodes() instead of a TopologySnapshot walk.
    Discovery::SpeedPolicy speedPolicy;
    const Discovery::ROMScannerParams params;
    Discovery::ROMScanner scanner(bus, speedPolicy, params);

    Discovery::ROMScanRequest request;
    request.gen = gen;
    request.localNodeId = localNode.value;
    request.targetNodes = nodes;

    bool scanDone = false;
    std::vector<Discovery::ConfigROM> scannedRoms;
    const bool started = scanner.Start(
        request, [&](Discovery::Generation /*gen*/, std::vector<Discovery::ConfigROM> roms,
                     bool /*busy*/) {
            scannedRoms = std::move(roms);
            scanDone = true;
        });
    if (!started) {
        std::fprintf(stderr, "ROMScanner::Start() returned false\n");
        bus.Close();
        return 1;
    }
    if (!RunLoopUntil(scanDone, 30.0)) {
        std::fprintf(stderr, "scan TIMEOUT after 30s (%zu node(s) requested)\n", nodes.size());
        bus.Close();
        return 1;
    }
    std::printf("scan complete: %zu ROM(s) read\n", scannedRoms.size());

    Discovery::DeviceRegistry registry;
    Discovery::DeviceManager deviceManager;
    unsigned candidateCount = 0;

    for (const auto& rom : scannedRoms) {
        const Discovery::LinkPolicy link = speedPolicy.ForNode(static_cast<uint8_t>(rom.nodeId));
        const Discovery::DeviceRecord record = registry.UpsertFromROM(rom, link);
        const auto device = deviceManager.UpsertDevice(record, rom);

        if (!device) {
            std::printf("\n== node %u: DeviceManager rejected this ROM -- skipping ==\n",
                        rom.nodeId);
            continue;
        }
        if (!device->IsAudioCandidate()) {
            std::printf("\n== node %u: %s -- not an audio candidate, skipping DICE control ==\n",
                        rom.nodeId, std::string(device->GetModelName()).c_str());
            continue;
        }

        const std::string label =
            "node " + std::to_string(rom.nodeId) + " (" + std::string(device->GetModelName()) + ")";
        std::printf("\n== %s: GUID=0x%016llx vendor=%s -- running DICE control ==\n",
                    label.c_str(), static_cast<unsigned long long>(record.guid),
                    std::string(device->GetVendorName()).c_str());
        ++candidateCount;
        RunDiceControl(bus, registry, record.guid, label, opts.watchSeconds, opts.toggleRate);
    }

    if (candidateCount == 0) {
        std::printf("\nno audio-candidate device found -- nothing to control.\n");
    }

    bus.Close();
    return 0;
}
