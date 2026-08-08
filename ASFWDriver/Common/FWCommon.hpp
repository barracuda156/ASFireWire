#pragma once

// FWCommon.hpp — Umbrella include for all FireWire common definitions.
//
// Maintains backward compatibility: all existing #include "FWCommon.hpp"
// continue to work unchanged. Files that only need one concern may switch
// to the focused header.
//
// Split layout:
//   WireFormat.hpp  — Bit manipulation + big-endian byte-array I/O
//   FWTypes.hpp     — Protocol enums (Ack, Response, Speed) + strong types
//   CSRSpace.hpp    — CSR addresses + Config ROM + bus options + validation
//
// These are also kept here for headers that include FWCommon.hpp and rely on
// IOReturn or the FWAddress forward declaration.
//
// ASFW_LEGACY_HOST selects plain IOKit's IOReturn.h over DriverKit's for
// non-DriverKit targets (e.g. the IOFireWireLib-backed legacy port, see
// Async/Legacy/) -- same ABI, different header path. See AsyncTypes.hpp for
// the fuller rationale.
#if defined(ASFW_LEGACY_HOST)
#include <IOKit/IOReturn.h>
#else
#include <DriverKit/IOReturn.h>
#endif
#include "ASFWIOReturn.hpp"

#include "WireFormat.hpp"
#include "FWTypes.hpp"
#include "CSRSpace.hpp"
