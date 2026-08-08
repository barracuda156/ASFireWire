# legacy/sources.mk -- the M1 link set for the legacy-port build.
#
# Maintained BY HAND per ASFWDriver/Async/Legacy/BUILD_PLAN.md task A1 (the
# authoritative exclusion table lives there -- read it before adding or
# removing anything). Paths are relative to the repository root. Keep
# alphabetical. Every .cpp here is in the verified include closure of the M1
# roots (ConfigROM scan + Discovery + DeviceProfiles + the IOFireWireLib
# backend); headers are not listed -- they ride along via -I.
#
# ROMScanSessionIRM.cpp is REQUIRED FOR LINK (it implements ROMScanSession
# member functions called from ROMScanSession.cpp:538) but its IRM behavior
# must stay disabled at runtime on legacy targets: pass doIRMCheck=false in
# ROMScannerParams -- the legacy OS's own IOFireWireFamily kext is the IRM
# actor on that bus, and ASFW must not second-guess it (wire-compat rule).

LEGACY_SOURCES := \
  ASFWDriver/Async/Legacy/FireWireLibBusImpl.cpp \
  ASFWDriver/Bus/Role/RolePolicy.cpp \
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
