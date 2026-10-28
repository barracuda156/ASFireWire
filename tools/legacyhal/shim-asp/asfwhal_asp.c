/* SPDX-License-Identifier: Apache-2.0
 * Copyright (c) 2026 ASFireWire Project
 *
 * asfwhal_asp.c -- the macOS 10.15 AudioServerPlugIn shim (BUILD_PLAN.md
 * "M2.8 plan", decision 9). Loads into coreaudiod, publishes one FireWire
 * audio device (one output stream, one input stream, Float32 interleaved,
 * the device's rate set), and does all IO against asfwaudiod's shared plane:
 * GetZeroTimeStamp returns the daemon's seqlock'd anchor (latched per
 * period), ReadInput / WriteMix are the only IO operations (both in place,
 * AudioServerPlugIn.h:293-325), rate changes go through the host's
 * configuration-change dance (:534-546) and end in a synchronous SET_RATE
 * to the daemon. The daemon is reached through the Mach service named in
 * this bundle's AudioServerPlugIn_MachServices (the sandbox hatch, :44-47).
 *
 * Structure follows Apple's NullAudio sample (MIT, references/CoreAudio-HAL-
 * samples/NullAudio) -- the sanctioned shape of an AudioServerPlugIn: static
 * COM table, fixed object IDs, property dispatch per object class -- written
 * fresh for this device model (no box, no controls: decision 15).
 *
 * Threading: property calls arrive on arbitrary host threads and serialize
 * on gStateMutex; the IO calls (GetZeroTimeStamp, DoIOOperation) run on the
 * host's real-time IO thread and take no lock (asfw_hal_client's IO helpers
 * are lock-free).
 */

#include <CoreAudio/AudioServerPlugIn.h>
#include <CoreFoundation/CoreFoundation.h>

#include <pthread.h>
#include <stdio.h>
#include <string.h>

#include "../client/asfw_hal_client.h"
#include "../shared/asfw_hal_proto.h"

/* ------------------------------------------------------------ object IDs */

enum {
    kObjectID_PlugIn = kAudioObjectPlugInObject,
    kObjectID_Device = 2,
    kObjectID_Stream_Output = 3,
    kObjectID_Stream_Input = 4
};

/* ------------------------------------------------------------- state */

static pthread_mutex_t gStateMutex = PTHREAD_MUTEX_INITIALIZER;
static UInt32 gPlugIn_RefCount = 0;
static AudioServerPlugInHostRef gPlugIn_Host = NULL;

static asfw_hal_client_t* gClient = NULL;
static asfw_hal_zts_t gZts;

static Float64 gDevice_SampleRate = 48000.0;
static UInt32 gDevice_OutChannels = 2;
static UInt32 gDevice_InChannels = 2;
static UInt32 gDevice_RateCaps = 0;
static UInt32 gDevice_OutLatency = 4096;
static UInt32 gDevice_InLatency = 300;
static UInt32 gDevice_OutSafety = 512;
static UInt32 gDevice_InSafety = 512;
static UInt32 gDevice_ZTSPeriod = 8192;
static UInt32 gDevice_IOIsRunning = 0;
static UInt64 gDevice_PendingRate = 0;
static char gDevice_Name[64] = "FireWire audio";
static char gDevice_Vendor[64] = "ASFW";
static char gDevice_Model[64] = "legacyhal";
static char gDevice_UID[96] = "ASFW-DICE-NODEVICE";
static char gDevice_ModelUID[128] = "org.asfw.legacyhal:dice";

/* --------------------------------------------------------- prototypes */

void* ASFWHAL_ASP_Create(CFAllocatorRef inAllocator, CFUUIDRef inRequestedTypeUUID);
static HRESULT ASP_QueryInterface(void* inDriver, REFIID inUUID, LPVOID* outInterface);
static ULONG ASP_AddRef(void* inDriver);
static ULONG ASP_Release(void* inDriver);
static OSStatus ASP_Initialize(AudioServerPlugInDriverRef inDriver, AudioServerPlugInHostRef inHost);
static OSStatus ASP_CreateDevice(AudioServerPlugInDriverRef inDriver, CFDictionaryRef inDescription, const AudioServerPlugInClientInfo* inClientInfo, AudioObjectID* outDeviceObjectID);
static OSStatus ASP_DestroyDevice(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID);
static OSStatus ASP_AddDeviceClient(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, const AudioServerPlugInClientInfo* inClientInfo);
static OSStatus ASP_RemoveDeviceClient(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, const AudioServerPlugInClientInfo* inClientInfo);
static OSStatus ASP_PerformDeviceConfigurationChange(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt64 inChangeAction, void* inChangeInfo);
static OSStatus ASP_AbortDeviceConfigurationChange(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt64 inChangeAction, void* inChangeInfo);
static Boolean ASP_HasProperty(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID, pid_t inClientProcessID, const AudioObjectPropertyAddress* inAddress);
static OSStatus ASP_IsPropertySettable(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID, pid_t inClientProcessID, const AudioObjectPropertyAddress* inAddress, Boolean* outIsSettable);
static OSStatus ASP_GetPropertyDataSize(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID, pid_t inClientProcessID, const AudioObjectPropertyAddress* inAddress, UInt32 inQualifierDataSize, const void* inQualifierData, UInt32* outDataSize);
static OSStatus ASP_GetPropertyData(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID, pid_t inClientProcessID, const AudioObjectPropertyAddress* inAddress, UInt32 inQualifierDataSize, const void* inQualifierData, UInt32 inDataSize, UInt32* outDataSize, void* outData);
static OSStatus ASP_SetPropertyData(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID, pid_t inClientProcessID, const AudioObjectPropertyAddress* inAddress, UInt32 inQualifierDataSize, const void* inQualifierData, UInt32 inDataSize, const void* inData);
static OSStatus ASP_StartIO(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID);
static OSStatus ASP_StopIO(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID);
static OSStatus ASP_GetZeroTimeStamp(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID, Float64* outSampleTime, UInt64* outHostTime, UInt64* outSeed);
static OSStatus ASP_WillDoIOOperation(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID, UInt32 inOperationID, Boolean* outWillDo, Boolean* outWillDoInPlace);
static OSStatus ASP_BeginIOOperation(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID, UInt32 inOperationID, UInt32 inIOBufferFrameSize, const AudioServerPlugInIOCycleInfo* inIOCycleInfo);
static OSStatus ASP_DoIOOperation(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, AudioObjectID inStreamObjectID, UInt32 inClientID, UInt32 inOperationID, UInt32 inIOBufferFrameSize, const AudioServerPlugInIOCycleInfo* inIOCycleInfo, void* ioMainBuffer, void* ioSecondaryBuffer);
static OSStatus ASP_EndIOOperation(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID, UInt32 inOperationID, UInt32 inIOBufferFrameSize, const AudioServerPlugInIOCycleInfo* inIOCycleInfo);

/* ----------------------------------------------------------- COM table */

static AudioServerPlugInDriverInterface gDriverInterface = {
    NULL,
    ASP_QueryInterface,
    ASP_AddRef,
    ASP_Release,
    ASP_Initialize,
    ASP_CreateDevice,
    ASP_DestroyDevice,
    ASP_AddDeviceClient,
    ASP_RemoveDeviceClient,
    ASP_PerformDeviceConfigurationChange,
    ASP_AbortDeviceConfigurationChange,
    ASP_HasProperty,
    ASP_IsPropertySettable,
    ASP_GetPropertyDataSize,
    ASP_GetPropertyData,
    ASP_SetPropertyData,
    ASP_StartIO,
    ASP_StopIO,
    ASP_GetZeroTimeStamp,
    ASP_WillDoIOOperation,
    ASP_BeginIOOperation,
    ASP_DoIOOperation,
    ASP_EndIOOperation
};
static AudioServerPlugInDriverInterface* gDriverInterfacePtr = &gDriverInterface;
static AudioServerPlugInDriverRef gDriverRef = &gDriverInterfacePtr;

/* ------------------------------------------------------------- helpers */

static void Log(const char* what) {
    /* coreaudiod's stderr goes to the unified log (kernel-free, default
     * level); keep it to lifecycle events. */
    fprintf(stderr, "asfwhal_asp: %s\n", what);
}

/* Refreshes the device description from the daemon's control page (after
 * an attach). State mutex held. */
static void RefreshFromDaemon(void) {
    uint64_t guid;
    if (!asfw_hal_client_attached(gClient)) {
        return;
    }
    gDevice_OutChannels = asfw_hal_client_out_channels(gClient);
    gDevice_InChannels = asfw_hal_client_in_channels(gClient);
    gDevice_RateCaps = asfw_hal_client_rate_caps(gClient);
    gDevice_SampleRate = (Float64)asfw_hal_client_nominal_rate(gClient);
    {
        const volatile struct asfw_hal_control* ctl = asfw_hal_client_control(gClient);
        if (ctl != NULL) {
            gDevice_OutLatency = ctl->out_latency;
            gDevice_InLatency = ctl->in_latency;
            gDevice_OutSafety = ctl->out_safety;
            gDevice_InSafety = ctl->in_safety;
            gDevice_ZTSPeriod = ctl->zero_ts_period != 0 ? ctl->zero_ts_period : 8192;
        }
    }
    asfw_hal_client_name(gClient, ASFW_HAL_NAME_NICKNAME, gDevice_Name, sizeof(gDevice_Name));
    asfw_hal_client_name(gClient, ASFW_HAL_NAME_VENDOR, gDevice_Vendor, sizeof(gDevice_Vendor));
    asfw_hal_client_name(gClient, ASFW_HAL_NAME_MODEL, gDevice_Model, sizeof(gDevice_Model));
    if (gDevice_Name[0] == '\0') {
        strncpy(gDevice_Name, gDevice_Model[0] != '\0' ? gDevice_Model : "FireWire audio",
                sizeof(gDevice_Name) - 1);
    }
    guid = asfw_hal_client_guid(gClient);
    if (guid != 0) {
        snprintf(gDevice_UID, sizeof(gDevice_UID), "ASFW-DICE-%016llX", (unsigned long long)guid);
    }
    snprintf(gDevice_ModelUID, sizeof(gDevice_ModelUID), "org.asfw.legacyhal:%s", gDevice_Model);
}

static Boolean RateSupported(Float64 rate) {
    uint32_t rates[7];
    uint32_t n = asfw_hal_rates_from_caps(gDevice_RateCaps != 0 ? gDevice_RateCaps
                                                                : asfw_hal_client_rate_caps(gClient),
                                          rates, 7);
    uint32_t i;
    for (i = 0; i < n; ++i) {
        if ((Float64)rates[i] == rate) {
            return true;
        }
    }
    return false;
}

static void FillFormat(AudioStreamBasicDescription* f, Float64 rate, UInt32 channels) {
    memset(f, 0, sizeof(*f));
    f->mSampleRate = rate;
    f->mFormatID = kAudioFormatLinearPCM;
    f->mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagsNativeEndian | kAudioFormatFlagIsPacked;
    f->mBytesPerPacket = channels * sizeof(Float32);
    f->mFramesPerPacket = 1;
    f->mBytesPerFrame = channels * sizeof(Float32);
    f->mChannelsPerFrame = channels;
    f->mBitsPerChannel = 32;
}

static CFStringRef MakeCFString(const char* s) {
    return CFStringCreateWithCString(NULL, s, kCFStringEncodingUTF8);
}

/* --------------------------------------------------------------- factory */

void* ASFWHAL_ASP_Create(CFAllocatorRef inAllocator, CFUUIDRef inRequestedTypeUUID) {
    void* theAnswer = NULL;
    (void)inAllocator;
    if (CFEqual(inRequestedTypeUUID, kAudioServerPlugInTypeUUID)) {
        theAnswer = gDriverRef;
    }
    return theAnswer;
}

static HRESULT ASP_QueryInterface(void* inDriver, REFIID inUUID, LPVOID* outInterface) {
    HRESULT theAnswer = 0;
    CFUUIDRef theRequestedUUID = NULL;
    (void)inDriver;
    if (outInterface == NULL) {
        return kAudioHardwareIllegalOperationError;
    }
    theRequestedUUID = CFUUIDCreateFromUUIDBytes(NULL, inUUID);
    if (theRequestedUUID == NULL) {
        return kAudioHardwareIllegalOperationError;
    }
    if (CFEqual(theRequestedUUID, IUnknownUUID) ||
        CFEqual(theRequestedUUID, kAudioServerPlugInDriverInterfaceUUID)) {
        pthread_mutex_lock(&gStateMutex);
        ++gPlugIn_RefCount;
        pthread_mutex_unlock(&gStateMutex);
        *outInterface = gDriverRef;
    } else {
        theAnswer = E_NOINTERFACE;
    }
    CFRelease(theRequestedUUID);
    return theAnswer;
}

static ULONG ASP_AddRef(void* inDriver) {
    ULONG theAnswer = 0;
    (void)inDriver;
    pthread_mutex_lock(&gStateMutex);
    if (gPlugIn_RefCount < UINT32_MAX) {
        ++gPlugIn_RefCount;
    }
    theAnswer = gPlugIn_RefCount;
    pthread_mutex_unlock(&gStateMutex);
    return theAnswer;
}

static ULONG ASP_Release(void* inDriver) {
    ULONG theAnswer = 0;
    (void)inDriver;
    pthread_mutex_lock(&gStateMutex);
    if (gPlugIn_RefCount > 0) {
        --gPlugIn_RefCount;
    }
    theAnswer = gPlugIn_RefCount;
    pthread_mutex_unlock(&gStateMutex);
    return theAnswer;
}

/* ------------------------------------------------------- basic operations */

static OSStatus ASP_Initialize(AudioServerPlugInDriverRef inDriver, AudioServerPlugInHostRef inHost) {
    int r;
    if (inDriver != gDriverRef) {
        return kAudioHardwareBadObjectError;
    }
    pthread_mutex_lock(&gStateMutex);
    gPlugIn_Host = inHost;
    if (gClient == NULL) {
        gClient = asfw_hal_client_create(ASFW_HAL_SERVICE_NAME, ASFW_HAL_CLIENT_ASP);
    }
    if (gClient != NULL) {
        r = asfw_hal_client_attach(gClient);
        if (r == ASFW_HAL_OK) {
            RefreshFromDaemon();
            Log("attached to asfwaudiod");
        } else {
            Log("daemon not reachable yet -- publishing defaults, will retry at StartIO");
        }
    } else {
        Log("client allocation failed");
    }
    gDevice_RateCaps = asfw_hal_client_rate_caps(gClient);
    asfw_hal_zts_reset(&gZts, gClient, gDevice_ZTSPeriod, (uint32_t)gDevice_SampleRate);
    pthread_mutex_unlock(&gStateMutex);
    return 0;
}

static OSStatus ASP_CreateDevice(AudioServerPlugInDriverRef inDriver, CFDictionaryRef inDescription, const AudioServerPlugInClientInfo* inClientInfo, AudioObjectID* outDeviceObjectID) {
    (void)inDriver; (void)inDescription; (void)inClientInfo; (void)outDeviceObjectID;
    return kAudioHardwareUnsupportedOperationError;
}

static OSStatus ASP_DestroyDevice(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID) {
    (void)inDriver; (void)inDeviceObjectID;
    return kAudioHardwareUnsupportedOperationError;
}

static OSStatus ASP_AddDeviceClient(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, const AudioServerPlugInClientInfo* inClientInfo) {
    (void)inClientInfo;
    if (inDriver != gDriverRef) {
        return kAudioHardwareBadObjectError;
    }
    if (inDeviceObjectID != kObjectID_Device) {
        return kAudioHardwareBadObjectError;
    }
    return 0;
}

static OSStatus ASP_RemoveDeviceClient(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, const AudioServerPlugInClientInfo* inClientInfo) {
    (void)inClientInfo;
    if (inDriver != gDriverRef) {
        return kAudioHardwareBadObjectError;
    }
    if (inDeviceObjectID != kObjectID_Device) {
        return kAudioHardwareBadObjectError;
    }
    return 0;
}

static OSStatus ASP_PerformDeviceConfigurationChange(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt64 inChangeAction, void* inChangeInfo) {
    int r;
    (void)inChangeInfo;
    if (inDriver != gDriverRef) {
        return kAudioHardwareBadObjectError;
    }
    if (inDeviceObjectID != kObjectID_Device) {
        return kAudioHardwareBadObjectError;
    }
    /* The host stopped IO for this (decision 12). inChangeAction = the
     * requested rate in Hz; the daemon runs the proven restart path and
     * answers when the device is re-armed at the new rate. */
    if (inChangeAction >= 32000 && inChangeAction <= 192000) {
        r = asfw_hal_client_set_rate(gClient, (uint32_t)inChangeAction);
        pthread_mutex_lock(&gStateMutex);
        if (r == ASFW_HAL_OK) {
            gDevice_SampleRate = (Float64)inChangeAction;
            RefreshFromDaemon();
            Log("rate change applied");
        } else {
            Log("rate change refused by the daemon -- keeping the previous rate");
        }
        gDevice_PendingRate = 0;
        asfw_hal_zts_reset(&gZts, gClient, gDevice_ZTSPeriod, (uint32_t)gDevice_SampleRate);
        pthread_mutex_unlock(&gStateMutex);
    }
    return 0;
}

static OSStatus ASP_AbortDeviceConfigurationChange(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt64 inChangeAction, void* inChangeInfo) {
    (void)inChangeAction; (void)inChangeInfo;
    if (inDriver != gDriverRef) {
        return kAudioHardwareBadObjectError;
    }
    if (inDeviceObjectID != kObjectID_Device) {
        return kAudioHardwareBadObjectError;
    }
    pthread_mutex_lock(&gStateMutex);
    gDevice_PendingRate = 0;
    pthread_mutex_unlock(&gStateMutex);
    return 0;
}

/* ------------------------------------------------------------ properties */

static Boolean PlugIn_HasProperty(const AudioObjectPropertyAddress* a) {
    switch (a->mSelector) {
    case kAudioObjectPropertyBaseClass:
    case kAudioObjectPropertyClass:
    case kAudioObjectPropertyOwner:
    case kAudioObjectPropertyManufacturer:
    case kAudioObjectPropertyOwnedObjects:
    case kAudioPlugInPropertyDeviceList:
    case kAudioPlugInPropertyTranslateUIDToDevice:
    case kAudioPlugInPropertyResourceBundle:
        return true;
    default:
        return false;
    }
}

static OSStatus PlugIn_GetPropertyDataSize(const AudioObjectPropertyAddress* a, UInt32 inQualifierDataSize, const void* inQualifierData, UInt32* outDataSize) {
    (void)inQualifierDataSize; (void)inQualifierData;
    switch (a->mSelector) {
    case kAudioObjectPropertyBaseClass:
    case kAudioObjectPropertyClass:
        *outDataSize = sizeof(AudioClassID);
        return 0;
    case kAudioObjectPropertyOwner:
    case kAudioPlugInPropertyTranslateUIDToDevice:
        *outDataSize = sizeof(AudioObjectID);
        return 0;
    case kAudioObjectPropertyManufacturer:
    case kAudioPlugInPropertyResourceBundle:
        *outDataSize = sizeof(CFStringRef);
        return 0;
    case kAudioObjectPropertyOwnedObjects:
    case kAudioPlugInPropertyDeviceList:
        *outDataSize = sizeof(AudioObjectID);
        return 0;
    default:
        return kAudioHardwareUnknownPropertyError;
    }
}

static OSStatus PlugIn_GetPropertyData(const AudioObjectPropertyAddress* a, UInt32 inQualifierDataSize, const void* inQualifierData, UInt32 inDataSize, UInt32* outDataSize, void* outData) {
    switch (a->mSelector) {
    case kAudioObjectPropertyBaseClass:
        if (inDataSize < sizeof(AudioClassID)) return kAudioHardwareBadPropertySizeError;
        *((AudioClassID*)outData) = kAudioObjectClassID;
        *outDataSize = sizeof(AudioClassID);
        return 0;
    case kAudioObjectPropertyClass:
        if (inDataSize < sizeof(AudioClassID)) return kAudioHardwareBadPropertySizeError;
        *((AudioClassID*)outData) = kAudioPlugInClassID;
        *outDataSize = sizeof(AudioClassID);
        return 0;
    case kAudioObjectPropertyOwner:
        if (inDataSize < sizeof(AudioObjectID)) return kAudioHardwareBadPropertySizeError;
        *((AudioObjectID*)outData) = kAudioObjectUnknown;
        *outDataSize = sizeof(AudioObjectID);
        return 0;
    case kAudioObjectPropertyManufacturer:
        if (inDataSize < sizeof(CFStringRef)) return kAudioHardwareBadPropertySizeError;
        *((CFStringRef*)outData) = CFSTR("ASFW");
        *outDataSize = sizeof(CFStringRef);
        return 0;
    case kAudioObjectPropertyOwnedObjects:
    case kAudioPlugInPropertyDeviceList:
        if (inDataSize < sizeof(AudioObjectID)) {
            *outDataSize = 0;
            return 0;
        }
        *((AudioObjectID*)outData) = kObjectID_Device;
        *outDataSize = sizeof(AudioObjectID);
        return 0;
    case kAudioPlugInPropertyTranslateUIDToDevice: {
        CFStringRef uid;
        if (inDataSize < sizeof(AudioObjectID)) return kAudioHardwareBadPropertySizeError;
        if (inQualifierDataSize != sizeof(CFStringRef) || inQualifierData == NULL) return kAudioHardwareBadPropertySizeError;
        *((AudioObjectID*)outData) = kAudioObjectUnknown;
        uid = MakeCFString(gDevice_UID);
        if (uid != NULL) {
            if (CFEqual(*((const CFStringRef*)inQualifierData), uid)) {
                *((AudioObjectID*)outData) = kObjectID_Device;
            }
            CFRelease(uid);
        }
        *outDataSize = sizeof(AudioObjectID);
        return 0;
    }
    case kAudioPlugInPropertyResourceBundle:
        if (inDataSize < sizeof(CFStringRef)) return kAudioHardwareBadPropertySizeError;
        *((CFStringRef*)outData) = CFSTR("");
        *outDataSize = sizeof(CFStringRef);
        return 0;
    default:
        return kAudioHardwareUnknownPropertyError;
    }
}

static Boolean Device_HasProperty(const AudioObjectPropertyAddress* a) {
    switch (a->mSelector) {
    case kAudioObjectPropertyBaseClass:
    case kAudioObjectPropertyClass:
    case kAudioObjectPropertyOwner:
    case kAudioObjectPropertyName:
    case kAudioObjectPropertyManufacturer:
    case kAudioObjectPropertyOwnedObjects:
    case kAudioDevicePropertyDeviceUID:
    case kAudioDevicePropertyModelUID:
    case kAudioDevicePropertyTransportType:
    case kAudioDevicePropertyRelatedDevices:
    case kAudioDevicePropertyClockDomain:
    case kAudioDevicePropertyDeviceIsAlive:
    case kAudioDevicePropertyDeviceIsRunning:
    case kAudioDevicePropertyDeviceCanBeDefaultDevice:
    case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice:
    case kAudioDevicePropertyLatency:
    case kAudioDevicePropertyStreams:
    case kAudioObjectPropertyControlList:
    case kAudioDevicePropertySafetyOffset:
    case kAudioDevicePropertyNominalSampleRate:
    case kAudioDevicePropertyAvailableNominalSampleRates:
    case kAudioDevicePropertyIsHidden:
    case kAudioDevicePropertyZeroTimeStampPeriod:
    case kAudioDevicePropertyClockIsStable:
    case kAudioDevicePropertyClockAlgorithm:
        return true;
    case kAudioDevicePropertyPreferredChannelsForStereo:
    case kAudioDevicePropertyPreferredChannelLayout:
        return a->mScope == kAudioObjectPropertyScopeOutput ||
               a->mScope == kAudioObjectPropertyScopeInput;
    default:
        return false;
    }
}

static UInt32 Device_StreamsForScope(AudioObjectPropertyScope scope, AudioObjectID* out, UInt32 max) {
    UInt32 n = 0;
    if ((scope == kAudioObjectPropertyScopeGlobal || scope == kAudioObjectPropertyScopeOutput) && n < max) {
        out[n++] = kObjectID_Stream_Output;
    }
    if ((scope == kAudioObjectPropertyScopeGlobal || scope == kAudioObjectPropertyScopeInput) && n < max) {
        out[n++] = kObjectID_Stream_Input;
    }
    return n;
}

static OSStatus Device_GetPropertyDataSize(const AudioObjectPropertyAddress* a, UInt32 inQualifierDataSize, const void* inQualifierData, UInt32* outDataSize) {
    AudioObjectID ids[2];
    uint32_t rates[7];
    (void)inQualifierDataSize; (void)inQualifierData;
    switch (a->mSelector) {
    case kAudioObjectPropertyBaseClass:
    case kAudioObjectPropertyClass:
        *outDataSize = sizeof(AudioClassID); return 0;
    case kAudioObjectPropertyOwner:
        *outDataSize = sizeof(AudioObjectID); return 0;
    case kAudioObjectPropertyName:
    case kAudioObjectPropertyManufacturer:
    case kAudioDevicePropertyDeviceUID:
    case kAudioDevicePropertyModelUID:
        *outDataSize = sizeof(CFStringRef); return 0;
    case kAudioObjectPropertyOwnedObjects:
    case kAudioDevicePropertyStreams:
        *outDataSize = Device_StreamsForScope(a->mScope, ids, 2) * sizeof(AudioObjectID); return 0;
    case kAudioDevicePropertyRelatedDevices:
        *outDataSize = sizeof(AudioObjectID); return 0;
    case kAudioDevicePropertyTransportType:
    case kAudioDevicePropertyClockDomain:
    case kAudioDevicePropertyDeviceIsAlive:
    case kAudioDevicePropertyDeviceIsRunning:
    case kAudioDevicePropertyDeviceCanBeDefaultDevice:
    case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice:
    case kAudioDevicePropertyLatency:
    case kAudioDevicePropertySafetyOffset:
    case kAudioDevicePropertyIsHidden:
    case kAudioDevicePropertyZeroTimeStampPeriod:
    case kAudioDevicePropertyClockIsStable:
    case kAudioDevicePropertyClockAlgorithm:
        *outDataSize = sizeof(UInt32); return 0;
    case kAudioObjectPropertyControlList:
        *outDataSize = 0; return 0;
    case kAudioDevicePropertyNominalSampleRate:
        *outDataSize = sizeof(Float64); return 0;
    case kAudioDevicePropertyAvailableNominalSampleRates:
        *outDataSize = asfw_hal_rates_from_caps(gDevice_RateCaps, rates, 7) * sizeof(AudioValueRange); return 0;
    case kAudioDevicePropertyPreferredChannelsForStereo:
        *outDataSize = 2 * sizeof(UInt32); return 0;
    case kAudioDevicePropertyPreferredChannelLayout:
        *outDataSize = offsetof(AudioChannelLayout, mChannelDescriptions) + 2 * sizeof(AudioChannelDescription); return 0;
    default:
        return kAudioHardwareUnknownPropertyError;
    }
}

static OSStatus Device_GetPropertyData(const AudioObjectPropertyAddress* a, UInt32 inQualifierDataSize, const void* inQualifierData, UInt32 inDataSize, UInt32* outDataSize, void* outData) {
    (void)inQualifierDataSize; (void)inQualifierData;
    switch (a->mSelector) {
    case kAudioObjectPropertyBaseClass:
        if (inDataSize < sizeof(AudioClassID)) return kAudioHardwareBadPropertySizeError;
        *((AudioClassID*)outData) = kAudioObjectClassID; *outDataSize = sizeof(AudioClassID); return 0;
    case kAudioObjectPropertyClass:
        if (inDataSize < sizeof(AudioClassID)) return kAudioHardwareBadPropertySizeError;
        *((AudioClassID*)outData) = kAudioDeviceClassID; *outDataSize = sizeof(AudioClassID); return 0;
    case kAudioObjectPropertyOwner:
        if (inDataSize < sizeof(AudioObjectID)) return kAudioHardwareBadPropertySizeError;
        *((AudioObjectID*)outData) = kObjectID_PlugIn; *outDataSize = sizeof(AudioObjectID); return 0;
    case kAudioObjectPropertyName:
        if (inDataSize < sizeof(CFStringRef)) return kAudioHardwareBadPropertySizeError;
        pthread_mutex_lock(&gStateMutex);
        *((CFStringRef*)outData) = MakeCFString(gDevice_Name);
        pthread_mutex_unlock(&gStateMutex);
        *outDataSize = sizeof(CFStringRef); return 0;
    case kAudioObjectPropertyManufacturer:
        if (inDataSize < sizeof(CFStringRef)) return kAudioHardwareBadPropertySizeError;
        pthread_mutex_lock(&gStateMutex);
        *((CFStringRef*)outData) = MakeCFString(gDevice_Vendor);
        pthread_mutex_unlock(&gStateMutex);
        *outDataSize = sizeof(CFStringRef); return 0;
    case kAudioObjectPropertyOwnedObjects:
    case kAudioDevicePropertyStreams: {
        AudioObjectID ids[2];
        UInt32 n = Device_StreamsForScope(a->mScope, ids, 2);
        UInt32 fit = inDataSize / sizeof(AudioObjectID);
        if (fit < n) n = fit;
        memcpy(outData, ids, n * sizeof(AudioObjectID));
        *outDataSize = n * sizeof(AudioObjectID);
        return 0;
    }
    case kAudioDevicePropertyDeviceUID:
        if (inDataSize < sizeof(CFStringRef)) return kAudioHardwareBadPropertySizeError;
        pthread_mutex_lock(&gStateMutex);
        *((CFStringRef*)outData) = MakeCFString(gDevice_UID);
        pthread_mutex_unlock(&gStateMutex);
        *outDataSize = sizeof(CFStringRef); return 0;
    case kAudioDevicePropertyModelUID:
        if (inDataSize < sizeof(CFStringRef)) return kAudioHardwareBadPropertySizeError;
        pthread_mutex_lock(&gStateMutex);
        *((CFStringRef*)outData) = MakeCFString(gDevice_ModelUID);
        pthread_mutex_unlock(&gStateMutex);
        *outDataSize = sizeof(CFStringRef); return 0;
    case kAudioDevicePropertyTransportType:
        if (inDataSize < sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
        *((UInt32*)outData) = kAudioDeviceTransportTypeFireWire; *outDataSize = sizeof(UInt32); return 0;
    case kAudioDevicePropertyRelatedDevices:
        if (inDataSize < sizeof(AudioObjectID)) { *outDataSize = 0; return 0; }
        *((AudioObjectID*)outData) = kObjectID_Device; *outDataSize = sizeof(AudioObjectID); return 0;
    case kAudioDevicePropertyClockDomain:
        if (inDataSize < sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
        *((UInt32*)outData) = 0; *outDataSize = sizeof(UInt32); return 0;
    case kAudioDevicePropertyDeviceIsAlive:
        if (inDataSize < sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
        *((UInt32*)outData) = 1; *outDataSize = sizeof(UInt32); return 0;
    case kAudioDevicePropertyDeviceIsRunning:
        if (inDataSize < sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
        pthread_mutex_lock(&gStateMutex);
        *((UInt32*)outData) = gDevice_IOIsRunning > 0 ? 1 : 0;
        pthread_mutex_unlock(&gStateMutex);
        *outDataSize = sizeof(UInt32); return 0;
    case kAudioDevicePropertyDeviceCanBeDefaultDevice:
    case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice:
        if (inDataSize < sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
        *((UInt32*)outData) = 1; *outDataSize = sizeof(UInt32); return 0;
    case kAudioDevicePropertyLatency:
        if (inDataSize < sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
        *((UInt32*)outData) = a->mScope == kAudioObjectPropertyScopeInput ? gDevice_InLatency : gDevice_OutLatency;
        *outDataSize = sizeof(UInt32); return 0;
    case kAudioDevicePropertySafetyOffset:
        if (inDataSize < sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
        *((UInt32*)outData) = a->mScope == kAudioObjectPropertyScopeInput ? gDevice_InSafety : gDevice_OutSafety;
        *outDataSize = sizeof(UInt32); return 0;
    case kAudioObjectPropertyControlList:
        *outDataSize = 0; return 0;
    case kAudioDevicePropertyNominalSampleRate:
        if (inDataSize < sizeof(Float64)) return kAudioHardwareBadPropertySizeError;
        pthread_mutex_lock(&gStateMutex);
        *((Float64*)outData) = gDevice_SampleRate;
        pthread_mutex_unlock(&gStateMutex);
        *outDataSize = sizeof(Float64); return 0;
    case kAudioDevicePropertyAvailableNominalSampleRates: {
        uint32_t rates[7];
        uint32_t n = asfw_hal_rates_from_caps(gDevice_RateCaps, rates, 7);
        UInt32 fit = inDataSize / sizeof(AudioValueRange);
        AudioValueRange* out = (AudioValueRange*)outData;
        uint32_t i;
        if (fit < n) n = fit;
        for (i = 0; i < n; ++i) {
            out[i].mMinimum = (Float64)rates[i];
            out[i].mMaximum = (Float64)rates[i];
        }
        *outDataSize = n * sizeof(AudioValueRange);
        return 0;
    }
    case kAudioDevicePropertyIsHidden:
        if (inDataSize < sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
        *((UInt32*)outData) = 0; *outDataSize = sizeof(UInt32); return 0;
    case kAudioDevicePropertyPreferredChannelsForStereo:
        if (inDataSize < 2 * sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
        ((UInt32*)outData)[0] = 1; ((UInt32*)outData)[1] = 2; *outDataSize = 2 * sizeof(UInt32); return 0;
    case kAudioDevicePropertyPreferredChannelLayout: {
        UInt32 need = offsetof(AudioChannelLayout, mChannelDescriptions) + 2 * sizeof(AudioChannelDescription);
        AudioChannelLayout* layout = (AudioChannelLayout*)outData;
        if (inDataSize < need) return kAudioHardwareBadPropertySizeError;
        layout->mChannelLayoutTag = kAudioChannelLayoutTag_UseChannelDescriptions;
        layout->mChannelBitmap = 0;
        layout->mNumberChannelDescriptions = 2;
        memset(layout->mChannelDescriptions, 0, 2 * sizeof(AudioChannelDescription));
        layout->mChannelDescriptions[0].mChannelLabel = kAudioChannelLabel_Left;
        layout->mChannelDescriptions[1].mChannelLabel = kAudioChannelLabel_Right;
        *outDataSize = need;
        return 0;
    }
    case kAudioDevicePropertyZeroTimeStampPeriod:
        if (inDataSize < sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
        *((UInt32*)outData) = gDevice_ZTSPeriod; *outDataSize = sizeof(UInt32); return 0;
    case kAudioDevicePropertyClockIsStable:
        if (inDataSize < sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
        *((UInt32*)outData) = 1; *outDataSize = sizeof(UInt32); return 0;
    case kAudioDevicePropertyClockAlgorithm:
        if (inDataSize < sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
        *((UInt32*)outData) = kAudioDeviceClockAlgorithmSimpleIIR; *outDataSize = sizeof(UInt32); return 0;
    default:
        return kAudioHardwareUnknownPropertyError;
    }
}

static OSStatus Device_SetPropertyData(const AudioObjectPropertyAddress* a, UInt32 inDataSize, const void* inData) {
    switch (a->mSelector) {
    case kAudioDevicePropertyNominalSampleRate: {
        Float64 newRate;
        Boolean request = false;
        if (inDataSize != sizeof(Float64)) return kAudioHardwareBadPropertySizeError;
        newRate = *((const Float64*)inData);
        if (!RateSupported(newRate)) return kAudioHardwareIllegalOperationError;
        pthread_mutex_lock(&gStateMutex);
        if (newRate != gDevice_SampleRate && gDevice_PendingRate == 0) {
            gDevice_PendingRate = (UInt64)newRate;
            request = true;
        }
        pthread_mutex_unlock(&gStateMutex);
        if (request && gPlugIn_Host != NULL) {
            gPlugIn_Host->RequestDeviceConfigurationChange(gPlugIn_Host, kObjectID_Device, (UInt64)newRate, NULL);
        }
        return 0;
    }
    default:
        return kAudioHardwareUnknownPropertyError;
    }
}

static Boolean Stream_HasProperty(const AudioObjectPropertyAddress* a) {
    switch (a->mSelector) {
    case kAudioObjectPropertyBaseClass:
    case kAudioObjectPropertyClass:
    case kAudioObjectPropertyOwner:
    case kAudioStreamPropertyIsActive:
    case kAudioStreamPropertyDirection:
    case kAudioStreamPropertyTerminalType:
    case kAudioStreamPropertyStartingChannel:
    case kAudioStreamPropertyLatency:
    case kAudioStreamPropertyVirtualFormat:
    case kAudioStreamPropertyPhysicalFormat:
    case kAudioStreamPropertyAvailableVirtualFormats:
    case kAudioStreamPropertyAvailablePhysicalFormats:
        return true;
    default:
        return false;
    }
}

static UInt32 Stream_Channels(AudioObjectID stream) {
    return stream == kObjectID_Stream_Input ? gDevice_InChannels : gDevice_OutChannels;
}

static OSStatus Stream_GetPropertyDataSize(AudioObjectID stream, const AudioObjectPropertyAddress* a, UInt32* outDataSize) {
    uint32_t rates[7];
    (void)stream;
    switch (a->mSelector) {
    case kAudioObjectPropertyBaseClass:
    case kAudioObjectPropertyClass:
        *outDataSize = sizeof(AudioClassID); return 0;
    case kAudioObjectPropertyOwner:
        *outDataSize = sizeof(AudioObjectID); return 0;
    case kAudioStreamPropertyIsActive:
    case kAudioStreamPropertyDirection:
    case kAudioStreamPropertyTerminalType:
    case kAudioStreamPropertyStartingChannel:
    case kAudioStreamPropertyLatency:
        *outDataSize = sizeof(UInt32); return 0;
    case kAudioStreamPropertyVirtualFormat:
    case kAudioStreamPropertyPhysicalFormat:
        *outDataSize = sizeof(AudioStreamBasicDescription); return 0;
    case kAudioStreamPropertyAvailableVirtualFormats:
    case kAudioStreamPropertyAvailablePhysicalFormats:
        *outDataSize = asfw_hal_rates_from_caps(gDevice_RateCaps, rates, 7) * sizeof(AudioStreamRangedDescription); return 0;
    default:
        return kAudioHardwareUnknownPropertyError;
    }
}

static OSStatus Stream_GetPropertyData(AudioObjectID stream, const AudioObjectPropertyAddress* a, UInt32 inDataSize, UInt32* outDataSize, void* outData) {
    switch (a->mSelector) {
    case kAudioObjectPropertyBaseClass:
        if (inDataSize < sizeof(AudioClassID)) return kAudioHardwareBadPropertySizeError;
        *((AudioClassID*)outData) = kAudioObjectClassID; *outDataSize = sizeof(AudioClassID); return 0;
    case kAudioObjectPropertyClass:
        if (inDataSize < sizeof(AudioClassID)) return kAudioHardwareBadPropertySizeError;
        *((AudioClassID*)outData) = kAudioStreamClassID; *outDataSize = sizeof(AudioClassID); return 0;
    case kAudioObjectPropertyOwner:
        if (inDataSize < sizeof(AudioObjectID)) return kAudioHardwareBadPropertySizeError;
        *((AudioObjectID*)outData) = kObjectID_Device; *outDataSize = sizeof(AudioObjectID); return 0;
    case kAudioStreamPropertyIsActive:
        if (inDataSize < sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
        *((UInt32*)outData) = 1; *outDataSize = sizeof(UInt32); return 0;
    case kAudioStreamPropertyDirection:
        if (inDataSize < sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
        *((UInt32*)outData) = stream == kObjectID_Stream_Input ? 1 : 0; *outDataSize = sizeof(UInt32); return 0;
    case kAudioStreamPropertyTerminalType:
        if (inDataSize < sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
        *((UInt32*)outData) = kAudioStreamTerminalTypeLine; *outDataSize = sizeof(UInt32); return 0;
    case kAudioStreamPropertyStartingChannel:
        if (inDataSize < sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
        *((UInt32*)outData) = 1; *outDataSize = sizeof(UInt32); return 0;
    case kAudioStreamPropertyLatency:
        if (inDataSize < sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
        *((UInt32*)outData) = 0; *outDataSize = sizeof(UInt32); return 0;
    case kAudioStreamPropertyVirtualFormat:
    case kAudioStreamPropertyPhysicalFormat:
        if (inDataSize < sizeof(AudioStreamBasicDescription)) return kAudioHardwareBadPropertySizeError;
        pthread_mutex_lock(&gStateMutex);
        FillFormat((AudioStreamBasicDescription*)outData, gDevice_SampleRate, Stream_Channels(stream));
        pthread_mutex_unlock(&gStateMutex);
        *outDataSize = sizeof(AudioStreamBasicDescription); return 0;
    case kAudioStreamPropertyAvailableVirtualFormats:
    case kAudioStreamPropertyAvailablePhysicalFormats: {
        uint32_t rates[7];
        uint32_t n = asfw_hal_rates_from_caps(gDevice_RateCaps, rates, 7);
        UInt32 fit = inDataSize / sizeof(AudioStreamRangedDescription);
        AudioStreamRangedDescription* out = (AudioStreamRangedDescription*)outData;
        uint32_t i;
        if (fit < n) n = fit;
        for (i = 0; i < n; ++i) {
            FillFormat(&out[i].mFormat, (Float64)rates[i], Stream_Channels(stream));
            out[i].mSampleRateRange.mMinimum = (Float64)rates[i];
            out[i].mSampleRateRange.mMaximum = (Float64)rates[i];
        }
        *outDataSize = n * sizeof(AudioStreamRangedDescription);
        return 0;
    }
    default:
        return kAudioHardwareUnknownPropertyError;
    }
}

static OSStatus Stream_SetPropertyData(AudioObjectID stream, const AudioObjectPropertyAddress* a, UInt32 inDataSize, const void* inData) {
    switch (a->mSelector) {
    case kAudioStreamPropertyVirtualFormat:
    case kAudioStreamPropertyPhysicalFormat: {
        const AudioStreamBasicDescription* f;
        Boolean request = false;
        if (inDataSize != sizeof(AudioStreamBasicDescription)) return kAudioHardwareBadPropertySizeError;
        f = (const AudioStreamBasicDescription*)inData;
        if (f->mFormatID != kAudioFormatLinearPCM || (f->mFormatFlags & kAudioFormatFlagIsFloat) == 0 ||
            f->mBitsPerChannel != 32 || f->mChannelsPerFrame != Stream_Channels(stream)) {
            return kAudioDeviceUnsupportedFormatError;
        }
        if (!RateSupported(f->mSampleRate)) return kAudioDeviceUnsupportedFormatError;
        pthread_mutex_lock(&gStateMutex);
        if (f->mSampleRate != gDevice_SampleRate && gDevice_PendingRate == 0) {
            gDevice_PendingRate = (UInt64)f->mSampleRate;
            request = true;
        }
        pthread_mutex_unlock(&gStateMutex);
        if (request && gPlugIn_Host != NULL) {
            gPlugIn_Host->RequestDeviceConfigurationChange(gPlugIn_Host, kObjectID_Device, (UInt64)f->mSampleRate, NULL);
        }
        return 0;
    }
    default:
        return kAudioHardwareUnknownPropertyError;
    }
}

static Boolean ASP_HasProperty(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID, pid_t inClientProcessID, const AudioObjectPropertyAddress* inAddress) {
    (void)inClientProcessID;
    if (inDriver != gDriverRef || inAddress == NULL) return false;
    switch (inObjectID) {
    case kObjectID_PlugIn: return PlugIn_HasProperty(inAddress);
    case kObjectID_Device: return Device_HasProperty(inAddress);
    case kObjectID_Stream_Output:
    case kObjectID_Stream_Input: return Stream_HasProperty(inAddress);
    default: return false;
    }
}

static OSStatus ASP_IsPropertySettable(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID, pid_t inClientProcessID, const AudioObjectPropertyAddress* inAddress, Boolean* outIsSettable) {
    (void)inClientProcessID;
    if (inDriver != gDriverRef) return kAudioHardwareBadObjectError;
    if (inAddress == NULL || outIsSettable == NULL) return kAudioHardwareIllegalOperationError;
    if (!ASP_HasProperty(inDriver, inObjectID, inClientProcessID, inAddress)) return kAudioHardwareUnknownPropertyError;
    *outIsSettable = false;
    if (inObjectID == kObjectID_Device && inAddress->mSelector == kAudioDevicePropertyNominalSampleRate) {
        *outIsSettable = true;
    }
    if ((inObjectID == kObjectID_Stream_Output || inObjectID == kObjectID_Stream_Input) &&
        (inAddress->mSelector == kAudioStreamPropertyVirtualFormat || inAddress->mSelector == kAudioStreamPropertyPhysicalFormat)) {
        *outIsSettable = true;
    }
    return 0;
}

static OSStatus ASP_GetPropertyDataSize(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID, pid_t inClientProcessID, const AudioObjectPropertyAddress* inAddress, UInt32 inQualifierDataSize, const void* inQualifierData, UInt32* outDataSize) {
    (void)inClientProcessID;
    if (inDriver != gDriverRef) return kAudioHardwareBadObjectError;
    if (inAddress == NULL || outDataSize == NULL) return kAudioHardwareIllegalOperationError;
    switch (inObjectID) {
    case kObjectID_PlugIn: return PlugIn_GetPropertyDataSize(inAddress, inQualifierDataSize, inQualifierData, outDataSize);
    case kObjectID_Device: return Device_GetPropertyDataSize(inAddress, inQualifierDataSize, inQualifierData, outDataSize);
    case kObjectID_Stream_Output:
    case kObjectID_Stream_Input: return Stream_GetPropertyDataSize(inObjectID, inAddress, outDataSize);
    default: return kAudioHardwareBadObjectError;
    }
}

static OSStatus ASP_GetPropertyData(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID, pid_t inClientProcessID, const AudioObjectPropertyAddress* inAddress, UInt32 inQualifierDataSize, const void* inQualifierData, UInt32 inDataSize, UInt32* outDataSize, void* outData) {
    (void)inClientProcessID;
    if (inDriver != gDriverRef) return kAudioHardwareBadObjectError;
    if (inAddress == NULL || outDataSize == NULL || outData == NULL) return kAudioHardwareIllegalOperationError;
    switch (inObjectID) {
    case kObjectID_PlugIn: return PlugIn_GetPropertyData(inAddress, inQualifierDataSize, inQualifierData, inDataSize, outDataSize, outData);
    case kObjectID_Device: return Device_GetPropertyData(inAddress, inQualifierDataSize, inQualifierData, inDataSize, outDataSize, outData);
    case kObjectID_Stream_Output:
    case kObjectID_Stream_Input: return Stream_GetPropertyData(inObjectID, inAddress, inDataSize, outDataSize, outData);
    default: return kAudioHardwareBadObjectError;
    }
}

static OSStatus ASP_SetPropertyData(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID, pid_t inClientProcessID, const AudioObjectPropertyAddress* inAddress, UInt32 inQualifierDataSize, const void* inQualifierData, UInt32 inDataSize, const void* inData) {
    (void)inClientProcessID; (void)inQualifierDataSize; (void)inQualifierData;
    if (inDriver != gDriverRef) return kAudioHardwareBadObjectError;
    if (inAddress == NULL || inData == NULL) return kAudioHardwareIllegalOperationError;
    switch (inObjectID) {
    case kObjectID_Device: return Device_SetPropertyData(inAddress, inDataSize, inData);
    case kObjectID_Stream_Output:
    case kObjectID_Stream_Input: return Stream_SetPropertyData(inObjectID, inAddress, inDataSize, inData);
    case kObjectID_PlugIn: return kAudioHardwareUnknownPropertyError;
    default: return kAudioHardwareBadObjectError;
    }
}

/* ------------------------------------------------------------------- IO */

static OSStatus ASP_StartIO(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID) {
    OSStatus theAnswer = 0;
    int r;
    (void)inClientID;
    if (inDriver != gDriverRef) return kAudioHardwareBadObjectError;
    if (inDeviceObjectID != kObjectID_Device) return kAudioHardwareBadObjectError;
    pthread_mutex_lock(&gStateMutex);
    if (gDevice_IOIsRunning == UINT32_MAX) {
        theAnswer = kAudioHardwareIllegalOperationError;
    } else if (gDevice_IOIsRunning == 0) {
        r = asfw_hal_client_start_io(gClient);
        if (r == ASFW_HAL_OK) {
            RefreshFromDaemon();
            asfw_hal_zts_reset(&gZts, gClient, gDevice_ZTSPeriod, (uint32_t)gDevice_SampleRate);
            gDevice_IOIsRunning = 1;
            Log("IO started");
        } else if (r == ASFW_HAL_ERR_BUSY) {
            theAnswer = kAudioDevicePermissionsError;
            Log("IO refused: another client holds the device");
        } else {
            /* Daemon unreachable: run on the host-clock fallback so the
             * system keeps a working (silent) default device. */
            asfw_hal_zts_reset(&gZts, gClient, gDevice_ZTSPeriod, (uint32_t)gDevice_SampleRate);
            gDevice_IOIsRunning = 1;
            Log("IO started without the daemon (free-running, silent)");
        }
    } else {
        ++gDevice_IOIsRunning;
    }
    pthread_mutex_unlock(&gStateMutex);
    return theAnswer;
}

static OSStatus ASP_StopIO(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID) {
    OSStatus theAnswer = 0;
    (void)inClientID;
    if (inDriver != gDriverRef) return kAudioHardwareBadObjectError;
    if (inDeviceObjectID != kObjectID_Device) return kAudioHardwareBadObjectError;
    pthread_mutex_lock(&gStateMutex);
    if (gDevice_IOIsRunning == 0) {
        theAnswer = kAudioHardwareIllegalOperationError;
    } else if (gDevice_IOIsRunning == 1) {
        gDevice_IOIsRunning = 0;
        (void)asfw_hal_client_stop_io(gClient);
        Log("IO stopped");
    } else {
        --gDevice_IOIsRunning;
    }
    pthread_mutex_unlock(&gStateMutex);
    return theAnswer;
}

static OSStatus ASP_GetZeroTimeStamp(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID, Float64* outSampleTime, UInt64* outHostTime, UInt64* outSeed) {
    (void)inClientID;
    if (inDriver != gDriverRef) return kAudioHardwareBadObjectError;
    if (inDeviceObjectID != kObjectID_Device) return kAudioHardwareBadObjectError;
    if (outSampleTime == NULL || outHostTime == NULL || outSeed == NULL) return kAudioHardwareIllegalOperationError;
    asfw_hal_zts_get(&gZts, gClient, asfw_hal_client_now(), outSampleTime, outHostTime, outSeed);
    return 0;
}

static OSStatus ASP_WillDoIOOperation(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID, UInt32 inOperationID, Boolean* outWillDo, Boolean* outWillDoInPlace) {
    Boolean willDo = false;
    Boolean inPlace = true;
    (void)inClientID;
    if (inDriver != gDriverRef) return kAudioHardwareBadObjectError;
    if (inDeviceObjectID != kObjectID_Device) return kAudioHardwareBadObjectError;
    switch (inOperationID) {
    case kAudioServerPlugInIOOperationReadInput:
    case kAudioServerPlugInIOOperationWriteMix:
        willDo = true;
        break;
    default:
        break;
    }
    if (outWillDo != NULL) *outWillDo = willDo;
    if (outWillDoInPlace != NULL) *outWillDoInPlace = inPlace;
    return 0;
}

static OSStatus ASP_BeginIOOperation(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID, UInt32 inOperationID, UInt32 inIOBufferFrameSize, const AudioServerPlugInIOCycleInfo* inIOCycleInfo) {
    (void)inClientID; (void)inOperationID; (void)inIOBufferFrameSize; (void)inIOCycleInfo;
    if (inDriver != gDriverRef) return kAudioHardwareBadObjectError;
    if (inDeviceObjectID != kObjectID_Device) return kAudioHardwareBadObjectError;
    return 0;
}

static OSStatus ASP_DoIOOperation(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, AudioObjectID inStreamObjectID, UInt32 inClientID, UInt32 inOperationID, UInt32 inIOBufferFrameSize, const AudioServerPlugInIOCycleInfo* inIOCycleInfo, void* ioMainBuffer, void* ioSecondaryBuffer) {
    (void)inClientID; (void)ioSecondaryBuffer;
    if (inDriver != gDriverRef) return kAudioHardwareBadObjectError;
    if (inDeviceObjectID != kObjectID_Device) return kAudioHardwareBadObjectError;
    if (inIOCycleInfo == NULL || ioMainBuffer == NULL) return kAudioHardwareIllegalOperationError;
    switch (inOperationID) {
    case kAudioServerPlugInIOOperationReadInput:
        if (inStreamObjectID == kObjectID_Stream_Input) {
            (void)asfw_hal_client_read_input_f32(gClient, (int64_t)inIOCycleInfo->mInputTime.mSampleTime, inIOBufferFrameSize, (float*)ioMainBuffer);
        }
        break;
    case kAudioServerPlugInIOOperationWriteMix:
        if (inStreamObjectID == kObjectID_Stream_Output) {
            (void)asfw_hal_client_write_output_f32(gClient, (int64_t)inIOCycleInfo->mOutputTime.mSampleTime, inIOBufferFrameSize, (const float*)ioMainBuffer);
        }
        break;
    default:
        break;
    }
    return 0;
}

static OSStatus ASP_EndIOOperation(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID, UInt32 inOperationID, UInt32 inIOBufferFrameSize, const AudioServerPlugInIOCycleInfo* inIOCycleInfo) {
    (void)inClientID; (void)inOperationID; (void)inIOBufferFrameSize; (void)inIOCycleInfo;
    if (inDriver != gDriverRef) return kAudioHardwareBadObjectError;
    if (inDeviceObjectID != kObjectID_Device) return kAudioHardwareBadObjectError;
    return 0;
}
