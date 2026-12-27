#pragma once
#include "../Interfaces/IFireWireBus.hpp"
#include "../Interfaces/IInboundAddressSpacePort.hpp"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace ASFW::Async::Legacy {

/**
 * @brief Concrete IFireWireBus implementation over IOFireWireLib, for the
 *        legacy-macOS port (10.6 PPC / 10.15 x86_64).
 *
 * Sibling of the OHCI-backed `Async::FireWireBusImpl`: same interface,
 * different transport. Where `FireWireBusImpl` delegates to ASFW's own
 * OHCI async engine, this delegates to `IOFireWireFamily`'s userspace
 * library (`IOFireWireLib`) — see `README.md` in this directory for the
 * per-node device-interface design and what's inferred vs. verified.
 *
 * Mac-only: pulls in IOKit/CoreFoundation/IOFireWireLib in the .cpp. This
 * header stays Apple-type-free (pImpl) so it can at least be *declared*
 * from portable code; the .cpp cannot build outside macOS.
 */
class FireWireLibBusImpl final : public IFireWireBus, public IInboundAddressSpacePort {
  public:
    // Forward-declared and defined only in the .cpp (Apple types can't appear
    // in this header). Public rather than private so the .cpp's file-local
    // helper structs (PendingRead/PendingWrite/PendingLock, which need an
    // `Impl*` field to unregister themselves on completion) can name the
    // type -- it stays opaque either way since it's incomplete outside the
    // .cpp. `impl_` itself, below, is what's actually encapsulated.
    struct Impl;

    FireWireLibBusImpl();
    ~FireWireLibBusImpl() override;

    FireWireLibBusImpl(const FireWireLibBusImpl&) = delete;
    FireWireLibBusImpl& operator=(const FireWireLibBusImpl&) = delete;

    /**
     * @brief Open the local FireWire node and start watching for remote nodes.
     *
     * Must be called on a thread whose CFRunLoop will be serviced regularly
     * afterward (e.g. via `CFRunLoopRun()`/`CFRunLoopRunInMode()`) — every
     * completion callback, and the node-discovery matching notifications,
     * are delivered through that run loop. `ReadBlock`/`WriteBlock`/`Lock`
     * themselves may be called from any thread (see README's thread-safety
     * caveat).
     *
     * @param error Set to a human-readable message on failure.
     * @return true on success.
     */
    [[nodiscard]] bool Open(std::string& error);

    /// Closes every node session and stops watching for device matches.
    /// Operations still in flight get no callback. Call it on the Open()
    /// thread. Safe to call from Close-only state.
    void Close();

    /// Observe device arrival/departure on the bound bus (M2.7 bus-reset
    /// recovery / hot-plug). Forwarded from the existing IOKit matching
    /// notifications, so callbacks fire on the Open() run-loop thread and
    /// outside the backend's lock; either may be empty. An "arrival" fires
    /// when a device on the bound bus is first seen, a "departure" when a
    /// tracked device terminated. Carries no payload: consumers re-scan (the
    /// registry route is stale after any generation bump regardless).
    /// Cleared by Close().
    void SetBusEventObserver(std::function<void()> onArrival,
                             std::function<void()> onDeparture);

    /// Current node numbers of every remote device discovered on the bound
    /// bus (and only that bus -- discovery is scoped to the controller
    /// Open() bound; see Open()'s multi-controller note in the .cpp).
    /// Numbers are re-read from the registry at call time, so they reflect
    /// any renumbering since discovery. Not part of IFireWireBus: the
    /// production OHCI stack derives nodes from Self-ID topology, which
    /// this backend deliberately has no access to.
    [[nodiscard]] std::vector<uint8_t> DiscoveredRemoteNodes() const;

    /// Hold the device with this GUID through its own exclusive
    /// IOFireWireLib session until ReleaseDeviceSession(), Close() or its
    /// removal. Discovery never opens a device; only a caller that is about
    /// to drive one claims it. Refused for a device with an SBP-2 unit
    /// (the system's storage driver needs it), and fails when another
    /// client holds the device. Ops on a node without a held session use
    /// absolute addressing, so false is not fatal. Idempotent.
    [[nodiscard]] bool AcquireDeviceSession(uint64_t guid);

    /// Close the session AcquireDeviceSession() opened for this GUID, if
    /// any. Ops on the device continue over absolute addressing.
    void ReleaseDeviceSession(uint64_t guid);

    /// The local node's IOFireWireLibDeviceRef, returned as void* because
    /// Apple types can't appear in this header. Borrowed, valid between
    /// Open() and Close(); nullptr outside that window. Consumed by
    /// Isoch/Legacy/NuDclTxRing so isoch rides the SAME controller this
    /// backend bound (a multi-controller Mac has independent buses -- see
    /// Open()'s multi-controller note). Not part of IFireWireBus: it is an
    /// IOFireWireLib-backend-to-IOFireWireLib-transport handoff, meaningless
    /// to the OHCI stack and to mocks.
    [[nodiscard]] void* LocalDeviceInterface() const;

    // IFireWireBusOps
    AsyncHandle ReadBlock(FW::Generation generation, FW::NodeId nodeId, FWAddress address,
                          uint32_t length, FW::FwSpeed speed,
                          InterfaceCompletionCallback callback) override;
    AsyncHandle WriteBlock(FW::Generation generation, FW::NodeId nodeId, FWAddress address,
                           std::span<const uint8_t> data, FW::FwSpeed speed,
                           InterfaceCompletionCallback callback) override;
    AsyncHandle Lock(FW::Generation generation, FW::NodeId nodeId, FWAddress address,
                     FW::LockOp lockOp, std::span<const uint8_t> operand, uint32_t responseLength,
                     FW::FwSpeed speed, InterfaceCompletionCallback callback) override;
    bool Cancel(AsyncHandle handle) override;

    // IInboundAddressSpacePort -- over IOFireWireLib's CreatePseudoAddressSpace
    // on the LOCAL node session. The kernel picks the base address
    // (GetFWAddress reads it back); inbound writes are delivered through the
    // Open() run loop, so Register/Unregister and the handler follow the same
    // run-loop rules as Open(). See README's "Inbound address space" section
    // for the wire-ack caveat (writes are pre-acked kFWResponseComplete
    // before the handler runs) and the Unregister-while-hot caveat.
    [[nodiscard]] InboundAddressSpace RegisterInboundAddressSpace(
        uint32_t size, InboundWriteHandler handler) override;
    void UnregisterInboundAddressSpace(AsyncHandle handle) override;

    // IFireWireBusInfo
    FW::FwSpeed GetSpeed(FW::NodeId nodeId) const override;
    uint32_t HopCount(FW::NodeId nodeA, FW::NodeId nodeB) const override;
    FW::Generation GetGeneration() const override;
    FW::NodeId GetLocalNodeID() const override;
    // GetGapCount() not overridden: inherits IFireWireBusInfo's documented
    // conservative default (63) -- IOFireWireLib exposes no live gap count.

  private:
    std::unique_ptr<Impl> impl_;
};

/// AcquireDeviceSession() for one scope, ReleaseDeviceSession() at its end.
/// Re-acquiring inside the scope (after a replug the device is a new nub)
/// is fine: the release is by GUID.
class ScopedDeviceSession {
  public:
    ScopedDeviceSession(FireWireLibBusImpl& bus, uint64_t guid) : bus_(bus), guid_(guid) {
        (void)bus_.AcquireDeviceSession(guid_);
    }
    ~ScopedDeviceSession() { bus_.ReleaseDeviceSession(guid_); }
    ScopedDeviceSession(const ScopedDeviceSession&) = delete;
    ScopedDeviceSession& operator=(const ScopedDeviceSession&) = delete;

  private:
    FireWireLibBusImpl& bus_;
    uint64_t guid_;
};

} // namespace ASFW::Async::Legacy
