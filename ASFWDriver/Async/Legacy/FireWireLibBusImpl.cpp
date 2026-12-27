// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 ASFireWire Project
//
// FireWireLibBusImpl.cpp -- IFireWireBus over IOFireWireLib, for the
// legacy-macOS port. See README.md in this directory for the design and an
// explicit list of what's verified vs. inferred from the vendored header.
//
// No ObjC, no blocks, no libdispatch -- same constraints as tools/dclprobe,
// which already validated the device-open / dispatcher-install / command
// idioms used here against real 10.6 and 10.15 SDKs.

#include "FireWireLibBusImpl.hpp"

#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOCFPlugIn.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/firewire/IOFireWireLib.h>
#include <mach/mach_time.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <set>
#include <unordered_map>
#include <vector>

namespace ASFW::Async::Legacy {

namespace {

// ---------------------------------------------------------------- addressing
//
// Local-bus nodeID convention already established in ASFW's OHCI path
// (Controller/ControllerTypes.hpp:49, Protocols/SBP2/SBP2WireFormats.hpp:220-225):
// bus = 0x3FF ("local bus", IEEE 1212 CSR convention), node = low 6 bits.
constexpr uint16_t kLocalBusPrefix = 0xFFC0u;

[[nodiscard]] uint16_t LocalBusNodeID(FW::NodeId node) noexcept {
    return static_cast<uint16_t>(kLocalBusPrefix | (node.value & 0x3Fu));
}

// Explicit field-by-field copy rather than a reinterpret_cast across the ABI
// boundary. ASFW's FWAddress is documented as layout-compatible with Apple's
// (AsyncTypes.hpp:150-162), but a plain assignment costs nothing and doesn't
// depend on that holding bit-for-bit.
[[nodiscard]] ::FWAddress ToAppleAddress(const FWAddress& addr, FW::NodeId node) noexcept {
    ::FWAddress out{};
    out.nodeID = LocalBusNodeID(node);
    out.addressHi = addr.addressHi;
    out.addressLo = addr.addressLo;
    return out;
}

[[nodiscard]] AsyncStatus MapCompletionStatus(IOReturn status) noexcept {
    switch (status) {
    case kIOReturnSuccess:
        return AsyncStatus::kSuccess;
    case kIOReturnTimeout:
        return AsyncStatus::kTimeout;
    case kIOReturnAborted:
        return AsyncStatus::kAborted;
    default:
        return AsyncStatus::kHardwareError;
    }
}

// ------------------------------------------------------------- CF/IOKit glue
//
// Registry property the kext sets on every IOFireWireDevice it publishes --
// full 16-bit nodeID including bus bits (IOFireWireFamily.kmodproj/
// IOFireWireDevice.cpp:686, "fNodeID = info->fAddr.nodeID"). Kext-internal
// implementation detail, not a public constant -- see README's "verified vs.
// inferred" list.
// Not constexpr: CFSTR()'s __builtin___CFStringMakeConstantString isn't
// treated as a constant expression by every toolchain (MacPorts clang 17
// rejected it here; Xcode's own clang has historically been more lenient).
// A plain runtime-initialized const is portable and just as immutable in
// practice for a namespace-scope value used only as a lookup key.
const CFStringRef kNodeIDPropertyName = CFSTR("FireWire Node ID");

[[nodiscard]] bool ReadNodeNumber(io_service_t service, uint8_t& outNode6) {
    CFTypeRef prop = IORegistryEntryCreateCFProperty(service, kNodeIDPropertyName,
                                                      kCFAllocatorDefault, 0);
    if (prop == nullptr) {
        return false;
    }
    bool ok = false;
    if (CFGetTypeID(prop) == CFNumberGetTypeID()) {
        SInt32 raw = 0;
        if (CFNumberGetValue(static_cast<CFNumberRef>(prop), kCFNumberSInt32Type, &raw)) {
            const uint8_t node6 = static_cast<uint8_t>(static_cast<uint32_t>(raw) & 0x3Fu);
            // 63 is the broadcast address -- never a real device. It shows up
            // here when the device is SUSPENDED/REMOVED: on bus suspend the
            // kext stamps the node property kFWBadNodeID (0xffff)
            // (IOFireWireDevice.cpp:679-686, setNodeROM), and 0xffff & 0x3F
            // == 63. Report "no readable node number" so callers treat the
            // device as absent instead of targeting a zombie: commands
            // against a suspended device error-complete in-kernel, and
            // IOFireWireLib's error dispatch has the known latent
            // CFRelease-on-status crash (probe round ten; M2-E round three
            // part 2 hit it via exactly this marker misread as node 63).
            if (node6 == 63u) {
                CFRelease(prop);
                return false;
            }
            outNode6 = node6;
            ok = true;
        }
    }
    CFRelease(prop);
    return ok;
}

const CFStringRef kGuidPropertyName = CFSTR("GUID");
const CFStringRef kUnitSpecIdPropertyName = CFSTR("Unit_Spec_ID");
const CFStringRef kUnitSwVersionPropertyName = CFSTR("Unit_SW_Version");

constexpr uint32_t kSbp2UnitSpecId = 0x00609Eu;
constexpr uint32_t kSbp2UnitSwVersion = 0x010483u;

[[nodiscard]] bool ReadNumberProperty(io_registry_entry_t entry, CFStringRef name,
                                      CFNumberType type, void* out) {
    CFTypeRef prop = IORegistryEntryCreateCFProperty(entry, name, kCFAllocatorDefault, 0);
    if (prop == nullptr) {
        return false;
    }
    const bool ok = CFGetTypeID(prop) == CFNumberGetTypeID() &&
                    CFNumberGetValue(static_cast<CFNumberRef>(prop), type, out);
    CFRelease(prop);
    return ok;
}

[[nodiscard]] bool ReadGuid(io_service_t device, uint64_t& outGuid) {
    SInt64 raw = 0;
    if (!ReadNumberProperty(device, kGuidPropertyName, kCFNumberSInt64Type, &raw)) {
        return false;
    }
    outGuid = static_cast<uint64_t>(raw);
    return true;
}

[[nodiscard]] bool CarriesSbp2Unit(io_service_t device) {
    io_iterator_t iter = IO_OBJECT_NULL;
    if (IORegistryEntryGetChildIterator(device, kIOServicePlane, &iter) != KERN_SUCCESS) {
        return false;
    }
    bool found = false;
    io_registry_entry_t child = IO_OBJECT_NULL;
    while (!found && (child = IOIteratorNext(iter)) != IO_OBJECT_NULL) {
        SInt32 spec = 0;
        SInt32 version = 0;
        if (IOObjectConformsTo(child, "IOFireWireUnit") &&
            ReadNumberProperty(child, kUnitSpecIdPropertyName, kCFNumberSInt32Type, &spec) &&
            ReadNumberProperty(child, kUnitSwVersionPropertyName, kCFNumberSInt32Type,
                               &version)) {
            found = (static_cast<uint32_t>(spec) & 0xFFFFFFu) == kSbp2UnitSpecId &&
                    (static_cast<uint32_t>(version) & 0xFFFFFFu) == kSbp2UnitSwVersion;
        }
        IOObjectRelease(child);
    }
    IOObjectRelease(iter);
    return found;
}

/// IOService-plane parent of a FireWire node service. Both IOFireWireLocalNode
/// and every IOFireWireDevice attach directly to their bus's
/// IOFireWireController (IOFireWireFamily.kmodproj/IOFireWireController.cpp:
/// 1133 `localNode->attach(this)`, 3128 `newDevice->attach(this)`), so "same
/// immediate parent" identifies "same physical bus/controller" without
/// assuming any registry class name. Caller releases the returned service.
[[nodiscard]] io_service_t CopyServiceParent(io_service_t service) {
    io_service_t parent = IO_OBJECT_NULL;
    if (IORegistryEntryGetParentEntry(service, kIOServicePlane, &parent) != KERN_SUCCESS) {
        return IO_OBJECT_NULL;
    }
    return parent;
}

} // namespace

// ---------------------------------------------------------------- NodeSession

/// One IOFireWireLibDeviceRef bound to one IOKit service -- either the local
/// node (IOFireWireLocalNode) or one remote node's IOFireWireDevice. See
/// README's "Why one device interface per node".
struct NodeSession {
    io_service_t service{IO_OBJECT_NULL};
    IOCFPlugInInterface** plugin{nullptr};
    IOFireWireLibDeviceRef device{nullptr};
    bool opened{false};

    NodeSession() = default;
    NodeSession(const NodeSession&) = delete;
    NodeSession& operator=(const NodeSession&) = delete;
    NodeSession(NodeSession&& other) noexcept { *this = std::move(other); }
    NodeSession& operator=(NodeSession&& other) noexcept {
        if (this != &other) {
            Close();
            service = other.service;
            plugin = other.plugin;
            device = other.device;
            opened = other.opened;
            other.service = IO_OBJECT_NULL;
            other.plugin = nullptr;
            other.device = nullptr;
            other.opened = false;
        }
        return *this;
    }
    ~NodeSession() { Close(); }

    [[nodiscard]] bool Open(io_service_t inService, CFRunLoopRef runLoop, std::string& error) {
        Close();
        service = inService;
        IOObjectRetain(service);

        SInt32 score = 0;
        const kern_return_t kr = IOCreatePlugInInterfaceForService(
            service, kIOFireWireLibTypeID, kIOCFPlugInInterfaceID, &plugin, &score);
        if (kr != KERN_SUCCESS || plugin == nullptr) {
            char buf[128];
            std::snprintf(buf, sizeof(buf),
                          "IOCreatePlugInInterfaceForService failed (0x%08x)", kr);
            error = buf;
            Close();
            return false;
        }

        // v6 is the earliest interface with the async command creation calls
        // this backend needs and is present on both legacy targets -- same
        // choice tools/dclprobe made, validated on-device.
        const HRESULT hr = (*plugin)->QueryInterface(
            plugin, CFUUIDGetUUIDBytes(kIOFireWireDeviceInterfaceID_v6),
            reinterpret_cast<LPVOID*>(&device));
        if (hr != S_OK || device == nullptr) {
            error = "QueryInterface(kIOFireWireDeviceInterfaceID_v6) failed";
            Close();
            return false;
        }

        const IOReturn ret = (*device)->Open(device);
        if (ret != kIOReturnSuccess) {
            char buf[128];
            std::snprintf(buf, sizeof(buf), "device Open() failed (0x%08x)", ret);
            error = buf;
            Close();
            return false;
        }
        opened = true;

        (*device)->AddCallbackDispatcherToRunLoop(device, runLoop);
        // AddCallbackDispatcherToRunLoop only installs the run loop event
        // source ("must be called before callback notifications... can
        // function", IOFireWireLib.h:835-842) -- it does not itself turn
        // notifications on. NotificationIsOn's doc (IOFireWireLib.h:827)
        // makes the scope explicit: "callback notifications for this
        // interface", i.e. every callback registered against this device
        // interface, including CreateReadCommand/CreateWriteCommand/
        // CreateCompareSwapCommand completions -- not just bus-reset or
        // isoch-specific notifications. Skipping this crashed inside
        // IOKit's own completion dispatch (IODispatchCalloutFromCFMessage)
        // on a real device on first real-hardware testing, before our
        // callback was ever reached.
        if (!(*device)->TurnOnNotification(device)) {
            error = "TurnOnNotification failed -- command completions would go unnoticed";
            Close();
            return false;
        }
        return true;
    }

    /// The generation of THIS session's own bus. On a multi-controller Mac
    /// the local node (whichever controller Open() happened to bind) and a
    /// remote device can sit on different buses whose generation counters
    /// drift independently -- a failOnReset command submitted with the
    /// wrong bus's generation completes kIOFireWireBusReset (0xE0008020,
    /// IOFireWireFamilyCommon.h: kIOFireWireResponseBase 0xE0008010 +
    /// kFWResponseBusResetError 16) without ever touching the wire. Returns
    /// `fallback` unchanged on error.
    [[nodiscard]] UInt32 BusGeneration(UInt32 fallback) const {
        UInt32 generation = fallback;
        if (device != nullptr) {
            (*device)->GetBusGeneration(device, &generation);
        }
        return generation;
    }

    void Close() {
        if (device != nullptr) {
            if (opened) {
                (*device)->Close(device);
                opened = false;
            }
            (*device)->Release(device);
            device = nullptr;
        }
        if (plugin != nullptr) {
            IODestroyPlugInInterface(plugin);
            plugin = nullptr;
        }
        if (service != IO_OBJECT_NULL) {
            IOObjectRelease(service);
            service = IO_OBJECT_NULL;
        }
    }
};

/// One IOFireWireDevice on the bound bus. Tracked from its first-match
/// notification until it terminates, never opened by that tracking: the
/// exclusive session exists only between AcquireDeviceSession() and
/// ReleaseDeviceSession() (or removal). Ops on a device without a session
/// use absolute addressing on the local session.
struct RemoteDevice {
    explicit RemoteDevice(io_service_t inService) : service(inService) {
        IOObjectRetain(service);
        hasGuid = ReadGuid(service, guid);
    }
    ~RemoteDevice() {
        session.reset();
        IOObjectRelease(service);
    }
    RemoteDevice(const RemoteDevice&) = delete;
    RemoteDevice& operator=(const RemoteDevice&) = delete;

    io_service_t service{IO_OBJECT_NULL};
    uint64_t guid{0};
    bool hasGuid{false};
    std::unique_ptr<NodeSession> session;
};

// ------------------------------------------------------- inbound address space

namespace {

/// One published pseudo address space (IInboundAddressSpacePort). Owned by
/// Impl's `inboundSpaces` map; its address is the write thunk's refCon, so it
/// must stay put until the space is torn down (unique_ptr in the map, never
/// moved out except to destroy).
struct InboundSpace {
    IOFireWireLibPseudoAddressSpaceRef ref{nullptr};
    uint64_t base48{0}; // kernel-chosen base, addressHi:addressLo packed
    InboundWriteHandler handler;
};

/// Write handler for every registered pseudo address space. Delivered through
/// the local session's run-loop dispatcher (the same
/// AddCallbackDispatcherToRunLoop + TurnOnNotification machinery as command
/// completions -- but note the address-space interface has its own,
/// separate TurnOnNotification, IOFireWireLib.h:2014, which Register turns
/// on). ClientCommandIsComplete is mandatory after every notification:
/// packets are delivered one at a time, in order, and the queue only
/// advances on completion (IOFireWireLib.h:2021-2029). For plain writes the
/// status passed there has no wire effect -- the kernel already acked the
/// write kFWResponseComplete from doPacket before notifying us
/// (IOFWUserPseudoAddressSpace.cpp:606), so it only advances the queue.
extern "C" UInt32 InboundWriteThunk(IOFireWireLibPseudoAddressSpaceRef addressSpace,
                                    FWClientCommandID commandID, UInt32 packetLen,
                                    void* packet, UInt16 srcNodeID, UInt32 destAddressHi,
                                    UInt32 destAddressLo, void* refCon) {
    auto* space = static_cast<InboundSpace*>(refCon);
    if (space == nullptr || !space->handler) {
        // Same defensive stance as LogUnexpectedNullOwner: don't chase a
        // refCon that doesn't match what was registered. The queue must
        // still advance or this space wedges permanently.
        std::fprintf(stderr,
                     "[FireWireLibBus] InboundWriteThunk: refCon=%p has no handler -- "
                     "dropping a %u-byte inbound write\n",
                     refCon, static_cast<unsigned>(packetLen));
        (*addressSpace)->ClientCommandIsComplete(addressSpace, commandID, kIOReturnSuccess);
        return 0;
    }

    // destAddressHi is documented as "high 16 bits of destination address"
    // (IOFireWireLib.h:624); the userlib passes a value its own source
    // annotates "addr.nodeID, addr.addressHi"
    // (IOFireWireLibPseudoAddressSpace.cpp:505-508), so mask to the low 16
    // bits -- correct under either reading.
    const uint64_t dest48 =
        (static_cast<uint64_t>(destAddressHi & 0xFFFFu) << 32) | destAddressLo;
    InboundWrite write;
    write.destAddress = FWAddress{FWAddress::AddressParts{
        static_cast<uint16_t>(destAddressHi & 0xFFFFu), destAddressLo}};
    write.offset = static_cast<uint32_t>(dest48 - space->base48);
    write.sourceNode = FW::NodeId{static_cast<uint8_t>(srcNodeID & 0x3Fu)};
    write.data = std::span<const uint8_t>(static_cast<const uint8_t*>(packet), packetLen);
    space->handler(write);

    (*addressSpace)->ClientCommandIsComplete(addressSpace, commandID, kIOReturnSuccess);
    // The userlib discards the writer's return value
    // (IOFireWireLibPseudoAddressSpace.cpp:500-511).
    return 0;
}

} // namespace

// ------------------------------------------------------------------------ Impl

struct FireWireLibBusImpl::Impl {
    NodeSession local;

    /// Every IOFireWireDevice on the bound bus, mutex-guarded. unique_ptr:
    /// the NodeSession* that ResolveRemoteSession() hands out must not move.
    std::vector<std::unique_ptr<RemoteDevice>> devices;

    /// IOService-plane parent (the IOFireWireController) of the bound local
    /// node, retained. All remote-device discovery/resolution is scoped to
    /// children of this controller -- a machine can have several independent
    /// FireWire buses (e.g. built-in + Thunderbolt dock), and bare 6-bit node
    /// numbers collide across them (E2 round one: the target device's node
    /// number equalled the *other* bus's local node ID, so the scan filtered
    /// it out as "local" and completed empty).
    io_service_t controllerService{IO_OBJECT_NULL};

    IONotificationPortRef notifyPort{nullptr};
    io_iterator_t addedIter{IO_OBJECT_NULL};
    io_iterator_t removedIter{IO_OBJECT_NULL};

    CFRunLoopRef runLoop{nullptr};

    /// M2.7 bus-event observer -- see SetBusEventObserver's header contract.
    /// Written under `mutex`; the thunks copy under `mutex` and invoke the
    /// copy outside it (an observer may call back into the backend).
    std::function<void()> onDeviceArrived;
    std::function<void()> onDeviceDeparted;

    std::mutex mutex;
    std::atomic<uint32_t> nextHandle{1}; // ReadBlock/WriteBlock/Lock may be called
                                         // concurrently ("safe from any context"
                                         // per IFireWireBusOps's contract) --
                                         // lock-free counter, no mutex needed.

    struct PendingEntry {
        std::shared_ptr<std::atomic<bool>> cancelFlag;
        IOFireWireLibDeviceRef via{nullptr}; // the command holds a reference on it
        void* ctx{nullptr};                  // the Pending* the refcon points at
        void (*destroy)(void*){nullptr};     // releases command and ctx
        uint64_t parkedAt{0};                // failedSubmits only
    };
    std::unordered_map<uint32_t, PendingEntry> inflight;

    /// Commands whose Submit() returned an error. The kernel usually has
    /// queued a completion for them as well, so command and context must live
    /// until the thunk has run -- see README, "A failed Submit() is reported
    /// twice".
    std::unordered_map<uint32_t, PendingEntry> failedSubmits;

    /// Errors raised before the kernel executes the command have no
    /// completion; those entries are dropped after this long. Awake time:
    /// mach_absolute_time stands still during sleep.
    static constexpr double kFailedSubmitLifetimeSeconds = 300.0;

    /// Registered inbound (pseudo) address spaces, keyed by the handle
    /// returned to the caller. unique_ptr: the InboundSpace's address is the
    /// kernel-facing refCon and must be stable for the space's lifetime.
    std::unordered_map<uint32_t, std::unique_ptr<InboundSpace>> inboundSpaces;

    bool opened{false};

    [[nodiscard]] AsyncHandle NextHandle() {
        // Reserve 0 as "no operation submitted" (matches AsyncHandle's own
        // convention -- FWHandle::IsValid() treats 0 as invalid).
        uint32_t v = nextHandle.fetch_add(1, std::memory_order_relaxed);
        if (v == 0) {
            v = nextHandle.fetch_add(1, std::memory_order_relaxed);
        }
        return AsyncHandle{v};
    }

    template <typename Pending> static void DestroyPending(void* raw) {
        std::unique_ptr<Pending> ctx(static_cast<Pending*>(raw));
        auto command = reinterpret_cast<IOFireWireLibCommandRef>(ctx->command);
        (*command)->Release(command);
    }

    template <typename Pending>
    void RegisterInFlight(Pending* ctx, IOFireWireLibDeviceRef via) {
        PendingEntry entry;
        entry.cancelFlag = ctx->cancelFlag;
        entry.via = via;
        entry.ctx = ctx;
        entry.destroy = &DestroyPending<Pending>;
        std::lock_guard<std::mutex> lock(mutex);
        inflight[ctx->handle.value] = std::move(entry);
    }

    /// Moves a command whose Submit() failed from `inflight` to
    /// `failedSubmits` and returns its callback, which the caller completes.
    /// Returns an empty callback when the thunk got there first (run loop on
    /// another thread): it has reported the error and `ctx` is gone, so `ctx`
    /// must not be touched before the lookup.
    template <typename Pending>
    [[nodiscard]] InterfaceCompletionCallback ParkFailedSubmit(AsyncHandle handle, Pending* ctx) {
        InterfaceCompletionCallback callback;
        std::vector<PendingEntry> expired;
        const uint64_t now = mach_absolute_time();
        {
            std::lock_guard<std::mutex> lock(mutex);
            for (auto it = failedSubmits.begin(); it != failedSubmits.end();) {
                if (MachSeconds(now - it->second.parkedAt) > kFailedSubmitLifetimeSeconds) {
                    expired.push_back(std::move(it->second));
                    it = failedSubmits.erase(it);
                } else {
                    ++it;
                }
            }
            auto it = inflight.find(handle.value);
            if (it != inflight.end()) {
                callback = std::move(ctx->callback);
                ctx->callback = nullptr;
                it->second.parkedAt = now;
                failedSubmits[handle.value] = std::move(it->second);
                inflight.erase(it);
            }
        }
        for (const PendingEntry& entry : expired) {
            entry.destroy(entry.ctx);
        }
        return callback;
    }

    [[nodiscard]] static double MachSeconds(uint64_t ticks) {
        mach_timebase_info_data_t tb{};
        mach_timebase_info(&tb);
        return static_cast<double>(ticks) * tb.numer / tb.denom * 1e-9;
    }

    /// Called from a completion thunk once a command has genuinely finished
    /// (successfully or with an error). Must run before the thunk reads the
    /// cancel flag or frees anything, so that a Cancel() racing in from
    /// another thread sees "not found".
    void UnregisterInFlight(AsyncHandle handle) {
        std::lock_guard<std::mutex> lock(mutex);
        inflight.erase(handle.value);
        failedSubmits.erase(handle.value);
    }

    // ---------------------------------------------------------- node lookup

    /// Caller holds `mutex`.
    [[nodiscard]] RemoteDevice* FindDevice(io_service_t service) {
        for (auto& dev : devices) {
            if (IOObjectIsEqualTo(dev->service, service)) {
                return dev.get();
            }
        }
        return nullptr;
    }

    /// True when `candidate` (an IOFireWireDevice) sits on the same
    /// controller as the bound local node -- see `controllerService` above.
    [[nodiscard]] bool OnBoundBus(io_service_t candidate) const {
        if (controllerService == IO_OBJECT_NULL) {
            return true; // pre-Open, or parent lookup failed at bind time
        }
        const io_service_t parent = CopyServiceParent(candidate);
        if (parent == IO_OBJECT_NULL) {
            return false;
        }
        const bool same = IOObjectIsEqualTo(parent, controllerService);
        IOObjectRelease(parent);
        return same;
    }

    /// The held session of the device currently at `node`, or nullptr (the
    /// caller then uses absolute addressing). Never opens anything. Matching
    /// by the live node number follows renumbering; a suspended device has
    /// none (ReadNodeNumber) and is never routed through its session.
    NodeSession* ResolveRemoteSession(FW::NodeId node) {
        const uint8_t node6 = static_cast<uint8_t>(node.value & 0x3Fu);
        std::lock_guard<std::mutex> lock(mutex);
        for (const auto& dev : devices) {
            uint8_t current = 0;
            if (dev->session != nullptr && ReadNodeNumber(dev->service, current) &&
                current == node6) {
                return dev->session.get();
            }
        }
        return nullptr;
    }

    // ------------------------------------------------------- node discovery

    static void DeviceAddedThunk(void* refcon, io_iterator_t iterator) {
        auto* self = static_cast<Impl*>(refcon);
        io_service_t service = IO_OBJECT_NULL;
        bool anyArrival = false;
        while ((service = IOIteratorNext(iterator)) != IO_OBJECT_NULL) {
            if (self->OnBoundBus(service)) {
                auto dev = std::make_unique<RemoteDevice>(service);
                std::lock_guard<std::mutex> lock(self->mutex);
                if (self->FindDevice(service) == nullptr) {
                    self->devices.push_back(std::move(dev));
                    anyArrival = true;
                }
            }
            IOObjectRelease(service);
        }
        if (anyArrival) {
            std::function<void()> observer;
            {
                std::lock_guard<std::mutex> lock(self->mutex);
                observer = self->onDeviceArrived;
            }
            if (observer) {
                observer();
            }
        }
    }

    static void DeviceRemovedThunk(void* refcon, io_iterator_t iterator) {
        auto* self = static_cast<Impl*>(refcon);
        io_service_t service = IO_OBJECT_NULL;
        std::vector<std::unique_ptr<RemoteDevice>> gone;
        while ((service = IOIteratorNext(iterator)) != IO_OBJECT_NULL) {
            // By service identity, not node number: node numbers are only
            // unique per bus and change on renumbering.
            std::lock_guard<std::mutex> lock(self->mutex);
            for (auto it = self->devices.begin(); it != self->devices.end(); ++it) {
                if (IOObjectIsEqualTo((*it)->service, service)) {
                    gone.push_back(std::move(*it));
                    self->devices.erase(it);
                    break;
                }
            }
            IOObjectRelease(service);
        }
        if (!gone.empty()) {
            gone.clear(); // closes any held session outside the lock
            std::function<void()> observer;
            {
                std::lock_guard<std::mutex> lock(self->mutex);
                observer = self->onDeviceDeparted;
            }
            if (observer) {
                observer();
            }
        }
    }
};

// ------------------------------------------------------------------- Pending ops

namespace {

struct PendingRead {
    FireWireLibBusImpl::Impl* owner{nullptr};
    AsyncHandle handle{};
    IOFireWireLibCommandRef command{nullptr};
    std::unique_ptr<uint8_t[]> buffer;
    uint32_t requestedLength{0};
    InterfaceCompletionCallback callback;
    std::shared_ptr<std::atomic<bool>> cancelFlag;
};

struct PendingWrite {
    FireWireLibBusImpl::Impl* owner{nullptr};
    AsyncHandle handle{};
    IOFireWireLibCommandRef command{nullptr};
    std::unique_ptr<uint8_t[]> buffer; // kept alive until completion; contract
                                       // only requires it survive the call
    InterfaceCompletionCallback callback;
    std::shared_ptr<std::atomic<bool>> cancelFlag;
};

struct PendingLock {
    FireWireLibBusImpl::Impl* owner{nullptr};
    AsyncHandle handle{};
    IOFireWireLibCompareSwapCommandRef command{nullptr};
    uint32_t responseLength{0};
    bool is64{false}; // 16-byte operand -> SetValues64 path; read back via Locked64
    InterfaceCompletionCallback callback;
    std::shared_ptr<std::atomic<bool>> cancelFlag;
};

/// One-shot, never-inline delivery for paths with no real IOFireWireLib
/// command backing them (the stale-generation short-circuit). Same
/// heap-allocate-context / extern "C" thunk trampoline as the PPC/GCC
/// no-blocks constraint requires elsewhere in this port (see README).
struct DeferredCompletion {
    InterfaceCompletionCallback callback;
    AsyncStatus status;
};

extern "C" void DeferredCompletionTimerThunk(CFRunLoopTimerRef timer, void* info) {
    std::unique_ptr<DeferredCompletion> ctx(static_cast<DeferredCompletion*>(info));
    if (ctx->callback) {
        ctx->callback(ctx->status, std::span<const uint8_t>{});
    }
    if (timer != nullptr) {
        CFRunLoopTimerInvalidate(timer);
        CFRelease(timer);
    }
}

void PostDeferredCompletion(CFRunLoopRef runLoop, InterfaceCompletionCallback callback,
                            AsyncStatus status) {
    auto* ctx = new DeferredCompletion{std::move(callback), status};
    CFRunLoopTimerContext timerCtx{};
    timerCtx.info = ctx;
    CFRunLoopTimerRef timer = CFRunLoopTimerCreate(
        kCFAllocatorDefault, CFAbsoluteTimeGetCurrent(), 0, 0, 0,
        &DeferredCompletionTimerThunk, &timerCtx);
    if (timer == nullptr || runLoop == nullptr) {
        // Can't defer -- but must not invoke inline either. Best effort: drop
        // rather than violate the no-reentrancy contract. Only reachable on
        // allocation failure or a call before Open().
        delete ctx;
        return;
    }
    CFRunLoopAddTimer(runLoop, timer, kCFRunLoopDefaultMode);
}

// -------------------------------------------------------------------- thunks
//
// Plain extern "C" function pointers only -- IOFireWireLibCommandCallback is
// `void(*)(void*, IOReturn)`, no block variant exists. See ppc-toolchain
// constraints in README.md.
//
// Each thunk unregisters its handle BEFORE doing anything else: from this point
// the command is genuinely finishing, so a Cancel() racing in on another thread
// must see "not found".

/// Defensive guard shared by all three completion thunks below: first seen
/// on real hardware (2026-08-08) with a null `owner` here, meaning the
/// refcon IOKit handed back to the callback didn't match what was passed to
/// Create{Read,Write,CompareSwap}Command's inRefCon -- root cause not yet
/// confirmed, see Async/Legacy/README.md's "Runtime-verified" section.
/// Deliberately does not dereference `raw` any further than the one check
/// that got us here: if this really is corrupt/unexpected memory, chasing
/// more fields risks a second, worse crash while already in an unexplained
/// state. Leaks the one small pending-op struct and never invokes the
/// caller's callback -- the caller sees a timeout, not a crash, which is
/// the whole point of this guard existing.
void LogUnexpectedNullOwner(const char* opKind, const void* refcon, IOReturn completionStatus) {
    std::fprintf(stderr,
                 "[FireWireLibBus] %sCallbackThunk: refcon=%p has a null owner -- "
                 "IOKit associated this completion (status=0x%08x) with a refcon "
                 "that doesn't match what was submitted. Dropping it; the pending "
                 "operation's caller will see a timeout, not this completion.\n",
                 opKind, refcon, static_cast<unsigned>(completionStatus));
}

extern "C" void ReadCallbackThunk(void* refcon, IOReturn completionStatus) {
    auto* raw = static_cast<PendingRead*>(refcon);
    if (raw == nullptr || raw->owner == nullptr) {
        LogUnexpectedNullOwner("Read", refcon, completionStatus);
        return;
    }
    std::unique_ptr<PendingRead> ctx(raw);
    ctx->owner->UnregisterInFlight(ctx->handle);

    // Anomaly-only (happy path confirmed on real hardware, round eleven):
    // a clean run prints nothing here, so any line means a real non-success
    // completion -- e.g. kIOFireWireBusReset 0xE0008020, the status behind
    // rounds 1-10.
    if (completionStatus != kIOReturnSuccess) {
        std::fprintf(stderr, "[FireWireLibBus] ReadCallbackThunk: completionStatus=0x%08x\n",
                     static_cast<unsigned>(completionStatus));
    }

    AsyncStatus status = MapCompletionStatus(completionStatus);
    uint32_t transferred = 0;
    if (status == AsyncStatus::kSuccess) {
        transferred = (*ctx->command)->GetTransferredBytes(ctx->command);
        if (transferred < ctx->requestedLength) {
            status = AsyncStatus::kShortRead;
        }
    }
    if (ctx->cancelFlag && ctx->cancelFlag->load()) {
        status = AsyncStatus::kAborted;
        transferred = 0;
    }

    if (ctx->callback) {
        std::span<const uint8_t> payload =
            (status == AsyncStatus::kSuccess || status == AsyncStatus::kShortRead)
                ? std::span<const uint8_t>{ctx->buffer.get(), transferred}
                : std::span<const uint8_t>{};
        ctx->callback(status, payload);
    }

    // Release restored (round eleven): rounds 4-5 already proved the crash
    // blamed on this call reproduced identically with it commented out, and
    // round ten found the real cause (error-path completions from a
    // wrong-bus failOnReset generation). We own the ref Create*Command
    // returned; nothing releases it on our behalf.
    (*ctx->command)->Release(ctx->command);
}

extern "C" void WriteCallbackThunk(void* refcon, IOReturn completionStatus) {
    auto* raw = static_cast<PendingWrite*>(refcon);
    if (raw == nullptr || raw->owner == nullptr) {
        LogUnexpectedNullOwner("Write", refcon, completionStatus);
        return;
    }
    std::unique_ptr<PendingWrite> ctx(raw);
    ctx->owner->UnregisterInFlight(ctx->handle);

    // Anomaly-only -- see the matching comment in ReadCallbackThunk().
    if (completionStatus != kIOReturnSuccess) {
        std::fprintf(stderr, "[FireWireLibBus] WriteCallbackThunk: completionStatus=0x%08x\n",
                     static_cast<unsigned>(completionStatus));
    }

    AsyncStatus status = MapCompletionStatus(completionStatus);
    if (ctx->cancelFlag && ctx->cancelFlag->load()) {
        status = AsyncStatus::kAborted;
    }

    if (ctx->callback) {
        ctx->callback(status, std::span<const uint8_t>{});
    }

    // Release restored -- see the matching comment in ReadCallbackThunk().
    (*ctx->command)->Release(ctx->command);
}

extern "C" void LockCallbackThunk(void* refcon, IOReturn completionStatus) {
    auto* raw = static_cast<PendingLock*>(refcon);
    if (raw == nullptr || raw->owner == nullptr) {
        LogUnexpectedNullOwner("Lock", refcon, completionStatus);
        return;
    }
    std::unique_ptr<PendingLock> ctx(raw);
    ctx->owner->UnregisterInFlight(ctx->handle);

    // Anomaly-only -- see the matching comment in ReadCallbackThunk().
    if (completionStatus != kIOReturnSuccess) {
        std::fprintf(stderr, "[FireWireLibBus] LockCallbackThunk: completionStatus=0x%08x\n",
                     static_cast<unsigned>(completionStatus));
    }

    AsyncStatus status = MapCompletionStatus(completionStatus);
    std::array<uint8_t, 8> oldValueBE{};
    uint32_t responseBytes = 0;

    if (status == AsyncStatus::kSuccess) {
        // Locked()/Locked64() each return kIOReturnBadArgument when the last
        // compare-swap was the OTHER width (IOFireWireLib.h:3287-3302), so
        // the accessor must match how the command was submitted -- ctx->is64
        // records that. Both read back regardless of DidLock()/whether the
        // compare matched.
        if (ctx->is64) {
            UInt64 oldValue = 0;
            if ((*ctx->command)->Locked64(ctx->command, &oldValue) == kIOReturnSuccess) {
                // Raw wire image back out, mirroring the submit side (see
                // Lock()'s operand comment): the kernel copies the lock
                // response payload verbatim (IOFWCompareAndSwapCommand.cpp
                // gotPacket, :460), so the two response quadlets reach the
                // userlib in wire order. What Locked64 then hands us is
                // VERSION-dependent -- the modern userlib (4.8.3, the 10.15
                // target) casts the quadlet pair as a memory image
                // (`*(UInt64*)lockInfo.value`), while the PPC-era userlib
                // composes a NUMBER from them (`(value[1]<<32)|value[0]`).
                // The two agree on little-endian hosts (the image cast IS
                // that numeric composition there) and diverge only on
                // big-endian -- where only the PPC-era userlib ever shipped.
                // So: memcpy gives the wire bytes on every little-endian
                // host regardless of userlib vintage, and on big-endian the
                // memcpy'd number has its 32-bit halves swapped relative to
                // the wire -- swap them back. Both behaviors are
                // runtime-verified: 10.15 M2-E round two (memcpy exact), and
                // the G5 M2-E PPC round, where the un-swapped readback
                // decoded kOwnerNoOwner as 0x00000000ffff0000 and made the
                // tool refuse (and leak) a claim that had actually succeeded
                // on the wire.
                std::memcpy(oldValueBE.data(), &oldValue, 8);
#if defined(__BYTE_ORDER__) && (__BYTE_ORDER__ == __ORDER_BIG_ENDIAN__)
                for (int i = 0; i < 4; ++i) {
                    std::swap(oldValueBE[i], oldValueBE[i + 4]);
                }
#endif
                responseBytes = std::min<uint32_t>(8, ctx->responseLength);
                if (!(*ctx->command)->DidLock(ctx->command)) {
                    status = AsyncStatus::kLockCompareFail;
                }
            } else {
                status = AsyncStatus::kHardwareError;
            }
        } else {
            UInt32 oldValue = 0;
            if ((*ctx->command)->Locked(ctx->command, &oldValue) == kIOReturnSuccess) {
                // Raw wire image, same as the 64-bit arm above.
                std::memcpy(oldValueBE.data(), &oldValue, 4);
                responseBytes = std::min<uint32_t>(4, ctx->responseLength);
                if (!(*ctx->command)->DidLock(ctx->command)) {
                    status = AsyncStatus::kLockCompareFail;
                }
            } else {
                status = AsyncStatus::kHardwareError;
            }
        }
    }

    if (ctx->cancelFlag && ctx->cancelFlag->load()) {
        status = AsyncStatus::kAborted;
        responseBytes = 0;
    }

    if (ctx->callback) {
        ctx->callback(status, std::span<const uint8_t>{oldValueBE.data(), responseBytes});
    }

    // Release restored -- see the matching comment in ReadCallbackThunk().
    // Release is declared (shared GUTS macro) with the generic
    // IOFireWireLibCommandRef self type; C++ won't implicitly convert the
    // CompareSwap-specific ref back, so cast explicitly (same underlying
    // COM object -- see the matching cast comment in Lock()).
    (*ctx->command)->Release(reinterpret_cast<IOFireWireLibCommandRef>(ctx->command));
}

/// Reports a failed Submit() to the caller but frees nothing: the thunk does
/// that when the kernel's own completion for the same failure arrives.
template <typename Pending>
void SettleFailedSubmit(FireWireLibBusImpl::Impl& impl, const char* opKind, FW::NodeId node,
                        AsyncHandle handle, Pending* ctx, IOReturn submitStatus) {
    std::fprintf(stderr, "[FireWireLibBus] %s Submit() failed: node=%u status=0x%08x\n", opKind,
                 static_cast<unsigned>(node.value), static_cast<unsigned>(submitStatus));
    InterfaceCompletionCallback callback = impl.ParkFailedSubmit(handle, ctx);
    if (callback) {
        PostDeferredCompletion(impl.runLoop, std::move(callback), AsyncStatus::kHardwareError);
    }
}

} // namespace

// ------------------------------------------------------------------- lifecycle

FireWireLibBusImpl::FireWireLibBusImpl() : impl_(std::make_unique<Impl>()) {}

FireWireLibBusImpl::~FireWireLibBusImpl() { Close(); }

bool FireWireLibBusImpl::Open(std::string& error) {
    if (impl_->opened) {
        return true;
    }

    impl_->runLoop = CFRunLoopGetCurrent();
    CFRetain(impl_->runLoop);

    // A machine can have several independent FireWire controllers (built-in
    // + Thunderbolt dock, say), each its own bus with its own node numbering
    // and generation counter. Bind the first controller that has at least
    // one remote IOFireWireDevice; with no devices anywhere (or a single
    // controller), fall back to the first local node found, preserving the
    // old single-controller behavior. Everything downstream (discovery,
    // ResolveRemoteSession) is then scoped to the chosen controller via
    // `controllerService`.
    CFMutableDictionaryRef localMatching = IOServiceMatching("IOFireWireLocalNode");
    if (localMatching == nullptr) {
        error = "IOServiceMatching(IOFireWireLocalNode) returned null";
        return false;
    }
    io_iterator_t localIter = IO_OBJECT_NULL;
    if (IOServiceGetMatchingServices(kIOMasterPortDefault, localMatching, &localIter) !=
        KERN_SUCCESS) {
        error = "IOServiceGetMatchingServices(IOFireWireLocalNode) failed";
        return false;
    }
    struct LocalCandidate {
        io_service_t node{IO_OBJECT_NULL};   // retained
        io_service_t parent{IO_OBJECT_NULL}; // retained; the controller
        unsigned deviceCount{0};
    };
    std::vector<LocalCandidate> locals;
    {
        io_service_t candidate = IO_OBJECT_NULL;
        while ((candidate = IOIteratorNext(localIter)) != IO_OBJECT_NULL) {
            LocalCandidate lc;
            lc.node = candidate;
            lc.parent = CopyServiceParent(candidate); // may be null; then unscoped
            locals.push_back(lc);
        }
    }
    IOObjectRelease(localIter);
    if (locals.empty()) {
        error = "no IOFireWireLocalNode found (is a FireWire controller present?)";
        return false;
    }

    size_t chosen = 0;
    if (locals.size() > 1) {
        CFMutableDictionaryRef devMatching = IOServiceMatching("IOFireWireDevice");
        io_iterator_t devIter = IO_OBJECT_NULL;
        if (devMatching != nullptr &&
            IOServiceGetMatchingServices(kIOMasterPortDefault, devMatching, &devIter) ==
                KERN_SUCCESS) {
            io_service_t dev = IO_OBJECT_NULL;
            while ((dev = IOIteratorNext(devIter)) != IO_OBJECT_NULL) {
                const io_service_t devParent = CopyServiceParent(dev);
                if (devParent != IO_OBJECT_NULL) {
                    for (auto& lc : locals) {
                        if (lc.parent != IO_OBJECT_NULL &&
                            IOObjectIsEqualTo(lc.parent, devParent)) {
                            ++lc.deviceCount;
                        }
                    }
                    IOObjectRelease(devParent);
                }
                IOObjectRelease(dev);
            }
            IOObjectRelease(devIter);
        }
        for (size_t i = 0; i < locals.size(); ++i) {
            if (locals[i].deviceCount > 0) {
                chosen = i;
                break;
            }
        }
        unsigned elsewhere = 0;
        for (size_t i = 0; i < locals.size(); ++i) {
            if (i != chosen) {
                elsewhere += locals[i].deviceCount;
            }
        }
        std::fprintf(stderr,
                     "[FireWireLibBus] %zu FireWire controllers present; bound the one with"
                     " %u remote device(s)%s\n",
                     locals.size(), locals[chosen].deviceCount,
                     elsewhere != 0 ? " -- devices on the other controller(s) are OUT OF"
                                      " SCOPE for this session"
                                    : "");
    }

    const bool localOk = impl_->local.Open(locals[chosen].node, impl_->runLoop, error);
    impl_->controllerService = locals[chosen].parent; // transfer the retain
    locals[chosen].parent = IO_OBJECT_NULL;
    for (auto& lc : locals) {
        IOObjectRelease(lc.node);
        if (lc.parent != IO_OBJECT_NULL) {
            IOObjectRelease(lc.parent);
        }
    }
    if (!localOk) {
        return false;
    }

    // Watch for remote nodes appearing/departing: the only thing that
    // populates `devices`. Tracking never opens a device.
    impl_->notifyPort = IONotificationPortCreate(kIOMasterPortDefault);
    if (impl_->notifyPort == nullptr) {
        error = "IONotificationPortCreate failed";
        Close();
        return false;
    }
    CFRunLoopAddSource(impl_->runLoop, IONotificationPortGetRunLoopSource(impl_->notifyPort),
                       kCFRunLoopDefaultMode);

    // IOServiceAddMatchingNotification consumes (releases) one reference to
    // the dictionary it's given, and we need to arm two independent
    // notifications from the same matching criteria -- one retain buys the
    // second call its own reference. (One reference from IOServiceMatching()
    // + one retain = two owned references; each consuming call takes one.)
    CFMutableDictionaryRef addedMatching = IOServiceMatching("IOFireWireDevice");
    CFMutableDictionaryRef removedMatching = addedMatching;
    CFRetain(removedMatching);

    // kIOFirstMatchNotification (not kIOMatchedNotification, which can fire
    // repeatedly per service as different clients bind) -- standard IOKit
    // idiom for "a new service just showed up." Unverified against real
    // IOFireWireDevice matching behaviour; DeviceAddedThunk's own
    // already-open check makes a duplicate delivery harmless either way.
    kern_return_t kr = IOServiceAddMatchingNotification(
        impl_->notifyPort, kIOFirstMatchNotification, addedMatching, &Impl::DeviceAddedThunk,
        impl_.get(), &impl_->addedIter);
    if (kr == KERN_SUCCESS) {
        Impl::DeviceAddedThunk(impl_.get(), impl_->addedIter); // drain the initial arm
    }
    kr = IOServiceAddMatchingNotification(impl_->notifyPort, kIOTerminatedNotification,
                                          removedMatching, &Impl::DeviceRemovedThunk, impl_.get(),
                                          &impl_->removedIter);
    if (kr == KERN_SUCCESS) {
        Impl::DeviceRemovedThunk(impl_.get(), impl_->removedIter);
    }

    impl_->opened = true;
    return true;
}

void FireWireLibBusImpl::SetBusEventObserver(std::function<void()> onArrival,
                                             std::function<void()> onDeparture) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->onDeviceArrived = std::move(onArrival);
    impl_->onDeviceDeparted = std::move(onDeparture);
}

void FireWireLibBusImpl::Close() {
    {
        // Observers first: the iterator/port teardown below can no longer
        // fire the thunks after this, but an observer must never outlive
        // whatever session state it captured.
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->onDeviceArrived = nullptr;
        impl_->onDeviceDeparted = nullptr;
    }
    if (impl_->addedIter != IO_OBJECT_NULL) {
        IOObjectRelease(impl_->addedIter);
        impl_->addedIter = IO_OBJECT_NULL;
    }
    if (impl_->removedIter != IO_OBJECT_NULL) {
        IOObjectRelease(impl_->removedIter);
        impl_->removedIter = IO_OBJECT_NULL;
    }
    if (impl_->notifyPort != nullptr) {
        CFRunLoopRemoveSource(impl_->runLoop, IONotificationPortGetRunLoopSource(impl_->notifyPort),
                              kCFRunLoopDefaultMode);
        IONotificationPortDestroy(impl_->notifyPort);
        impl_->notifyPort = nullptr;
    }
    std::vector<Impl::PendingEntry> reclaim;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        // A command keeps its device interface, and with it the run loop
        // source, alive past the session. Take the sources off the run loop
        // first: whatever is still queued must not reach a thunk after this.
        // Once per interface -- hence the set.
        std::set<IOFireWireLibDeviceRef> interfaces;
        if (impl_->local.device != nullptr) {
            interfaces.insert(impl_->local.device);
        }
        for (const auto& dev : impl_->devices) {
            if (dev->session != nullptr && dev->session->device != nullptr) {
                interfaces.insert(dev->session->device);
            }
        }
        for (auto& [handle, entry] : impl_->inflight) {
            // Neither cancelled (see Cancel()) nor freed: the kernel may still
            // write into the buffer.
            interfaces.insert(entry.via);
        }
        for (auto& [handle, entry] : impl_->failedSubmits) {
            interfaces.insert(entry.via);
            reclaim.push_back(entry);
        }
        for (IOFireWireLibDeviceRef device : interfaces) {
            (*device)->RemoveCallbackDispatcherFromRunLoop(device);
        }
        impl_->devices.clear();
        impl_->inflight.clear();
        impl_->failedSubmits.clear();
        // Inbound address spaces hang off the LOCAL device interface -- drop
        // them before local.Close() below tears that interface down.
        for (auto& [handle, space] : impl_->inboundSpaces) {
            if (space != nullptr && space->ref != nullptr) {
                (*space->ref)->TurnOffNotification(space->ref);
                (*space->ref)->Release(space->ref);
            }
        }
        impl_->inboundSpaces.clear();
    }
    impl_->local.Close();
    for (const Impl::PendingEntry& entry : reclaim) {
        entry.destroy(entry.ctx);
    }
    if (impl_->controllerService != IO_OBJECT_NULL) {
        IOObjectRelease(impl_->controllerService);
        impl_->controllerService = IO_OBJECT_NULL;
    }
    if (impl_->runLoop != nullptr) {
        CFRelease(impl_->runLoop);
        impl_->runLoop = nullptr;
    }
    impl_->opened = false;
}

std::vector<uint8_t> FireWireLibBusImpl::DiscoveredRemoteNodes() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    std::vector<uint8_t> nodes;
    nodes.reserve(impl_->devices.size());
    for (const auto& dev : impl_->devices) {
        // Live number, re-read at call time (renumbering). A suspended or
        // removed device has none (kFWBadNodeID, see ReadNodeNumber): leave it
        // out rather than target a zombie (M2-E round three part 2). It stays
        // tracked and reappears once it resumes.
        uint8_t current = 0;
        if (ReadNodeNumber(dev->service, current)) {
            nodes.push_back(current);
        } else {
            std::fprintf(stderr,
                         "[FireWireLibBus] device GUID 0x%016llx is suspended/removed --"
                         " excluded from discovery\n",
                         static_cast<unsigned long long>(dev->guid));
        }
    }
    return nodes;
}

bool FireWireLibBusImpl::AcquireDeviceSession(uint64_t guid) {
    if (!impl_->opened) {
        return false;
    }
    io_service_t target = IO_OBJECT_NULL;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        for (const auto& dev : impl_->devices) {
            if (dev->hasGuid && dev->guid == guid) {
                if (dev->session != nullptr) {
                    return true;
                }
                target = dev->service;
                IOObjectRetain(target);
                break;
            }
        }
    }
    if (target == IO_OBJECT_NULL) {
        std::fprintf(stderr,
                     "[FireWireLibBus] no device with GUID 0x%016llx on the bound bus --"
                     " no session\n",
                     static_cast<unsigned long long>(guid));
        return false;
    }
    if (CarriesSbp2Unit(target)) {
        std::fprintf(stderr,
                     "[FireWireLibBus] GUID 0x%016llx has an SBP-2 unit -- not opened, it"
                     " belongs to the system's storage driver; absolute addressing\n",
                     static_cast<unsigned long long>(guid));
        IOObjectRelease(target);
        return false;
    }

    auto session = std::make_unique<NodeSession>();
    std::string error;
    if (!session->Open(target, impl_->runLoop, error)) {
        std::fprintf(stderr,
                     "[FireWireLibBus] GUID 0x%016llx: exclusive open refused (%s);"
                     " absolute addressing\n",
                     static_cast<unsigned long long>(guid), error.c_str());
        IOObjectRelease(target);
        return false;
    }
    bool held = false;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        RemoteDevice* dev = impl_->FindDevice(target);
        if (dev != nullptr) {
            if (dev->session == nullptr) {
                dev->session = std::move(session);
            }
            held = true;
        }
    }
    IOObjectRelease(target);
    if (held) {
        std::fprintf(stderr, "[FireWireLibBus] GUID 0x%016llx: device session held\n",
                     static_cast<unsigned long long>(guid));
    }
    return held;
}

void FireWireLibBusImpl::ReleaseDeviceSession(uint64_t guid) {
    std::unique_ptr<NodeSession> dropped;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        for (const auto& dev : impl_->devices) {
            if (dev->hasGuid && dev->guid == guid && dev->session != nullptr) {
                dropped = std::move(dev->session);
                break;
            }
        }
    }
    if (dropped != nullptr) {
        dropped.reset();
        std::fprintf(stderr, "[FireWireLibBus] GUID 0x%016llx: device session released\n",
                     static_cast<unsigned long long>(guid));
    }
}

void* FireWireLibBusImpl::LocalDeviceInterface() const {
    if (impl_ == nullptr || !impl_->opened) {
        return nullptr;
    }
    return static_cast<void*>(impl_->local.device);
}

// --------------------------------------------------------------------- ops

AsyncHandle FireWireLibBusImpl::ReadBlock(FW::Generation generation, FW::NodeId nodeId,
                                          FWAddress address, uint32_t length,
                                          FW::FwSpeed /*speed*/,
                                          InterfaceCompletionCallback callback) {
    // speed is currently unused: SetMaxPacketSpeed is v3-only, and v3 is not
    // used here (see the v2-vs-v3 comment below). IOFireWireLib presumably
    // negotiates a safe speed on its own without it; unconfirmed.
    UInt32 currentGeneration = 0;
    (*impl_->local.device)->GetBusGeneration(impl_->local.device, &currentGeneration);
    if (generation.value != currentGeneration) {
        const AsyncHandle handle = impl_->NextHandle();
        PostDeferredCompletion(impl_->runLoop, std::move(callback), AsyncStatus::kStaleGeneration);
        return handle;
    }

    // Through the device's own session when one is held (AcquireDeviceSession:
    // the kernel then sizes packets from the device's max_rec and ROM limits,
    // IOFireWireNub::maxPackLog). Otherwise an absolute-addressed command on
    // the local session: device=0 to Create*Command makes the userlib set
    // kFireWireCommandAbsolute (IOFireWireLibCommand.cpp:211), and the kernel
    // takes the NULL-device path that honors FWAddress.nodeID and the
    // explicit generation (IOFWUserCommand.cpp read/write/lock submit:
    // absFlag -> fUserClient->create*Command). That needs no open of the
    // target, so a device the system's drivers use is never disturbed.
    NodeSession* session = impl_->ResolveRemoteSession(nodeId);
    IOFireWireLibDeviceRef via = nullptr;
    io_object_t viaService = IO_OBJECT_NULL; // 0 => absolute addressing
    if (session != nullptr) {
        via = session->device;
        viaService = session->service;
    } else if (impl_->local.opened) {
        via = impl_->local.device;
    } else {
        const AsyncHandle handle = impl_->NextHandle();
        PostDeferredCompletion(impl_->runLoop, std::move(callback), AsyncStatus::kHardwareError);
        return handle;
    }

    const AsyncHandle handle = impl_->NextHandle();
    auto ctx = std::make_unique<PendingRead>();
    ctx->owner = impl_.get();
    ctx->handle = handle;
    ctx->buffer = std::make_unique<uint8_t[]>(length);
    ctx->requestedLength = length;
    ctx->callback = std::move(callback);
    ctx->cancelFlag = std::make_shared<std::atomic<bool>>(false);

    const ::FWAddress appleAddr = ToAppleAddress(address, nodeId);
    // Round ten: the command's failOnReset generation must be the *target
    // device's* bus generation, not the local node's. On a two-controller
    // Mac those are different buses whose counters drift independently, so
    // submitting with the local generation completes kIOFireWireBusReset
    // (0xE0008020) without ever touching the wire -- and that error
    // completion is exactly the path IOKit's own dispatch then crashes on
    // (README's "Runtime-verified" section, rounds 1-5 and 10). The
    // staleness pre-check above intentionally stays against the local
    // generation: that is the bus the caller's generation token refers to.
    // Absolute fallback: the local session IS the bound bus post-scoping, so
    // its live generation (== currentGeneration, verified above) is the right
    // token for the generation-checked absolute command.
    const UInt32 sessionGeneration =
        session != nullptr ? session->BusGeneration(currentGeneration) : currentGeneration;
    // v2, not v3: dropped after the _v3 interface produced a non-deterministic
    // IOKit-internal crash on real hardware (CFRelease called on the raw
    // completionStatus value, not a real object -- see README's
    // "Runtime-verified" section). v2 already has everything used here
    // (GetTransferredBytes) per IOFireWireLib.h's own availability table;
    // only SetMaxPacketSpeed (v3-only) is given up.
    IOFireWireLibCommandRef command =
        (*via)->CreateReadCommand(via, viaService, &appleAddr,
                                  ctx->buffer.get(), length, &ReadCallbackThunk,
                                  /*failOnReset=*/true, sessionGeneration, /*inRefCon=*/ctx.get(),
                                  CFUUIDGetUUIDBytes(kIOFireWireReadCommandInterfaceID_v2));
    if (command == nullptr) {
        PostDeferredCompletion(impl_->runLoop, std::move(ctx->callback), AsyncStatus::kHardwareError);
        return handle;
    }

    ctx->command = command;
    impl_->RegisterInFlight(ctx.get(), via);

    const IOReturn submitStatus = (*command)->Submit(command);
    PendingRead* raw = ctx.release(); // held by the refcon, freed in ReadCallbackThunk
    if (submitStatus != kIOReturnSuccess) {
        SettleFailedSubmit(*impl_, "Read", nodeId, handle, raw, submitStatus);
    }
    return handle;
}

AsyncHandle FireWireLibBusImpl::WriteBlock(FW::Generation generation, FW::NodeId nodeId,
                                           FWAddress address, std::span<const uint8_t> data,
                                           FW::FwSpeed /*speed*/,
                                           InterfaceCompletionCallback callback) {
    // speed unused -- see the matching comment in ReadBlock().
    UInt32 currentGeneration = 0;
    (*impl_->local.device)->GetBusGeneration(impl_->local.device, &currentGeneration);
    if (generation.value != currentGeneration) {
        const AsyncHandle handle = impl_->NextHandle();
        PostDeferredCompletion(impl_->runLoop, std::move(callback), AsyncStatus::kStaleGeneration);
        return handle;
    }

    // Held device session, else absolute addressing on the local session
    // -- see the matching comment in ReadBlock().
    NodeSession* session = impl_->ResolveRemoteSession(nodeId);
    IOFireWireLibDeviceRef via = nullptr;
    io_object_t viaService = IO_OBJECT_NULL; // 0 => absolute addressing
    if (session != nullptr) {
        via = session->device;
        viaService = session->service;
    } else if (impl_->local.opened) {
        via = impl_->local.device;
    } else {
        const AsyncHandle handle = impl_->NextHandle();
        PostDeferredCompletion(impl_->runLoop, std::move(callback), AsyncStatus::kHardwareError);
        return handle;
    }

    const AsyncHandle handle = impl_->NextHandle();
    auto ctx = std::make_unique<PendingWrite>();
    ctx->owner = impl_.get();
    ctx->handle = handle;
    ctx->buffer = std::make_unique<uint8_t[]>(data.size());
    std::memcpy(ctx->buffer.get(), data.data(), data.size());
    ctx->callback = std::move(callback);
    ctx->cancelFlag = std::make_shared<std::atomic<bool>>(false);

    const ::FWAddress appleAddr = ToAppleAddress(address, nodeId);
    // Session's own bus generation, not the local node's -- see the
    // matching round-ten comment in ReadBlock().
    const UInt32 sessionGeneration =
        session != nullptr ? session->BusGeneration(currentGeneration) : currentGeneration;
    // v2, not v3 -- see the matching comment in ReadBlock().
    IOFireWireLibCommandRef command =
        (*via)->CreateWriteCommand(via, viaService, &appleAddr,
                                   ctx->buffer.get(), static_cast<UInt32>(data.size()),
                                   &WriteCallbackThunk,
                                   /*failOnReset=*/true, sessionGeneration, /*inRefCon=*/ctx.get(),
                                   CFUUIDGetUUIDBytes(kIOFireWireWriteCommandInterfaceID_v2));
    if (command == nullptr) {
        PostDeferredCompletion(impl_->runLoop, std::move(ctx->callback), AsyncStatus::kHardwareError);
        return handle;
    }

    ctx->command = command;
    impl_->RegisterInFlight(ctx.get(), via);

    const IOReturn submitStatus = (*command)->Submit(command);
    PendingWrite* raw = ctx.release();
    if (submitStatus != kIOReturnSuccess) {
        SettleFailedSubmit(*impl_, "Write", nodeId, handle, raw, submitStatus);
    }
    return handle;
}

AsyncHandle FireWireLibBusImpl::Lock(FW::Generation generation, FW::NodeId nodeId,
                                     FWAddress address, FW::LockOp lockOp,
                                     std::span<const uint8_t> operand, uint32_t responseLength,
                                     FW::FwSpeed /*speed*/, InterfaceCompletionCallback callback) {
    // speed unused -- see the matching comment in ReadBlock().
    if (lockOp != FW::LockOp::kCompareSwap) {
        // IOFireWireLib's public device interface only exposes CompareSwap
        // (extTcode 0x2). Every Lock() call site in the tree passes
        // kCompareSwap (see README's op-mapping table) -- this is a real API
        // gap, not observed to matter yet.
        static std::atomic<bool> loggedOnce{false};
        if (!loggedOnce.exchange(true)) {
            std::fprintf(stderr,
                         "[FireWireLibBus] Lock: LockOp %u has no IOFireWireLib "
                         "equivalent (only CompareSwap is exposed) -- completing "
                         "with kHardwareError\n",
                         static_cast<unsigned>(lockOp));
        }
        const AsyncHandle handle = impl_->NextHandle();
        PostDeferredCompletion(impl_->runLoop, std::move(callback), AsyncStatus::kHardwareError);
        return handle;
    }

    UInt32 currentGeneration = 0;
    (*impl_->local.device)->GetBusGeneration(impl_->local.device, &currentGeneration);
    if (generation.value != currentGeneration) {
        const AsyncHandle handle = impl_->NextHandle();
        PostDeferredCompletion(impl_->runLoop, std::move(callback), AsyncStatus::kStaleGeneration);
        return handle;
    }

    // Held device session, else absolute addressing on the local session
    // -- see the matching comment in ReadBlock().
    NodeSession* session = impl_->ResolveRemoteSession(nodeId);
    IOFireWireLibDeviceRef via = nullptr;
    io_object_t viaService = IO_OBJECT_NULL; // 0 => absolute addressing
    if (session != nullptr) {
        via = session->device;
        viaService = session->service;
    } else if (impl_->local.opened) {
        via = impl_->local.device;
    }
    if (via == nullptr || operand.size() < 8) {
        const AsyncHandle handle = impl_->NextHandle();
        PostDeferredCompletion(impl_->runLoop, std::move(callback), AsyncStatus::kHardwareError);
        return handle;
    }

    // Operand width selects the CAS width, matching IFireWireBusOps's
    // documented layout ([compare||new], each half the lock width): 16 bytes
    // -> 64-bit (ProtocolRegisterIO::CompareSwap64BE, the DICE OWNER-claim
    // path), 8 bytes -> 32-bit. Before this dispatch existed, a 16-byte
    // operand silently became a WRONG 32-bit CAS built from its first two
    // quadlets.
    const bool is64 = operand.size() >= 16;

    // Apple's compare-swap plumbing traffics in RAW WIRE-ORDER IMAGES, not
    // host-order numbers: the userlib stores these integer arguments
    // verbatim into the submit buffer (IOFireWireLibCommand.cpp,
    // CompareSwapCmd ctor / SetValues / SetValues64), the kernel user
    // client hands that buffer's quadlets straight to
    // IOFWCompareAndSwapCommand (IOFWUserCommand.cpp:848-884, "cmpVal past
    // end of param struct"), setInputVals() copies them verbatim
    // (IOFWCompareAndSwapCommand.cpp:336-347), and the payload goes on the
    // wire untouched. Proof of the convention: Apple's own in-kernel IRM
    // pre-swaps every operand to big-endian before handing it to that same
    // command class (IOFireWireIRM.cpp:212/219/239) and swaps back on
    // readback (:237). Our operand span already holds big-endian wire
    // bytes, so the integer boxes are filled with a straight memcpy --
    // NEVER a numeric big-endian decode. M2-E round one failed exactly
    // here: readBE32-assembled host-order values put a byte-reversed
    // compare on the wire on little-endian x86_64, so the CAS failed
    // against a just-verified-correct expected value (kLockCompareFail);
    // on big-endian PPC image == number and the bug was invisible.
    UInt64 compareValue64 = 0;
    UInt64 newValue64 = 0;
    UInt32 compareValue = 0;
    UInt32 newValue = 0;
    if (is64) {
        std::memcpy(&compareValue64, operand.data(), 8);
        std::memcpy(&newValue64, operand.data() + 8, 8);
    } else {
        std::memcpy(&compareValue, operand.data(), 4);
        std::memcpy(&newValue, operand.data() + 4, 4);
    }

    const AsyncHandle handle = impl_->NextHandle();
    auto ctx = std::make_unique<PendingLock>();
    ctx->owner = impl_.get();
    ctx->handle = handle;
    ctx->responseLength = responseLength;
    ctx->is64 = is64;
    ctx->callback = std::move(callback);
    ctx->cancelFlag = std::make_shared<std::atomic<bool>>(false);

    const ::FWAddress appleAddr = ToAppleAddress(address, nodeId);
    // v2, not v3 -- see the matching comment in ReadBlock(). v2 already has
    // DidLock()/Locked() ("available in v2 and newer" per IOFireWireLib.h's
    // own doc on IOFireWireCompareSwapCommandInterface_t); only
    // SetMaxPacketSpeed (v3-only) is given up.
    // Session's own bus generation, not the local node's -- see the
    // matching round-ten comment in ReadBlock().
    const UInt32 sessionGeneration =
        session != nullptr ? session->BusGeneration(currentGeneration) : currentGeneration;
    IOFireWireLibCommandRef rawCommand =
        (*via)->CreateCompareSwapCommand(
            via, viaService, &appleAddr, compareValue, newValue,
            &LockCallbackThunk,
            /*failOnReset=*/true, sessionGeneration, /*inRefCon=*/ctx.get(),
            CFUUIDGetUUIDBytes(kIOFireWireCompareSwapCommandInterfaceID_v2));
    if (rawCommand == nullptr) {
        PostDeferredCompletion(impl_->runLoop, std::move(ctx->callback), AsyncStatus::kHardwareError);
        return handle;
    }
    // Submit/Release are declared (via the shared IOFIREWIRELIBCOMMAND_C_GUTS*
    // macros) with `self` explicitly typed as the generic
    // IOFireWireLibCommandRef, even though they're embedded in
    // IOFireWireCompareSwapCommandInterface_t's vtable too -- C++ won't
    // implicitly convert between the two distinct pointer-to-struct types
    // (unlike C), so those calls go through `rawCommand`, not the
    // CompareSwap-specific cast below. Only SetValues64()/Locked()/Locked64()/
    // DidLock() (genuinely CompareSwap-specific, not part of the shared
    // macro) need the cast.
    auto* command = reinterpret_cast<IOFireWireLibCompareSwapCommandRef>(rawCommand);

    if (is64) {
        // Widens the command to a 64-bit compare-swap: SetValues64 stores
        // both values AND sets newBufferSize = sizeof(UInt64)
        // (IOFireWireLibCommand.cpp, CompareSwapCmd::SetValues(UInt64,..)),
        // and the first Submit still carries kFireWireCommandStale_Buffer
        // from construction, so the kernel sizes the lock from the updated
        // buffer (IOFWUserCommand.cpp:829-830). M2-E round one's suspicion
        // that SetValues64 can't widen a 32-bit-created command is
        // DISPROVED by that source; the real defect was byte order (see
        // the submit-side comment above). The v4 CreateCompareSwapCommand64
        // factory is deliberately NOT used: its 64-bit create path
        // truncates both values through (UInt32) casts
        // (IOFireWireLibCommand.cpp, CompareSwapCmd ctor, quads != 1
        // branch: "((UInt64*)(mParams+1))[0] = (UInt32)cmpVal") -- a real
        // userlib 4.8.3 bug that would zero the upper operand halves.
        (*command)->SetValues64(command, compareValue64, newValue64);
    }

    ctx->command = command;
    impl_->RegisterInFlight(ctx.get(), via);

    const IOReturn submitStatus = (*rawCommand)->Submit(rawCommand);
    PendingLock* raw = ctx.release();
    if (submitStatus != kIOReturnSuccess) {
        SettleFailedSubmit(*impl_, "Lock", nodeId, handle, raw, submitStatus);
    }
    return handle;
}

// Never through the command's own Cancel(): on 10.6.8 that panics the kernel for
// any executing command, and later kexts refuse it (README, "Command Cancel()").
// The thunk reports kAborted once the command has run its course.
bool FireWireLibBusImpl::Cancel(AsyncHandle handle) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    auto it = impl_->inflight.find(handle.value);
    if (it == impl_->inflight.end()) {
        return false;
    }
    it->second.cancelFlag->store(true);
    return true;
}

// ------------------------------------------------- inbound address space port

InboundAddressSpace FireWireLibBusImpl::RegisterInboundAddressSpace(
    uint32_t size, InboundWriteHandler handler) {
    if (!impl_->opened || !impl_->local.opened || !handler || size == 0) {
        std::fprintf(stderr,
                     "[FireWireLibBus] RegisterInboundAddressSpace: rejected "
                     "(opened=%d size=%u handler=%d)\n",
                     impl_->opened ? 1 : 0, size, handler ? 1 : 0);
        return {};
    }

    auto space = std::make_unique<InboundSpace>();
    space->handler = std::move(handler);

    // Queue buffer: the userlib copies each queued packet's payload into this
    // buffer and hands the handler a pointer into it, so it must be non-zero
    // or write notifications carry no data
    // (IOFireWireLibDevice.cpp:1216-1224 allocates it only when > 0,
    // IOFireWireLibPseudoAddressSpace.cpp:501-505 serves packets out of it).
    // 1 KiB holds a large burst of the quadlet-sized packets this port's one
    // consumer (DICE notifications) receives; overflow drops packets with a
    // kernel-side skipped-packet count, it doesn't corrupt.
    constexpr UInt32 kInboundQueueBytes = 1024;
    // No backing store (allowed when no Auto* flag is set,
    // IOFireWireLibDevice.cpp:1206-1212). kFWAddressSpaceNoReadAccess: this
    // is a write-only mailbox -- reads are refused by the kernel and lock
    // transactions are disabled with it, mirroring Linux dice_notification's
    // quadlet-write-only stance (dice-transaction.c:140-147).
    IOFireWireLibPseudoAddressSpaceRef ref =
        (*impl_->local.device)
            ->CreatePseudoAddressSpace(impl_->local.device, size, space.get(),
                                       kInboundQueueBytes, /*inBackingStore=*/nullptr,
                                       kFWAddressSpaceNoReadAccess,
                                       CFUUIDGetUUIDBytes(kIOFireWirePseudoAddressSpaceInterfaceID));
    if (ref == nullptr) {
        std::fprintf(stderr,
                     "[FireWireLibBus] CreatePseudoAddressSpace(%u bytes) failed\n", size);
        return {};
    }

    (*ref)->SetWriteHandler(ref, &InboundWriteThunk);

    // Read the kernel-chosen base BEFORE turning notifications on, so no
    // delivery can ever observe an unset base48. Safe immediately after
    // creation: the userlib caches the address at construction time
    // (GetFWAddrInfo in the PseudoAddressSpace ctor,
    // IOFireWireLibPseudoAddressSpace.cpp:193-223) and GetFWAddress only
    // copies that cached value.
    ::FWAddress kernelAddr{};
    (*ref)->GetFWAddress(ref, &kernelAddr);
    space->ref = ref;
    space->base48 =
        (static_cast<uint64_t>(kernelAddr.addressHi) << 32) | kernelAddr.addressLo;

    // The address-space interface has its OWN notification gate, separate
    // from the device interface's (already on since Open()) -- the M1
    // round-one lesson generalized: NotificationIsOn is scoped per
    // interface. Without this, inbound writes queue kernel-side and never
    // reach the handler.
    if (!(*ref)->TurnOnNotification(ref)) {
        std::fprintf(stderr,
                     "[FireWireLibBus] pseudo address space TurnOnNotification failed -- "
                     "inbound writes would go unnoticed\n");
        (*ref)->Release(ref);
        return {};
    }

    InboundAddressSpace out;
    out.handle = impl_->NextHandle();
    out.address = FWAddress{FWAddress::QualifiedAddressParts{
        kernelAddr.addressHi, kernelAddr.addressLo, kernelAddr.nodeID}};
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->inboundSpaces[out.handle.value] = std::move(space);
    }
    return out;
}

void FireWireLibBusImpl::UnregisterInboundAddressSpace(AsyncHandle handle) {
    std::unique_ptr<InboundSpace> space;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        auto it = impl_->inboundSpaces.find(handle.value);
        if (it == impl_->inboundSpaces.end()) {
            return;
        }
        space = std::move(it->second);
        impl_->inboundSpaces.erase(it);
    }
    if (space->ref != nullptr) {
        // Call on the run-loop thread with the remote writer already quiet
        // (for DICE: after the OWNER release write) -- a notification already
        // queued on the run loop when this runs would reference the released
        // space. Same class of teardown caveat as Close(); see README.
        (*space->ref)->TurnOffNotification(space->ref);
        (*space->ref)->Release(space->ref);
    }
}

// -------------------------------------------------------------------- info

FW::FwSpeed FireWireLibBusImpl::GetSpeed(FW::NodeId nodeId) const {
    NodeSession* session = impl_->ResolveRemoteSession(nodeId);
    if (session == nullptr) {
        return FW::FwSpeed::S100;
    }
    // Session's own bus generation, not the local node's -- see the
    // matching round-ten comment in ReadBlock(). With the local (wrong-bus)
    // generation this failed and silently fell back to S100 on the
    // two-controller Mac.
    const UInt32 sessionGeneration = session->BusGeneration(0);

    IOFWSpeed speed = kFWSpeedInvalid;
    const IOReturn ret =
        (*session->device)->GetSpeedToNode(session->device, sessionGeneration, &speed);
    if (ret != kIOReturnSuccess || speed < kFWSpeed100MBit || speed > kFWSpeed800MBit) {
        return FW::FwSpeed::S100;
    }
    return static_cast<FW::FwSpeed>(speed);
}

uint32_t FireWireLibBusImpl::HopCount(FW::NodeId nodeA, FW::NodeId nodeB) const {
    if (nodeA.value == nodeB.value) {
        return 0;
    }
    // IOFireWireLib's public API doesn't expose the self-ID tree needed for a
    // real BFS on this backend (see README's "Deferred" section). UINT32_MAX
    // is the interface's own documented "unknown" answer, not a guess.
    return UINT32_MAX;
}

FW::Generation FireWireLibBusImpl::GetGeneration() const {
    UInt32 generation = 0;
    (*impl_->local.device)->GetBusGeneration(impl_->local.device, &generation);
    return FW::Generation{generation};
}

FW::NodeId FireWireLibBusImpl::GetLocalNodeID() const {
    UInt32 generation = 0;
    (*impl_->local.device)->GetBusGeneration(impl_->local.device, &generation);
    UInt16 nodeID = 0;
    if ((*impl_->local.device)
            ->GetLocalNodeIDWithGeneration(impl_->local.device, generation, &nodeID) !=
        kIOReturnSuccess) {
        return FW::kInvalidNodeId;
    }
    return FW::NodeId{static_cast<uint8_t>(nodeID & 0x3Fu)};
}

} // namespace ASFW::Async::Legacy
