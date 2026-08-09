// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 ASFireWire Project
//
// main.cpp -- tools/legacyscan: the M1 composition root for the legacy-macOS
// port (10.6 PPC / 10.15 x86_64). See ASFWDriver/Async/Legacy/BUILD_PLAN.md
// task E1.
//
// Wires FireWireLibBusImpl (the IOFireWireLib-backed IFireWireBus) +
// SpeedPolicy + ROMScanner + ConfigROMStore + DeviceRegistry + DeviceManager,
// and prints the full ROM/unit tree for every node discovered on the bus.
// ConfigROMParser and DeviceProfiles matching are NOT called directly here --
// both already run internally: ROMScanner returns fully-parsed ConfigROM
// objects (ROMScanSession/ROMScanSessionDetails call the parser before the
// completion callback fires), and DeviceRegistry::UpsertFromROM already
// queries DeviceProfiles::Audio::AudioProfileRegistry (vendor/model identity
// + audio profile) as part of building each DeviceRecord. This composition
// root's own job is just wiring the pieces and printing what they produce.
//
// Node discovery deliberately does NOT build a TopologySnapshot -- that
// machinery (SelfIDCapture/TopologyManager) is excluded from M1 by design
// (the legacy OS's own IOFireWireFamily kext already owns bus policy and
// topology; ASFW must not duplicate it -- see BUILD_PLAN.md's exclusion
// table and A2's IRM decision). Instead this reads the same "FireWire Node
// ID" registry property tools/legacybus_probe already uses for discovery
// (proven pattern, rounds 1-13 in Async/Legacy/README.md) to build an
// explicit ROMScanRequest::targetNodes list. A default-constructed
// Driver::TopologySnapshot{} is safe to pass alongside it: ROMScanSession
// only consults request.topology when targetNodes is empty, and separately
// filters out the local node either way (see ROMScanSession.cpp's Start()).

#include "../../ASFWDriver/Async/Legacy/FireWireLibBusImpl.hpp"
#include "../../ASFWDriver/ConfigROM/ROMScanner.hpp"
#include "../../ASFWDriver/ConfigROM/ConfigROMStore.hpp"
#include "../../ASFWDriver/Discovery/DeviceRegistry.hpp"
#include "../../ASFWDriver/Discovery/DeviceManager.hpp"
#include "../../ASFWDriver/Discovery/SpeedPolicy.hpp"

#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

using ASFW::Async::Legacy::FireWireLibBusImpl;
namespace FW = ASFW::FW;
namespace Discovery = ASFW::Discovery;

namespace {

struct Options {
    unsigned settleSeconds = 2;
};

void PrintUsage(const char* argv0) {
    std::printf(
        "usage: %s [options]\n"
        "\n"
        "Scans every FireWire node currently visible via the IOFireWireLib\n"
        "backend: reads and parses its Config ROM, runs DeviceProfiles\n"
        "matching, and prints the resulting device/unit tree.\n"
        "\n"
        "  --settle N   seconds to wait after Open() before scanning\n"
        "               (default 2 -- lets the open-triggered bus reset and\n"
        "               node-discovery matching notifications land, same\n"
        "               as tools/legacybus_probe's --settle).\n"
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
        } else {
            std::fprintf(stderr, "unrecognised argument: %s\n", arg.c_str());
            return false;
        }
    }
    return true;
}

// Same "FireWire Node ID" registry walk tools/legacybus_probe uses (see its
// main.cpp PrintAllFireWireDevices) -- collects node numbers instead of
// printing them. This needs no self-ID/topology tracking at all: the legacy
// OS's own kext already did that work; this just reads its published result.
std::vector<uint8_t> DiscoverNodesViaRegistry() {
    std::vector<uint8_t> nodes;
    CFMutableDictionaryRef matching = IOServiceMatching("IOFireWireDevice");
    if (matching == nullptr) {
        return nodes;
    }
    io_iterator_t iter = IO_OBJECT_NULL;
    if (IOServiceGetMatchingServices(kIOMasterPortDefault, matching, &iter) != KERN_SUCCESS) {
        return nodes;
    }
    io_service_t candidate = IO_OBJECT_NULL;
    while ((candidate = IOIteratorNext(iter)) != IO_OBJECT_NULL) {
        CFTypeRef prop = IORegistryEntryCreateCFProperty(candidate, CFSTR("FireWire Node ID"),
                                                          kCFAllocatorDefault, 0);
        if (prop != nullptr) {
            if (CFGetTypeID(prop) == CFNumberGetTypeID()) {
                SInt32 raw = 0;
                if (CFNumberGetValue(static_cast<CFNumberRef>(prop), kCFNumberSInt32Type, &raw)) {
                    nodes.push_back(static_cast<uint8_t>(static_cast<uint32_t>(raw) & 0x3Fu));
                }
            }
            CFRelease(prop);
        }
        IOObjectRelease(candidate);
    }
    IOObjectRelease(iter);
    return nodes;
}

// Same run-loop-pumping idiom as tools/legacybus_probe's RunLoopUntil:
// FireWireLibBusImpl's completions arrive on whichever CFRunLoop Open() was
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

const char* DeviceKindName(Discovery::DeviceKind kind) {
    switch (kind) {
        case Discovery::DeviceKind::AV_C:                return "AV_C";
        case Discovery::DeviceKind::TA_61883:             return "TA_61883";
        case Discovery::DeviceKind::VendorSpecificAudio:  return "VendorSpecificAudio";
        case Discovery::DeviceKind::Storage:              return "Storage";
        case Discovery::DeviceKind::Camera:               return "Camera";
        case Discovery::DeviceKind::Unknown:               return "Unknown";
    }
    return "Unknown";
}

void PrintRom(const Discovery::ConfigROM& rom) {
    std::printf("  GUID:      0x%016llx\n", static_cast<unsigned long long>(rom.bib.guid));
    std::printf("  BIB:       busInfoLength=%u crcLength=%u crc=0x%04x"
                " irmc=%d cmc=%d isc=%d bmc=%d pmc=%d maxRec=%u linkSpd=%u\n",
                rom.bib.busInfoLength, rom.bib.crcLength, rom.bib.crc, rom.bib.irmc,
                rom.bib.cmc, rom.bib.isc, rom.bib.bmc, rom.bib.pmc, rom.bib.maxRec,
                rom.bib.linkSpd);
    if (!rom.vendorName.empty() || !rom.modelName.empty()) {
        std::printf("  Text:      vendor=\"%s\" model=\"%s\"\n", rom.vendorName.c_str(),
                    rom.modelName.c_str());
    }
    std::printf("  Root dir:  %zu entries, %zu raw quadlet(s) captured\n",
                rom.rootDirMinimal.size(), rom.rawQuadlets.size());
    std::printf("  Unit dirs: %zu\n", rom.unitDirectories.size());
    for (size_t i = 0; i < rom.unitDirectories.size(); ++i) {
        const auto& u = rom.unitDirectories[i];
        std::printf("    [%zu] unitSpecId=0x%06x unitSwVersion=0x%06x", i, u.unitSpecId,
                    u.unitSwVersion);
        if (u.modelId) {
            std::printf(" modelId=0x%06x", *u.modelId);
        }
        if (u.modelName) {
            std::printf(" modelName=\"%s\"", u.modelName->c_str());
        }
        if (u.logicalUnitNumber) {
            std::printf(" lun=%u", *u.logicalUnitNumber);
        }
        std::printf("\n");
    }
}

void PrintDevice(const std::shared_ptr<Discovery::FWDevice>& device) {
    if (!device) {
        std::printf("  (DeviceManager::UpsertDevice returned null -- FWDevice::Create"
                    " rejected this ROM)\n");
        return;
    }
    std::printf("  Device:    vendor=0x%06x(%s) model=0x%06x(%s) kind=%s"
                " audioCandidate=%d amdtp=%d\n",
                device->GetVendorID(), std::string(device->GetVendorName()).c_str(),
                device->GetModelID(), std::string(device->GetModelName()).c_str(),
                DeviceKindName(device->GetKind()), device->IsAudioCandidate(),
                device->SupportsAMDTP());
    const auto& units = device->GetUnits();
    std::printf("  Units:     %zu\n", units.size());
    for (const auto& unit : units) {
        std::printf("    - specId=0x%06x swVersion=0x%06x model=0x%06x"
                    " vendor=\"%s\" product=\"%s\"",
                    unit->GetUnitSpecID(), unit->GetUnitSwVersion(), unit->GetModelID(),
                    std::string(unit->GetVendorName()).c_str(),
                    std::string(unit->GetProductName()).c_str());
        if (auto lun = unit->GetLUN()) {
            std::printf(" lun=%u", *lun);
        }
        std::printf("\n");
    }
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

    std::printf("legacyscan -- Config ROM + unit-directory + DeviceProfiles scan\n");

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

    // Opening the local node's user client provokes a bus reset, and remote
    // node discovery (the IOKit matching-notification watcher inside
    // FireWireLibBusImpl::Open) needs the run loop serviced to populate --
    // same reasoning as legacybus_probe's --settle.
    if (opts.settleSeconds != 0) {
        std::printf("settling %u s for bus reset + node discovery to land...\n",
                    opts.settleSeconds);
        for (unsigned i = 0; i < opts.settleSeconds; ++i) {
            CFRunLoopRunInMode(kCFRunLoopDefaultMode, 1.0, false);
        }
    }

    const FW::Generation gen = bus.GetGeneration();
    const std::vector<uint8_t> nodes = DiscoverNodesViaRegistry();
    std::printf("generation=%u, %zu IOFireWireDevice(s) in the registry\n", gen.value,
                nodes.size());
    if (nodes.empty()) {
        std::printf("no remote nodes found -- nothing to scan. Is a device attached?\n");
        bus.Close();
        return 0;
    }

    Discovery::SpeedPolicy speedPolicy;
    const Discovery::ROMScannerParams params; // defaults: doIRMCheck=false, see BUILD_PLAN.md B1
    Discovery::ROMScanner scanner(bus, speedPolicy, params);

    Discovery::ROMScanRequest request;
    request.gen = gen;
    request.localNodeId = localNode.value;
    request.targetNodes = nodes; // request.topology stays default -- see file header comment

    bool done = false;
    std::vector<Discovery::ConfigROM> scannedRoms;
    bool hadBusyNodes = false;
    const bool started = scanner.Start(
        request, [&](Discovery::Generation /*gen*/, std::vector<Discovery::ConfigROM> roms,
                     bool busy) {
            scannedRoms = std::move(roms);
            hadBusyNodes = busy;
            done = true;
        });
    if (!started) {
        std::fprintf(stderr, "ROMScanner::Start() returned false\n");
        bus.Close();
        return 1;
    }

    if (!RunLoopUntil(done, 30.0)) {
        std::fprintf(stderr, "scan TIMEOUT after 30s (%zu node(s) requested)\n", nodes.size());
        bus.Close();
        return 1;
    }

    std::printf("\nscan complete: %zu ROM(s) read%s\n", scannedRoms.size(),
                hadBusyNodes ? " (some nodes reported busy)" : "");

    Discovery::ConfigROMStore store;
    Discovery::DeviceRegistry registry;
    Discovery::DeviceManager deviceManager;

    for (const auto& rom : scannedRoms) {
        store.Insert(rom);

        std::printf("\n== node %u ==\n", rom.nodeId);
        PrintRom(rom);

        const Discovery::LinkPolicy link = speedPolicy.ForNode(static_cast<uint8_t>(rom.nodeId));
        const Discovery::DeviceRecord record = registry.UpsertFromROM(rom, link);
        const auto device = deviceManager.UpsertDevice(record, rom);
        PrintDevice(device);
    }

    const auto cached = store.Snapshot(gen);
    std::printf("\nConfigROMStore: %zu ROM(s) cached for generation %u\n", cached.size(),
                gen.value);

    bus.Close();
    return 0;
}
