#pragma once
#include "../AsyncTypes.hpp"        // FWAddress, AsyncHandle
#include "../../Common/FWCommon.hpp" // FW::NodeId
#include <cstdint>
#include <functional>
#include <span>

namespace ASFW::Async {

/**
 * @brief One inbound write landing in a registered local address space.
 *
 * The payload span is valid only for the duration of the handler call --
 * copy anything that must outlive it.
 */
struct InboundWrite {
    FWAddress destAddress{};            ///< Absolute 48-bit destination written
                                        ///< (nodeID field not meaningful here)
    uint32_t offset{0};                 ///< destAddress minus the space's base
    FW::NodeId sourceNode{0};           ///< Low 6 bits of the writer's nodeID
    std::span<const uint8_t> data{};    ///< Payload; handler-call lifetime only
};

using InboundWriteHandler = std::function<void(const InboundWrite&)>;

/**
 * @brief Result of registering an inbound address space.
 *
 * `handle.IsValid()` is the success signal: an invalid (zero) handle means
 * registration failed and `address` is meaningless.
 */
struct InboundAddressSpace {
    AsyncHandle handle{};   ///< Pass to UnregisterInboundAddressSpace()
    FWAddress address{};    ///< Backend-chosen base address of the space
};

/**
 * @brief Sibling port to IFireWireBusOps: host-published ("pseudo") local
 *        address spaces that receive inbound writes from remote nodes.
 *
 * Deliberately NOT part of IFireWireBusOps: the production OHCI stack routes
 * inbound requests through its AR pipeline and `Service/LocalRequestWiring`
 * at fixed, dext-chosen addresses -- it has no use for a dynamic
 * register-a-space primitive, and forcing one onto the shared seam would
 * grow every implementation and mock for a single consumer. Backends that
 * have the capability (the legacy IOFireWireLib port, where the kernel
 * allocates the address) implement this port additionally; composition
 * roots that need it take it as a separate dependency (M1 precedent:
 * compose directly).
 *
 * Contract notes (mirrors the legacy backend's realities; a future OHCI
 * implementation must preserve them):
 * - The base address is chosen by the backend/kernel, not the caller.
 * - Handlers are invoked on the backend's completion-dispatch context (for
 *   the legacy backend, the run loop passed at Open()). Handlers must not
 *   block and must not call back into the port.
 * - The write may be acknowledged on the wire before the handler runs;
 *   the handler cannot influence the response code (see the legacy
 *   backend's README for the exact semantics).
 */
class IInboundAddressSpacePort {
public:
    virtual ~IInboundAddressSpacePort() = default;

    /**
     * @brief Publish a local address space of `size` bytes and receive its
     *        inbound writes.
     *
     * @param size Size in bytes (e.g. 4 for a single notification quadlet).
     * @param handler Invoked once per inbound write; see InboundWrite.
     * @return Handle + backend-chosen base address; invalid handle on failure.
     */
    [[nodiscard]] virtual InboundAddressSpace RegisterInboundAddressSpace(
        uint32_t size, InboundWriteHandler handler) = 0;

    /**
     * @brief Tear down a previously registered space. No-op for an unknown
     *        or already-unregistered handle.
     */
    virtual void UnregisterInboundAddressSpace(AsyncHandle handle) = 0;
};

} // namespace ASFW::Async
