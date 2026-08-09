// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 ASFireWire Project
//
// TopologyManagerIRMStub.cpp -- link-time-only stub for the legacy-macOS
// port (10.6 PPC / 10.15 x86_64). See BUILD_PLAN.md's A2 decision and this
// file's own existence: ROMScanSessionIRM.cpp (required in the M1 link set
// -- it implements ROMScanSession member functions ROMScanSession.cpp
// calls unconditionally) references TopologyManager::MarkNodeAsBadIRM, the
// one TopologyManager method used anywhere in the M1 closure. The call is
// already guarded by `topologyManager_ != nullptr` at every call site, and
// nothing in the legacy composition root ever calls
// ROMScanner::SetTopologyManager -- so at runtime this is provably dead
// code (topologyManager_ is always null, and doIRMCheck is always false
// besides, per BUILD_PLAN.md's B1 output). The static linker still needs a
// definition for the call regardless of runtime reachability, though, and
// TopologyManager.cpp itself is deliberately excluded from M1 (it is
// SelfID/OHCI-coupled -- pulling it in would drag back exactly the
// hardware surface M1 exists to avoid). Hence this one-method stub instead
// of the real implementation.

#include "../../Bus/TopologyManager.hpp"

namespace ASFW::Driver {

void TopologyManager::MarkNodeAsBadIRM(uint8_t /*nodeID*/) {
    // Unreachable in the legacy build -- see file header comment.
}

} // namespace ASFW::Driver
