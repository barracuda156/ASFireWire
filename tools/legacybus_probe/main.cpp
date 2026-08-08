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
// first thing that actually calls Open() against real hardware.
//
// The DEFAULT test path is TrySynchronousRead(), below -- a minimal,
// standalone use of IOFireWireLib's *synchronous* Read(), bypassing
// FireWireLibBusImpl entirely. Historical reason: five rounds of testing
// against a real device hit a crash inside IOKit's own async-command
// completion dispatch, which round ten finally root-caused (our own
// wrong-bus failOnReset generation guaranteed kIOFireWireBusReset
// completions, and IOKit's *error*-completion dispatch mishandles those --
// CFRelease on the raw status) and round eleven confirmed fixed: async
// reads now complete clean. See ASFWDriver/Async/Legacy/README.md's
// "Runtime-verified" section for the full trail. The sync path remains the
// default because it settles the discovery/read questions with the fewest
// moving parts; FireWireLibBusImpl::ReadBlock()/Lock() are exercised
// opt-in via --test-async. IOKit's error-path bug itself is latent, not
// fixed -- a genuine bus reset racing a command can still land on it.
//
// What the default (synchronous) path settles, if it works (see
// ASFWDriver/Async/Legacy/README.md's "verified vs. inferred" list):
//   1. Node discovery via the "FireWire Node ID" registry property --
//      checked implicitly: if --node resolves to a session at all (rather
//      than a "no device" error), the property read and node-number decode
//      work.
//   2. The device-session open + synchronous read + generation plumbing,
//      end-to-end against real hardware.
// What it deliberately does NOT settle (learned after the first PASS,
// 2026-08-08): the FWAddress.nodeID = 0xFFC0|node6 convention. For a read
// created against a device service (the non-NULL `device` param), the
// kernel takes the target node from the IOFireWireDevice nub itself and
// IGNORES FWAddress.nodeID -- IOFWAsyncCommand::initAll sets
// fNodeID from device->getNodeIDGeneration() (IOFWAsyncCommand.cpp:105),
// and only the absolute path (`device == 0` -> isAbs,
// IOFireWireUserClient.cpp:2818) reads devAddress.nodeID
// (IOFWAsyncCommand.cpp:159). So on every per-device path the field is
// moot; it only matters if the backend ever issues absolute reads through
// the local-node session, which nothing exercises yet.
//
// --test-lock is opt-in (and requires --test-async) and, by construction,
// cannot corrupt device state: it reads the target quadlet first and then
// issues a compare-swap with compare == new, so even a "successful" swap
// changes nothing.

#include "../../ASFWDriver/Async/Legacy/FireWireLibBusImpl.hpp"

#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOCFPlugIn.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/firewire/IOFireWireLib.h>

#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

using ASFW::Async::AsyncStatus;
// Not `using ASFW::Async::FWAddress` -- IOFireWireLib.h (included below,
// unlike in FireWireLibBusImpl.cpp which never pulls it into this header
// directly) transitively defines its own *global* `FWAddress` typedef
// (IOFireWireFamilyCommon.h:384), and a using-declaration at this file's
// global scope would collide with it ("ambiguous", since both become
// visible as unqualified `FWAddress` in the same scope -- unlike
// FireWireLibBusImpl.cpp, where unqualified `FWAddress` lives inside
// `namespace ASFW::Async::Legacy` and lookup stops at the enclosing
// namespace's version before ever reaching the global one).
using AsfwFWAddress = ASFW::Async::FWAddress;
using ASFW::Async::Legacy::FireWireLibBusImpl;
namespace FW = ASFW::FW;

namespace {

struct Options {
    int node = -1; // target node number (required)
    unsigned settleSeconds = 2;
    bool testLock = false;
    bool testAsync = false;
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
        "  --settle N            seconds to wait after FireWireLibBusImpl::Open()\n"
        "                        before the --test-async tests (default 2 -- lets\n"
        "                        the open-triggered bus reset and node-discovery\n"
        "                        notifications land). The synchronous test runs\n"
        "                        BEFORE Open() and is not affected.\n"
        "  --test-async          also exercise FireWireLibBusImpl's async\n"
        "                        ReadBlock()/Lock() (the CreateReadCommand/\n"
        "                        callback path). Confirmed working end-to-end\n"
        "                        (round 11) after the wrong-bus-generation\n"
        "                        trigger was fixed; still off by default to keep\n"
        "                        the primary test minimal. IOKit's own\n"
        "                        error-completion dispatch bug remains latent (a\n"
        "                        real bus reset racing a command can still hit\n"
        "                        it) -- see the Async/Legacy README's\n"
        "                        \"Runtime-verified\" section, rounds 1-11.\n"
        "  --test-lock           also issue a self-referential CompareSwap\n"
        "                        against --node, via FireWireLibBusImpl::Lock()\n"
        "                        (only runs if --test-async is also given -- Lock()\n"
        "                        shares the same command/completion machinery as\n"
        "                        ReadBlock()). Safe by construction: reads the\n"
        "                        target quadlet first, then swaps with compare ==\n"
        "                        new, so a \"successful\" swap changes nothing.\n"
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
        } else if (arg == "--test-async") {
            opts.testAsync = true;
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

/// Bypasses FireWireLibBusImpl entirely: opens a throwaway device interface
/// directly against the target node's IOFireWireDevice and issues
/// IOFireWireLib's *synchronous* Read() -- a completely different code path
/// from CreateReadCommand/Submit/the completion callback, which is where
/// the async crash lives (see Async/Legacy/README.md's "Runtime-verified"
/// section). Diagnostic only: this settles whether the
/// FWAddress.nodeID=0xFFC0|node6 addressing convention is correct
/// independently of whatever is wrong with the async completion machinery.
/// Mirrors the exact open sequence already proven safe by
/// FireWireLibBusImpl::NodeSession::Open() (IOCreatePlugInInterfaceForService
/// + QueryInterface v6 + Open()) -- session/device opening has never been
/// where any of the five crashes so far happened, only the async read.
///
/// Fully self-contained: fetches its own bus generation from the target
/// device's interface (GetBusGeneration, v4+ -- IOFireWireLib.h:1610), so it
/// takes no state from FireWireLibBusImpl and MUST be called before
/// FireWireLibBusImpl::Open() in this process. The backend's matching
/// notification arm-drain (DeviceAddedThunk) exclusively opens every
/// IOFireWireDevice already in the registry and holds those sessions until
/// bus.Close() -- any later, separate open of the same node from this
/// function is then correctly rejected with kIOReturnExclusiveAccess
/// (0xe00002c5). See main() for the full ordering rationale.
bool TrySynchronousRead(uint8_t node6, uint16_t addressHi,
                        uint32_t addressLo, std::array<uint8_t, 4>& outBytes,
                        std::string& error) {
    CFMutableDictionaryRef matching = IOServiceMatching("IOFireWireDevice");
    if (matching == nullptr) {
        error = "IOServiceMatching(IOFireWireDevice) returned null";
        return false;
    }
    io_iterator_t iter = IO_OBJECT_NULL;
    if (IOServiceGetMatchingServices(kIOMasterPortDefault, matching, &iter) != KERN_SUCCESS) {
        error = "IOServiceGetMatchingServices failed";
        return false;
    }

    io_service_t found = IO_OBJECT_NULL;
    io_service_t candidate = IO_OBJECT_NULL;
    while ((candidate = IOIteratorNext(iter)) != IO_OBJECT_NULL) {
        CFTypeRef prop = IORegistryEntryCreateCFProperty(candidate, CFSTR("FireWire Node ID"),
                                                          kCFAllocatorDefault, 0);
        bool matched = false;
        if (prop != nullptr) {
            if (CFGetTypeID(prop) == CFNumberGetTypeID()) {
                SInt32 raw = 0;
                if (CFNumberGetValue(static_cast<CFNumberRef>(prop), kCFNumberSInt32Type, &raw)) {
                    matched = (static_cast<uint8_t>(static_cast<uint32_t>(raw) & 0x3Fu) == node6);
                }
            }
            CFRelease(prop);
        }
        if (matched) {
            found = candidate;
            break;
        }
        IOObjectRelease(candidate);
    }
    IOObjectRelease(iter);
    if (found == IO_OBJECT_NULL) {
        error = "no IOFireWireDevice with that node number";
        return false;
    }

    IOCFPlugInInterface** plugin = nullptr;
    SInt32 score = 0;
    const kern_return_t kr = IOCreatePlugInInterfaceForService(
        found, kIOFireWireLibTypeID, kIOCFPlugInInterfaceID, &plugin, &score);
    if (kr != KERN_SUCCESS || plugin == nullptr) {
        IOObjectRelease(found);
        error = "IOCreatePlugInInterfaceForService failed";
        return false;
    }

    IOFireWireLibDeviceRef device = nullptr;
    const HRESULT hr = (*plugin)->QueryInterface(
        plugin, CFUUIDGetUUIDBytes(kIOFireWireDeviceInterfaceID_v6),
        reinterpret_cast<LPVOID*>(&device));
    IODestroyPlugInInterface(plugin);
    if (hr != S_OK || device == nullptr) {
        IOObjectRelease(found);
        error = "QueryInterface(kIOFireWireDeviceInterfaceID_v6) failed";
        return false;
    }

    const IOReturn openRet = (*device)->Open(device);
    if (openRet != kIOReturnSuccess) {
        (*device)->Release(device);
        IOObjectRelease(found);
        char buf[128];
        std::snprintf(buf, sizeof(buf), "device Open() failed (0x%08x)", openRet);
        error = buf;
        return false;
    }

    // Generation from the target device's own interface, not from
    // FireWireLibBusImpl -- besides keeping this function callable before
    // the backend exists (see the header comment), on a Mac with more than
    // one FireWire controller this guarantees the generation belongs to the
    // same bus as the target device, rather than to whichever
    // IOFireWireLocalNode the backend happened to bind first.
    UInt32 generation = 0;
    const IOReturn genRet = (*device)->GetBusGeneration(device, &generation);
    if (genRet != kIOReturnSuccess) {
        (*device)->Close(device);
        (*device)->Release(device);
        IOObjectRelease(found);
        char buf[128];
        std::snprintf(buf, sizeof(buf), "GetBusGeneration failed (0x%08x)", genRet);
        error = buf;
        return false;
    }

    ::FWAddress addr{};
    addr.nodeID = static_cast<UInt16>(0xFFC0u | (node6 & 0x3Fu));
    addr.addressHi = addressHi;
    addr.addressLo = addressLo;

    UInt32 size = 4;
    const IOReturn readRet =
        (*device)->Read(device, found, &addr, outBytes.data(), &size, /*failOnReset=*/true,
                        generation);

    (*device)->Close(device);
    (*device)->Release(device);
    IOObjectRelease(found);

    if (readRet != kIOReturnSuccess) {
        char buf[128];
        std::snprintf(buf, sizeof(buf), "synchronous Read() failed (0x%08x)", readRet);
        error = buf;
        return false;
    }
    if (size != 4) {
        char buf[64];
        std::snprintf(buf, sizeof(buf), "short read: %u bytes", static_cast<unsigned>(size));
        error = buf;
        return false;
    }
    return true;
}

/// Failure diagnostic: list every IOFireWireDevice currently in the registry
/// with its "FireWire Node ID" property. Node numbers move across bus resets
/// (root election renumbers the whole bus -- the Weiss was node 1 in one
/// session and can be node 0 after a reboot), so when --node misses or a
/// read fails this shows where the devices actually are without another
/// ioreg/system_profiler round trip.
void PrintAllFireWireDevices() {
    CFMutableDictionaryRef matching = IOServiceMatching("IOFireWireDevice");
    if (matching == nullptr) {
        return;
    }
    io_iterator_t iter = IO_OBJECT_NULL;
    if (IOServiceGetMatchingServices(kIOMasterPortDefault, matching, &iter) != KERN_SUCCESS) {
        return;
    }
    io_service_t candidate = IO_OBJECT_NULL;
    bool any = false;
    while ((candidate = IOIteratorNext(iter)) != IO_OBJECT_NULL) {
        io_name_t name = {};
        IORegistryEntryGetName(candidate, name);
        SInt32 raw = 0;
        bool haveNode = false;
        CFTypeRef prop = IORegistryEntryCreateCFProperty(candidate, CFSTR("FireWire Node ID"),
                                                          kCFAllocatorDefault, 0);
        if (prop != nullptr) {
            if (CFGetTypeID(prop) == CFNumberGetTypeID()) {
                haveNode = CFNumberGetValue(static_cast<CFNumberRef>(prop), kCFNumberSInt32Type,
                                            &raw);
            }
            CFRelease(prop);
        }
        if (haveNode) {
            std::printf("    %s: FireWire Node ID=0x%04x -> node %u\n", name,
                        static_cast<unsigned>(static_cast<uint32_t>(raw) & 0xFFFFu),
                        static_cast<unsigned>(static_cast<uint32_t>(raw) & 0x3Fu));
        } else {
            std::printf("    %s: (no \"FireWire Node ID\" property)\n", name);
        }
        any = true;
        IOObjectRelease(candidate);
    }
    IOObjectRelease(iter);
    if (!any) {
        std::printf("    (none -- no IOFireWireDevice in the registry at all)\n");
    }
}

/// Blocking ReadBlock -- fine for a one-shot CLI probe, never something the
/// real driver would do on a hot path.
std::shared_ptr<WaitState> BlockingRead(FireWireLibBusImpl& bus, FW::NodeId node,
                                        const AsfwFWAddress& addr, FW::FwSpeed speed,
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

    // -- synchronous Read() FIRST, before FireWireLibBusImpl exists ----------
    //
    // The order is load-bearing. FireWireLibBusImpl::Open() arms its
    // IOFireWireDevice matching notification and immediately drains the
    // initial iterator (DeviceAddedThunk), which eagerly opens a
    // NodeSession -- an exclusive device Open() -- on EVERY IOFireWireDevice
    // already in the registry, and holds those sessions until bus.Close() at
    // the very end of main(). Any later, separate open of the same node in
    // this process is then correctly rejected with kIOReturnExclusiveAccess
    // (0xe00002c5). Round 6 deferred bus.GetSpeed() for exactly this reason
    // but missed this second, implicit open; round 7 then misread the
    // resulting deterministic failure as an external (vendor-kext) exclusive
    // hold -- and the backend's own "successful" open moments later was in
    // fact a cache hit on the very session the arm-drain had opened, not a
    // second open. Running the sync test before the backend exists at all is
    // the only ordering with zero self-collisions: if Open() still fails
    // exclusive here, the holder really is external.
    //
    // CSR base for Config ROM is 0xFFFFF0000400 (IEEE 1212). Quadlet 1 (+4)
    // is the fixed "1394" magic (0x31333934) on every compliant node -- the
    // sharpest available signal that the FWAddress.nodeID convention and
    // node discovery are correct end-to-end. See CLAUDE.md's Config ROM
    // subsystem section for the full quadlet layout.
    bool syncReadOk = true;
    bool syncMagicMatched = false;
    if (opts.node >= 0) {
        std::printf("\n-- node %d: synchronous Read() (no FireWireLibBusImpl yet) --\n", opts.node);
        std::array<uint8_t, 4> headerBytes{};
        std::string syncError;
        if (!TrySynchronousRead(static_cast<uint8_t>(opts.node), 0xFFFF, 0xF0000400, headerBytes,
                                syncError)) {
            std::printf("  %-32s FAILED: %s\n", "quadlet 0 (length/CRC header)", syncError.c_str());
            syncReadOk = false;
        } else {
            PrintHexLine("quadlet 0 (length/CRC header)", headerBytes.data(), 4);
        }

        std::array<uint8_t, 4> magicBytes{};
        if (!TrySynchronousRead(static_cast<uint8_t>(opts.node), 0xFFFF, 0xF0000404, magicBytes,
                                syncError)) {
            std::printf("  %-32s FAILED: %s\n", "quadlet 1 (\"1394\" magic)", syncError.c_str());
            syncReadOk = false;
        } else {
            PrintHexLine("quadlet 1 (\"1394\" magic)", magicBytes.data(), 4);
            syncMagicMatched = (magicBytes[0] == 0x31 && magicBytes[1] == 0x33 &&
                                magicBytes[2] == 0x39 && magicBytes[3] == 0x34);
        }

        if (!syncReadOk) {
            std::printf("  IOFireWireDevice entries currently in the registry:\n");
            PrintAllFireWireDevices();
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

    // The synchronous test already ran, before bus.Open() -- see the top of
    // main(). speed is resolved only inside --test-async: bus.GetSpeed()
    // opens the node's device exclusively via ResolveRemoteSession (the
    // round-6 collision), harmless now that nothing else in this process
    // opens that device afterwards.
    FW::FwSpeed speed = FW::FwSpeed::S100;

    bool readOk = true;
    bool magicMatched = false;

    // -- optional: FireWireLibBusImpl's async ReadBlock()/Lock() -------------
    //
    // Off by default -- see --test-async in --help. Confirmed working since
    // round eleven; IOKit's error-completion bug remains latent (see the
    // file header comment).
    if (opts.testAsync) {
    speed = bus.GetSpeed(targetNode);
    std::printf("\n-- --test-async: FireWireLibBusImpl::ReadBlock() (negotiated speed: %s) --\n",
               FW::SpeedName(speed));
    const AsfwFWAddress romHeaderAddr{AsfwFWAddress::AddressParts{.addressHi = 0xFFFF, .addressLo = 0xF0000400}};
    const AsfwFWAddress romMagicAddr{AsfwFWAddress::AddressParts{.addressHi = 0xFFFF, .addressLo = 0xF0000404}};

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
    } // opts.testAsync (ReadBlock)

    // -- optional: self-referential CompareSwap (also async -- see above) ----
    if (opts.testAsync && opts.testLock) {
        std::printf("\n-- --test-lock: self-referential CompareSwap --\n");
        const AsfwFWAddress lockAddr{AsfwFWAddress::AddressParts{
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

    std::printf("\n-- verdict (synchronous Read(), the primary test) --\n");
    if (syncReadOk && syncMagicMatched) {
        std::printf(
            "  PASS: quadlet 1 matches the \"1394\" magic. Node discovery via\n"
            "  the \"FireWire Node ID\" property, the device-session open, and\n"
            "  the synchronous Read()/generation plumbing are confirmed working\n"
            "  end-to-end for node %d against real hardware.\n"
            "  NOTE: this does NOT validate FWAddress.nodeID -- per-device\n"
            "  reads are routed by the IOFireWireDevice nub and the kernel\n"
            "  ignores that field (IOFWAsyncCommand.cpp:105; only the absolute\n"
            "  device==NULL path at :159 consumes it). See main.cpp's header\n"
            "  comment.\n",
            opts.node);
    } else if (syncReadOk && !syncMagicMatched) {
        std::printf(
            "  READ SUCCEEDED BUT MAGIC DID NOT MATCH: the transaction completed\n"
            "  (so the transport path works) but returned the wrong bytes --\n"
            "  suspect addressHi/addressLo or a noncompliant device ROM. It\n"
            "  cannot be FWAddress.nodeID: the kernel ignores that field on\n"
            "  per-device reads (see main.cpp's header comment).\n");
    } else {
        std::printf(
            "  FAIL: the synchronous read never succeeded. Double check --node\n"
            "  against `system_profiler SPFireWireDataType`, and that a device\n"
            "  is actually attached.\n");
    }

    if (opts.testAsync) {
        std::printf("\n-- --test-async verdict (FireWireLibBusImpl::ReadBlock()) --\n");
        if (readOk && magicMatched) {
            std::printf("  PASS: async ReadBlock() also confirmed working end-to-end.\n");
        } else if (readOk && !magicMatched) {
            std::printf("  Async read succeeded but the magic did not match.\n");
        } else {
            std::printf(
                "  Async read did not complete successfully. The thunk prints the\n"
                "  raw completionStatus on any non-success -- 0xE0008020 is\n"
                "  kIOFireWireBusReset (generation mismatch; a bus reset likely\n"
                "  raced the command). If the process crashed instead of reaching\n"
                "  this line, that is IOKit's latent error-completion bug -- see\n"
                "  Async/Legacy/README.md's \"Runtime-verified\" rounds 1-11.\n");
        }
    } else {
        std::printf(
            "\n(--test-async not given: FireWireLibBusImpl::ReadBlock()/Lock() were\n"
            "not exercised. Pass --test-async to also try the path with the open\n"
            "crash, once the synchronous result above is in hand.)\n");
    }

    return (syncReadOk && syncMagicMatched) ? 0 : 1;
}
