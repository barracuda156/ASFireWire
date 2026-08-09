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

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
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
            outNode6 = static_cast<uint8_t>(static_cast<uint32_t>(raw) & 0x3Fu);
            ok = true;
        }
    }
    CFRelease(prop);
    return ok;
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

// ------------------------------------------------------------------------ Impl

struct FireWireLibBusImpl::Impl {
    NodeSession local;
    std::unordered_map<uint8_t, NodeSession> remotes; // key: 6-bit node number

    /// Bound-bus IOFireWireDevices whose exclusive Open() failed -- typically
    /// because an in-kernel driver owns them (E2 addendum: an SBP-2 HDD in
    /// active use by the OS storage stack). Retained services, mutex-guarded.
    /// These nodes are still real and still scannable: ops fall back to
    /// absolute-addressed commands on the *local* session, which need no open
    /// of the target (see the fallback comment in ReadBlock).
    std::vector<io_service_t> unopenedDevices;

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

    std::mutex mutex;
    std::atomic<uint32_t> nextHandle{1}; // ReadBlock/WriteBlock/Lock may be called
                                         // concurrently ("safe from any context"
                                         // per IFireWireBusOps's contract) --
                                         // lock-free counter, no mutex needed.

    struct InFlightEntry {
        IOFireWireLibCommandRef command{nullptr};
        std::shared_ptr<std::atomic<bool>> cancelFlag;
    };
    std::unordered_map<uint32_t, InFlightEntry> inflight;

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

    void RegisterInFlight(AsyncHandle handle, IOFireWireLibCommandRef command,
                          std::shared_ptr<std::atomic<bool>> flag) {
        std::lock_guard<std::mutex> lock(mutex);
        inflight[handle.value] = InFlightEntry{command, std::move(flag)};
    }

    /// Called from a completion thunk once a command has genuinely finished
    /// (successfully, with an error, or via cancellation) -- from that point
    /// the command pointer is no longer valid to Cancel() against. Must run
    /// before the thunk releases the command, so a Cancel() racing in from
    /// another thread sees "not found" rather than a stale pointer.
    void UnregisterInFlight(AsyncHandle handle) {
        std::lock_guard<std::mutex> lock(mutex);
        inflight.erase(handle.value);
    }

    // ---------------------------------------------------------- node lookup

    /// Record a bound-bus device whose exclusive open failed. Caller need
    /// not hold the mutex. Returns true when newly recorded (false = already
    /// known), so the caller can log the anomaly exactly once per device.
    bool NoteUnopenable(io_service_t service) {
        std::lock_guard<std::mutex> lock(mutex);
        for (io_service_t known : unopenedDevices) {
            if (IOObjectIsEqualTo(known, service)) {
                return false;
            }
        }
        IOObjectRetain(service);
        unopenedDevices.push_back(service);
        return true;
    }

    /// True when `node6` is the *current* node number of a known-unopenable
    /// device. Lets ops skip a doomed registry-scan + re-open attempt per
    /// call and go straight to the absolute-addressing fallback. No retry
    /// path: a device an in-kernel driver owns stays owned for the life of
    /// a scan-tool process, and a wrongly-sticky entry only costs falling
    /// back to absolute reads, which work regardless.
    bool IsKnownUnopenable(uint8_t node6) {
        std::lock_guard<std::mutex> lock(mutex);
        for (io_service_t known : unopenedDevices) {
            uint8_t current = 0;
            if (ReadNodeNumber(known, current) && current == node6) {
                return true;
            }
        }
        return false;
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

    /// Primary path is the matching-notification watcher below, which keeps
    /// `remotes` populated as devices appear. This is the fallback for a node
    /// requested before its notification has been drained -- real Config-ROM
    /// scanning right after a bus reset can race that queue. Returns nullptr
    /// if no IOFireWireDevice with this node number can be found at all.
    NodeSession* ResolveRemoteSession(FW::NodeId node) {
        const uint8_t node6 = static_cast<uint8_t>(node.value & 0x3Fu);
        {
            std::lock_guard<std::mutex> lock(mutex);
            auto it = remotes.find(node6);
            if (it != remotes.end() && it->second.opened) {
                // Validate the hit: keys are node numbers captured at
                // discovery time, and a bus reset since then can renumber
                // (worst case, two devices *swap* numbers -- a raw key match
                // would then return the wrong device). Re-read the session's
                // current number; on mismatch fall through to the registry
                // scan, which resolves by fresh numbers and re-keys.
                uint8_t current = node6;
                if (it->second.service == IO_OBJECT_NULL ||
                    !ReadNodeNumber(it->second.service, current) || current == node6) {
                    return &it->second;
                }
                std::fprintf(stderr,
                             "[FireWireLibBus] stale session key %u (device now node %u);"
                             " re-resolving\n",
                             node6, current);
            }
        }

        // Known-unopenable node: skip the doomed registry-scan + re-open per
        // op and let the caller take the absolute-addressing fallback.
        if (IsKnownUnopenable(node6)) {
            return nullptr;
        }

        CFMutableDictionaryRef matching = IOServiceMatching("IOFireWireDevice");
        if (matching == nullptr) {
            return nullptr;
        }
        io_iterator_t iter = IO_OBJECT_NULL;
        if (IOServiceGetMatchingServices(kIOMasterPortDefault, matching, &iter) !=
            KERN_SUCCESS) {
            return nullptr;
        }

        io_service_t found = IO_OBJECT_NULL;
        io_service_t candidate = IO_OBJECT_NULL;
        while ((candidate = IOIteratorNext(iter)) != IO_OBJECT_NULL) {
            uint8_t candidateNode = 0;
            if (ReadNodeNumber(candidate, candidateNode) && candidateNode == node6 &&
                OnBoundBus(candidate)) {
                found = candidate;
                break;
            }
            IOObjectRelease(candidate);
        }
        IOObjectRelease(iter);
        if (found == IO_OBJECT_NULL) {
            return nullptr;
        }

        std::string error;
        {
            std::lock_guard<std::mutex> lock(mutex);
            // A renumbered device may already have an open session keyed under
            // its old node number. Re-key that session instead of opening a
            // second one on the same service -- the existing session holds the
            // device's exclusive open, so a second Open() could only fail with
            // kIOReturnExclusiveAccess anyway (the round-6/round-8 lesson).
            for (auto it = remotes.begin(); it != remotes.end(); ++it) {
                if (it->second.service != IO_OBJECT_NULL &&
                    IOObjectIsEqualTo(it->second.service, found)) {
                    IOObjectRelease(found);
                    NodeSession moved = std::move(it->second);
                    remotes.erase(it);
                    auto [nit, inserted] = remotes.insert_or_assign(node6, std::move(moved));
                    return &nit->second;
                }
            }
            NodeSession session;
            if (session.Open(found, runLoop, error)) {
                IOObjectRelease(found); // Open() retained its own reference.
                auto [it, inserted] = remotes.insert_or_assign(node6, std::move(session));
                return &it->second;
            }
        }
        // Open failed -- record it outside the lock (NoteUnopenable locks).
        if (NoteUnopenable(found)) {
            std::fprintf(stderr,
                         "[FireWireLibBus] node %u: exclusive open refused (%s);"
                         " will scan via absolute addressing\n",
                         node6, error.c_str());
        }
        IOObjectRelease(found);
        return nullptr;
    }

    // ------------------------------------------------------- node discovery

    static void DeviceAddedThunk(void* refcon, io_iterator_t iterator) {
        auto* self = static_cast<Impl*>(refcon);
        io_service_t service = IO_OBJECT_NULL;
        while ((service = IOIteratorNext(iterator)) != IO_OBJECT_NULL) {
            uint8_t node6 = 0;
            if (!ReadNodeNumber(service, node6)) {
                if (self->OnBoundBus(service)) {
                    // A matched device with no readable node number would
                    // otherwise vanish without a trace (E2 lesson: silent
                    // drops in this thunk cost a debugging round).
                    std::fprintf(stderr,
                                 "[FireWireLibBus] IOFireWireDevice on bound bus has no"
                                 " readable \"FireWire Node ID\" -- ignored\n");
                }
            } else if (self->OnBoundBus(service)) {
                bool needSession = false;
                {
                    std::lock_guard<std::mutex> lock(self->mutex);
                    needSession = self->remotes.find(node6) == self->remotes.end();
                }
                if (needSession) {
                    NodeSession session;
                    std::string error;
                    if (session.Open(service, self->runLoop, error)) {
                        std::lock_guard<std::mutex> lock(self->mutex);
                        self->remotes.insert_or_assign(node6, std::move(session));
                    } else if (self->NoteUnopenable(service)) {
                        // Typical cause: an in-kernel driver (e.g. the OS's
                        // own SBP-2 storage stack) holds the device, so our
                        // exclusive open is refused. Still discoverable and
                        // scannable -- ops use the absolute fallback.
                        std::fprintf(stderr,
                                     "[FireWireLibBus] node %u: exclusive open refused (%s);"
                                     " will scan via absolute addressing\n",
                                     node6, error.c_str());
                    }
                }
            }
            IOObjectRelease(service);
        }
    }

    static void DeviceRemovedThunk(void* refcon, io_iterator_t iterator) {
        auto* self = static_cast<Impl*>(refcon);
        io_service_t service = IO_OBJECT_NULL;
        while ((service = IOIteratorNext(iterator)) != IO_OBJECT_NULL) {
            // Match by service identity, not node number: a terminating
            // device on *another* controller can share our node numbers
            // (they're only unique per bus), and a device renumbered by a
            // bus reset no longer matches the key it was inserted under.
            // Each session retained its own service, so compare against
            // that -- also avoids registry lookups on a terminated object.
            std::lock_guard<std::mutex> lock(self->mutex);
            for (auto it = self->remotes.begin(); it != self->remotes.end(); ++it) {
                if (it->second.service != IO_OBJECT_NULL &&
                    IOObjectIsEqualTo(it->second.service, service)) {
                    self->remotes.erase(it);
                    break;
                }
            }
            for (auto it = self->unopenedDevices.begin(); it != self->unopenedDevices.end();
                 ++it) {
                if (IOObjectIsEqualTo(*it, service)) {
                    IOObjectRelease(*it);
                    self->unopenedDevices.erase(it);
                    break;
                }
            }
            IOObjectRelease(service);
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
// Each thunk unregisters its handle from `owner->inflight` BEFORE doing
// anything else: from this point the command is genuinely finishing (success,
// error, or cancellation), so a Cancel() racing in on another thread must see
// "not found" rather than a pointer we're about to Release().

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
    std::array<uint8_t, 4> oldValueBE{};
    uint32_t responseBytes = 0;

    if (status == AsyncStatus::kSuccess) {
        UInt32 oldValue = 0;
        // Locked() returns kIOReturnSuccess as long as this command performed
        // a 32-bit compare-swap (which it always does here -- SetValues64 is
        // never called). It reads back regardless of DidLock()/whether the
        // compare matched; see IOFireWireLib.h:3283-3293.
        if ((*ctx->command)->Locked(ctx->command, &oldValue) == kIOReturnSuccess) {
            oldValueBE = {
                static_cast<uint8_t>(oldValue >> 24),
                static_cast<uint8_t>(oldValue >> 16),
                static_cast<uint8_t>(oldValue >> 8),
                static_cast<uint8_t>(oldValue),
            };
            responseBytes = std::min<uint32_t>(4, ctx->responseLength);
            if (!(*ctx->command)->DidLock(ctx->command)) {
                status = AsyncStatus::kLockCompareFail;
            }
        } else {
            status = AsyncStatus::kHardwareError;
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

    // Watch for remote nodes appearing/departing. This is the primary path
    // that keeps `remotes` populated; ResolveRemoteSession() is the
    // synchronous fallback for a request that races this notification queue.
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

void FireWireLibBusImpl::Close() {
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
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        // Best-effort: ask every straggler to cancel before its session goes
        // away. Cancel() only *requests* cancellation -- a completion that's
        // already in flight can still land after this point, which the
        // corresponding thunk cannot safely act on once `local`/`remotes`
        // below are torn down. Not fully closed; see README's "Deferred".
        for (auto& [handle, entry] : impl_->inflight) {
            if (entry.command != nullptr) {
                (*entry.command)->Cancel(entry.command, kIOReturnAborted);
            }
        }
        impl_->remotes.clear();
        impl_->inflight.clear();
        for (io_service_t svc : impl_->unopenedDevices) {
            IOObjectRelease(svc);
        }
        impl_->unopenedDevices.clear();
    }
    impl_->local.Close();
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
    nodes.reserve(impl_->remotes.size());
    for (const auto& [keyedNode, session] : impl_->remotes) {
        // Report the device's *current* node number, re-read from the
        // registry: a bus reset since discovery (the open itself triggers
        // one) can renumber nodes, and the map key is whatever the number
        // was at notification time. Anomaly-only log when they differ --
        // ResolveRemoteSession's registry-scan fallback still finds the
        // device under its current number, but a renumber mid-session is
        // worth seeing in an E2 trail.
        uint8_t current = keyedNode;
        if (session.service != IO_OBJECT_NULL && ReadNodeNumber(session.service, current) &&
            current != keyedNode) {
            std::fprintf(stderr,
                         "[FireWireLibBus] node renumbered since discovery: %u -> %u\n",
                         keyedNode, current);
        }
        nodes.push_back(current);
    }
    for (io_service_t svc : impl_->unopenedDevices) {
        // Devices we couldn't open exclusively are still real bound-bus
        // nodes; ops on them use the absolute fallback. Skip (with a log)
        // only if the node number can't be read at all.
        uint8_t current = 0;
        if (ReadNodeNumber(svc, current)) {
            nodes.push_back(current);
        } else {
            std::fprintf(stderr,
                         "[FireWireLibBus] unopenable device lost its node number --"
                         " excluded from discovery\n");
        }
    }
    return nodes;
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

    // Prefer a per-device session (kernel manages target/generation from the
    // device nub). When the device can't be opened exclusively -- an
    // in-kernel driver such as the OS's SBP-2 storage stack owns it -- fall
    // back to an absolute-addressed command on the local session: passing
    // device=0 to Create*Command makes the userlib set
    // kFireWireCommandAbsolute (IOFireWireLibCommand.cpp:211), which routes
    // the kernel through the NULL-device path that honors FWAddress.nodeID
    // and the explicit generation (IOFWUserCommand.cpp read/write/lock
    // submit: absFlag -> fUserClient->create*Command). No open of the
    // target is needed, so a driver-owned device can be scanned without
    // disturbing it.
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
    impl_->RegisterInFlight(handle, command, ctx->cancelFlag);

    const IOReturn submitStatus = (*command)->Submit(command);
    if (submitStatus != kIOReturnSuccess) {
        impl_->UnregisterInFlight(handle);
        auto releasedCallback = std::move(ctx->callback);
        (*command)->Release(command);
        // ctx is NOT released here: Submit() failed synchronously, so no
        // callback will ever fire to reclaim it -- let it destruct normally.
        PostDeferredCompletion(impl_->runLoop, std::move(releasedCallback),
                               AsyncStatus::kHardwareError);
        return handle;
    }

    ctx.release(); // ownership now held by RefCon, freed in ReadCallbackThunk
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

    // Per-device session preferred, absolute fallback on the local session
    // otherwise -- see the matching comment in ReadBlock().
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
    impl_->RegisterInFlight(handle, command, ctx->cancelFlag);

    const IOReturn submitStatus = (*command)->Submit(command);
    if (submitStatus != kIOReturnSuccess) {
        impl_->UnregisterInFlight(handle);
        auto releasedCallback = std::move(ctx->callback);
        (*command)->Release(command);
        // ctx is NOT released here -- see the matching comment in ReadBlock().
        PostDeferredCompletion(impl_->runLoop, std::move(releasedCallback),
                               AsyncStatus::kHardwareError);
        return handle;
    }

    ctx.release();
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

    // Per-device session preferred, absolute fallback on the local session
    // otherwise -- see the matching comment in ReadBlock().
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

    const UInt32 compareValue = (static_cast<UInt32>(operand[0]) << 24) |
                                (static_cast<UInt32>(operand[1]) << 16) |
                                (static_cast<UInt32>(operand[2]) << 8) |
                                static_cast<UInt32>(operand[3]);
    const UInt32 newValue = (static_cast<UInt32>(operand[4]) << 24) |
                            (static_cast<UInt32>(operand[5]) << 16) |
                            (static_cast<UInt32>(operand[6]) << 8) |
                            static_cast<UInt32>(operand[7]);

    const AsyncHandle handle = impl_->NextHandle();
    auto ctx = std::make_unique<PendingLock>();
    ctx->owner = impl_.get();
    ctx->handle = handle;
    ctx->responseLength = responseLength;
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
    // CompareSwap-specific cast below. Only Locked()/DidLock() (genuinely
    // CompareSwap-specific, not part of the shared macro) need the cast.
    auto* command = reinterpret_cast<IOFireWireLibCompareSwapCommandRef>(rawCommand);

    ctx->command = command;
    impl_->RegisterInFlight(handle, rawCommand, ctx->cancelFlag);

    const IOReturn submitStatus = (*rawCommand)->Submit(rawCommand);
    if (submitStatus != kIOReturnSuccess) {
        impl_->UnregisterInFlight(handle);
        auto releasedCallback = std::move(ctx->callback);
        (*rawCommand)->Release(rawCommand);
        // ctx is NOT released here -- see the matching comment in ReadBlock().
        PostDeferredCompletion(impl_->runLoop, std::move(releasedCallback),
                               AsyncStatus::kHardwareError);
        return handle;
    }

    ctx.release();
    return handle;
}

bool FireWireLibBusImpl::Cancel(AsyncHandle handle) {
    IOFireWireLibCommandRef command = nullptr;
    std::shared_ptr<std::atomic<bool>> flag;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        auto it = impl_->inflight.find(handle.value);
        if (it == impl_->inflight.end()) {
            return false;
        }
        command = it->second.command;
        flag = it->second.cancelFlag;
    }

    const IOReturn kr = (*command)->Cancel(command, kIOReturnAborted);
    if (kr != kIOReturnSuccess) {
        return false;
    }
    if (flag) {
        flag->store(true);
    }
    return true;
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
