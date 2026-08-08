// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 ASFireWire Project
//
// main.cpp -- runtime smoke test for FireWireLibBusImpl
// (ASFWDriver/Async/Legacy/), the IFireWireBus-over-IOFireWireLib backend
// for the legacy-macOS port.
//
// Unlike tools/dclprobe (which deliberately links nothing from ASFW), this
// program links the real ASFWDriver/Async/Legacy/FireWireLibBusImpl.cpp --
// it exercises the actual class the port will use, not a reimplementation.
// A clean compile only proved the API surface exists with the right
// signatures (see the README's "Compile-verified" section); this is the
// first thing that actually calls Open()/ReadBlock()/Lock() against real
// hardware and checks the answer.
//
// What it settles, if it works (see ASFWDriver/Async/Legacy/README.md's
// "verified vs. inferred" list):
//   1. The FWAddress.nodeID = 0xFFC0|node6 local-bus addressing convention
//      for a per-device session -- checked by reading a real node's Config
//      ROM Bus Info Block and comparing quadlet 1 against the fixed "1394"
//      magic every compliant node must return there.
//   2. Node discovery via the "FireWire Node ID" registry property --
//      checked implicitly: if --node resolves to a session at all (rather
//      than kHardwareError), the property read and node-number decode work.
//
// --test-lock is opt-in and, by construction, cannot corrupt device state:
// it reads the target quadlet first and then issues a compare-swap with
// compare == new, so even a "successful" swap changes nothing.

#include "../../ASFWDriver/Async/Legacy/FireWireLibBusImpl.hpp"

#include <CoreFoundation/CoreFoundation.h>

#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

using ASFW::Async::AsyncStatus;
using ASFW::Async::FWAddress;
using ASFW::Async::Legacy::FireWireLibBusImpl;
namespace FW = ASFW::FW;

namespace {

struct Options {
    int node = -1; // target node number (required)
    unsigned settleSeconds = 2;
    bool testLock = false;
    unsigned long lockAddressHi = 0xFFFFu;     // default: ROM header's addressHi
    unsigned long lockAddressLo = 0xF0000400u; // default: Bus Info Block quadlet 0
};

void PrintUsage(const char* argv0) {
    std::printf(
        "usage: %s [--node N] [options]\n"
        "\n"
        "  --node N              target node number (0-62) to read Config ROM\n"
        "                        from. Find it with `system_profiler\n"
        "                        SPFireWireDataType`, or just try 0/1/2 on a\n"
        "                        small bus. Omit it to only test Open() and\n"
        "                        the local-node session -- no remote device\n"
        "                        needed for that, but it doesn't exercise\n"
        "                        ReadBlock(), node discovery, or the\n"
        "                        FWAddress.nodeID convention.\n"
        "  --settle N            seconds to wait after Open() before testing\n"
        "                        (default 2 -- lets the open-triggered bus\n"
        "                        reset and node-discovery notifications land)\n"
        "  --test-lock           also issue a self-referential CompareSwap\n"
        "                        against --node. Safe by construction: reads\n"
        "                        the target quadlet first, then swaps with\n"
        "                        compare == new, so a \"successful\" swap\n"
        "                        changes nothing on the device either way.\n"
        "  --lock-hi 0xHHHH      address-hi for --test-lock (default 0xFFFF,\n"
        "                        the Config ROM address space)\n"
        "  --lock-lo 0xLLLLLLLL  address-lo for --test-lock (default\n"
        "                        0xF0000400, the Bus Info Block header --\n"
        "                        override this to target a real writable\n"
        "                        register instead, e.g. BANDWIDTH_AVAILABLE)\n"
        "  --help\n",
        argv0);
}

bool ParseULong(const char* text, unsigned long& out, int base) {
    if (text == nullptr || *text == '\0') {
        return false;
    }
    char* end = nullptr;
    out = std::strtoul(text, &end, base);
    return end != text && *end == '\0';
}

bool ParseArgs(int argc, char** argv, Options& opts, bool& wantHelp) {
    for (int i = 1; i < argc; ++i) {
        const std::string arg(argv[i]);
        const bool hasNext = (i + 1) < argc;
        unsigned long value = 0;

        if (arg == "--help" || arg == "-h") {
            wantHelp = true;
            return true;
        } else if (arg == "--node" && hasNext) {
            if (!ParseULong(argv[++i], value, 10)) return false;
            opts.node = static_cast<int>(value);
        } else if (arg == "--settle" && hasNext) {
            if (!ParseULong(argv[++i], value, 10)) return false;
            opts.settleSeconds = static_cast<unsigned>(value);
        } else if (arg == "--test-lock") {
            opts.testLock = true;
        } else if (arg == "--lock-hi" && hasNext) {
            if (!ParseULong(argv[++i], value, 16)) return false;
            opts.lockAddressHi = value;
        } else if (arg == "--lock-lo" && hasNext) {
            if (!ParseULong(argv[++i], value, 16)) return false;
            opts.lockAddressLo = value;
        } else {
            std::fprintf(stderr, "unrecognised argument: %s\n", arg.c_str());
            return false;
        }
    }
    return true;
}

// -- run-loop-driven async wait ---------------------------------------------
//
// FireWireLibBusImpl's completions arrive on the CFRunLoop Open() was called
// from (never invoked inline). Heap-allocated and captured by shared_ptr
// (not by reference) so a timed-out wait can never dangle: if the real
// completion lands after we've stopped polling, it just updates an object
// nobody's looking at anymore instead of writing through a freed stack frame.
struct WaitState {
    bool done = false;
    AsyncStatus status = AsyncStatus::kAborted;
    std::vector<uint8_t> payload;
};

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

void PrintHexLine(const std::string& label, const uint8_t* bytes, size_t length) {
    std::printf("  %-32s 0x", label.c_str());
    for (size_t i = 0; i < length; ++i) {
        std::printf("%02x", bytes[i]);
    }
    std::printf("\n");
}

/// Blocking ReadBlock -- fine for a one-shot CLI probe, never something the
/// real driver would do on a hot path.
std::shared_ptr<WaitState> BlockingRead(FireWireLibBusImpl& bus, FW::NodeId node,
                                        const FWAddress& addr, FW::FwSpeed speed,
                                        double timeoutSeconds) {
    auto wait = std::make_shared<WaitState>();
    bus.ReadBlock(bus.GetGeneration(), node, addr, 4, speed,
                 [wait](AsyncStatus status, std::span<const uint8_t> payload) {
                     wait->status = status;
                     wait->payload.assign(payload.begin(), payload.end());
                     wait->done = true;
                 });
    if (!RunLoopUntil(wait->done, timeoutSeconds)) {
        wait->status = AsyncStatus::kTimeout;
        wait->payload.clear();
    }
    return wait;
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
    std::printf("legacybus_probe -- runtime smoke test for FireWireLibBusImpl\n");

    FireWireLibBusImpl bus;
    std::string error;
    if (!bus.Open(error)) {
        std::fprintf(stderr, "Open() failed: %s\n", error.c_str());
        return 1;
    }
    std::printf("Open() ok. localNodeID=%u generation=%u\n",
                static_cast<unsigned>(bus.GetLocalNodeID().value),
                static_cast<unsigned>(bus.GetGeneration().value));

    // Opening the local node's user client provokes a bus reset, and remote
    // node discovery (the IOKit matching-notification watcher) needs the run
    // loop serviced to populate -- same reasoning as dclprobe's --settle.
    if (opts.settleSeconds != 0) {
        std::printf("settling %u s...\n", opts.settleSeconds);
        for (unsigned i = 0; i < opts.settleSeconds; ++i) {
            CFRunLoopRunInMode(kCFRunLoopDefaultMode, 1.0, false);
        }
        std::printf("generation after settle: %u\n",
                    static_cast<unsigned>(bus.GetGeneration().value));
    }

    if (opts.node < 0) {
        // No --node: this only proves Open() and the local-node session
        // work (dispatcher install, GetBusGeneration/GetLocalNodeIDWithGeneration
        // round-tripping through the run loop). It does NOT touch
        // ResolveRemoteSession, ReadBlock, or the FWAddress.nodeID
        // convention -- those need a real device and --node N.
        std::printf(
            "\nno --node given: local-node session only. This confirms Open()\n"
            "and the local device interface work, but not ReadBlock(), node\n"
            "discovery, or the FWAddress.nodeID convention -- rerun with\n"
            "--node N once a device is attached to test those.\n");
        bus.Close();
        return 0;
    }

    const FW::NodeId targetNode{static_cast<uint8_t>(opts.node)};
    const FW::FwSpeed speed = bus.GetSpeed(targetNode);
    std::printf("\n-- node %d --\n", opts.node);
    std::printf("  negotiated speed: %s\n", FW::SpeedName(speed));

    // -- Config ROM Bus Info Block ------------------------------------------
    //
    // CSR base for Config ROM is 0xFFFFF0000400 (IEEE 1212). Quadlet 1
    // (+4) is the fixed "1394" magic (0x31333934) on every compliant node --
    // the sharpest available signal that ReadBlock(), the FWAddress.nodeID
    // convention, and the generation guard are all correct end-to-end. See
    // CLAUDE.md's Config ROM subsystem section for the full quadlet layout.
    const FWAddress romHeaderAddr{FWAddress::AddressParts{.addressHi = 0xFFFF, .addressLo = 0xF0000400}};
    const FWAddress romMagicAddr{FWAddress::AddressParts{.addressHi = 0xFFFF, .addressLo = 0xF0000404}};

    bool readOk = true;
    bool magicMatched = false;

    auto headerWait = BlockingRead(bus, targetNode, romHeaderAddr, speed, 3.0);
    if (headerWait->status != AsyncStatus::kSuccess || headerWait->payload.size() != 4) {
        std::printf("  %-32s FAILED status=%s bytes=%zu\n", "quadlet 0 (length/CRC header)",
                    ASFW::Async::ToString(headerWait->status), headerWait->payload.size());
        readOk = false;
    } else {
        PrintHexLine("quadlet 0 (length/CRC header)", headerWait->payload.data(), 4);
    }

    auto magicWait = BlockingRead(bus, targetNode, romMagicAddr, speed, 3.0);
    if (magicWait->status != AsyncStatus::kSuccess || magicWait->payload.size() != 4) {
        std::printf("  %-32s FAILED status=%s bytes=%zu\n", "quadlet 1 (\"1394\" magic)",
                    ASFW::Async::ToString(magicWait->status), magicWait->payload.size());
        readOk = false;
    } else {
        PrintHexLine("quadlet 1 (\"1394\" magic)", magicWait->payload.data(), 4);
        const auto& p = magicWait->payload;
        magicMatched = (p[0] == 0x31 && p[1] == 0x33 && p[2] == 0x39 && p[3] == 0x34);
    }

    // -- optional: self-referential CompareSwap ------------------------------
    if (opts.testLock) {
        std::printf("\n-- --test-lock: self-referential CompareSwap --\n");
        const FWAddress lockAddr{FWAddress::AddressParts{
            .addressHi = static_cast<uint16_t>(opts.lockAddressHi),
            .addressLo = static_cast<uint32_t>(opts.lockAddressLo)}};

        auto preRead = BlockingRead(bus, targetNode, lockAddr, speed, 3.0);
        if (preRead->status != AsyncStatus::kSuccess || preRead->payload.size() != 4) {
            std::printf("  pre-read failed -- skipping lock test (status=%s)\n",
                        ASFW::Async::ToString(preRead->status));
        } else {
            PrintHexLine("current value", preRead->payload.data(), 4);

            std::array<uint8_t, 8> operand{};
            std::memcpy(operand.data(), preRead->payload.data(), 4);
            std::memcpy(operand.data() + 4, preRead->payload.data(), 4); // new == compare

            auto lockWait = std::make_shared<WaitState>();
            bus.Lock(bus.GetGeneration(), targetNode, lockAddr, FW::LockOp::kCompareSwap,
                    std::span<const uint8_t>{operand.data(), operand.size()}, 4, speed,
                    [lockWait](AsyncStatus status, std::span<const uint8_t> payload) {
                        lockWait->status = status;
                        lockWait->payload.assign(payload.begin(), payload.end());
                        lockWait->done = true;
                    });
            if (!RunLoopUntil(lockWait->done, 3.0)) {
                std::printf("  CompareSwap TIMEOUT\n");
            } else {
                std::printf("  CompareSwap status=%s\n", ASFW::Async::ToString(lockWait->status));
                if (lockWait->payload.size() == 4) {
                    PrintHexLine("returned old value", lockWait->payload.data(), 4);
                }
            }
        }
    }

    bus.Close();

    std::printf("\n-- verdict --\n");
    if (readOk && magicMatched) {
        std::printf(
            "  PASS: quadlet 1 matches the \"1394\" magic. ReadBlock(), the\n"
            "  FWAddress.nodeID=0xFFC0|node6 addressing convention, and node\n"
            "  discovery for node %d are all confirmed working end-to-end.\n",
            opts.node);
    } else if (readOk && !magicMatched) {
        std::printf(
            "  READ SUCCEEDED BUT MAGIC DID NOT MATCH: the transaction completed\n"
            "  (so the transport path works) but returned the wrong bytes --\n"
            "  suspect the FWAddress.nodeID convention (0xFFC0|node6) is wrong\n"
            "  for a per-device session, or --node doesn't name a real node.\n");
    } else {
        std::printf(
            "  FAIL: the read never completed successfully. If status is\n"
            "  kHardwareError, ResolveRemoteSession likely couldn't find node\n"
            "  %d at all -- double check --node against `system_profiler\n"
            "  SPFireWireDataType`, and that a device is actually attached.\n",
            opts.node);
    }

    return (readOk && magicMatched) ? 0 : 1;
}
