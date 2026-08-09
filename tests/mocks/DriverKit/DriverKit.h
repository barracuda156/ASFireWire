#pragma once


// Host-side stub for DriverKit/DriverKit.h
// Aggregates other DriverKit stubs

#include <DriverKit/IOReturn.h>
#if defined(ASFW_LEGACY_HOST)
#include <IOKit/IOTypes.h>
#else
#include <DriverKit/IOTypes.h>
#endif
#include <DriverKit/IOLib.h>
#include <DriverKit/OSObject.h>
#include <DriverKit/OSSharedPtr.h>
#include <DriverKit/OSAction.h>
#include <DriverKit/IODispatchQueue.h>
