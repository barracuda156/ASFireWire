# legacy/sources.mk -- the M1+M2+M2.5 link set for the legacy-port build.
#
# Maintained BY HAND per ASFWDriver/Async/Legacy/BUILD_PLAN.md tasks A1 (M1
# set), M2-A (DICE control additions) and the "M2.5 plan" (audio TX: the
# NuDCL transmit ring + the pure IEC61883 framing primitives its tool-side
# encoder composes); the authoritative exclusion tables
# live there -- read them before adding or removing anything. Paths are
# relative to the repository root. Keep alphabetical. Every .cpp here is in
# the verified include closure of the milestone roots (ConfigROM scan +
# Discovery + DeviceProfiles + DICE control + the IOFireWireLib backend);
# headers are not listed -- they ride along via -I.
#
# DICETransaction.cpp is the ONLY DICE .cpp in the set (M2-A closure walk):
# DICETypes/DICENotificationMailbox/Protocols/Ports are header-only, and
# DICETcatProtocol/DICEDuplexBringupController/DICERestartSession are
# stream-coupled and excluded -- tools/legacydice composes DICETransaction
# directly (see BUILD_PLAN.md "M2-A output").
#
# ROMScanSessionIRM.cpp is REQUIRED FOR LINK (it implements ROMScanSession
# member functions called from ROMScanSession.cpp:538) but its IRM behavior
# must stay disabled at runtime on legacy targets: pass doIRMCheck=false in
# ROMScannerParams -- the legacy OS's own IOFireWireFamily kext is the IRM
# actor on that bus, and ASFW must not second-guess it (wire-compat rule).
#
# TopologyManagerIRMStub.cpp is REQUIRED FOR LINK for the same reason:
# ROMScanSessionIRM.cpp references TopologyManager::MarkNodeAsBadIRM behind
# a `topologyManager_ != nullptr` guard that's always false in the legacy
# composition root (nothing calls ROMScanner::SetTopologyManager), but the
# static linker still needs a definition. TopologyManager.cpp itself stays
# excluded (SelfID/OHCI-coupled) -- see the stub's own header comment.

LEGACY_SOURCES := \
  ASFWDriver/Async/Legacy/FireWireLibBusImpl.cpp \
  ASFWDriver/Async/Legacy/TopologyManagerIRMStub.cpp \
  ASFWDriver/Audio/Protocols/DICE/Core/DICETransaction.cpp \
  ASFWDriver/Audio/Wire/IEC61883/CipHeader.cpp \
  ASFWDriver/Audio/Wire/IEC61883/DbcCounter.cpp \
  ASFWDriver/Audio/Wire/IEC61883/Syt.cpp \
  ASFWDriver/Bus/Role/RolePolicy.cpp \
  ASFWDriver/Isoch/Legacy/NuDclRxRing.cpp \
  ASFWDriver/Isoch/Legacy/NuDclTxRing.cpp \
  ASFWDriver/ConfigROM/Parse/ConfigROMParser.cpp \
  ASFWDriver/ConfigROM/Remote/ROMReader.cpp \
  ASFWDriver/ConfigROM/Remote/ROMScanSession.cpp \
  ASFWDriver/ConfigROM/Remote/ROMScanSessionDetails.cpp \
  ASFWDriver/ConfigROM/Remote/ROMScanSessionIRM.cpp \
  ASFWDriver/ConfigROM/Remote/ROMScanner.cpp \
  ASFWDriver/ConfigROM/Store/ConfigROMStore.cpp \
  ASFWDriver/Discovery/DeviceManager.cpp \
  ASFWDriver/Discovery/DeviceRegistry.cpp \
  ASFWDriver/Discovery/FWDevice.cpp \
  ASFWDriver/Discovery/FWUnit.cpp \
  ASFWDriver/Discovery/SpeedPolicy.cpp \
  ASFWDriver/Logging/LogConfig.cpp \
  ASFWDriver/Logging/LogRing.cpp \
  ASFWDriver/Logging/Logging.cpp
