/* SPDX-License-Identifier: Apache-2.0
 * Copyright (c) 2026 ASFireWire Project
 *
 * asfwhal_ahp.c -- the Mac OS X 10.6 (and 10.5) AudioHardwarePlugIn shim
 * (BUILD_PLAN.md "M2.8 plan", decisions 10-11). The classic per-process
 * HAL plug-in: it instantiates inside EVERY audio client, owns the clock
 * and the IO thread itself and calls each client IOProc (the reference is
 * Apple's HPBase, references/CoreAudio-HAL-samples/CoreAudioSDK/HAL/HPBase,
 * esp. HP_HardwarePlugInInterface.cpp for the COM table and HP_IOThread.cpp
 * for the anchor + frame-counter IO cycle, SHP_Device.cpp for the time
 * services -- behavioral reference only, this file is written fresh in C).
 *
 * The device is asfwaudiod's: IO reads/writes the shared rings, the IO
 * thread paces itself from the daemon's anchor (FFADO's computed-absolute-
 * sleep precedent: no per-period IPC), GetCurrentTime / TranslateTime
 * interpolate from the same map with a measured rate scalar. One process
 * at a time may run IO (the daemon's START_IO exclusivity, decision 11):
 * a second process gets kAudioDevicePermissionsError, the hog-mode error.
 *
 * Toolchain contract: C99 for the system gcc 4.2, zero MacPorts runtime
 * dependencies (this code loads into every audio process on the machine),
 * ppc-only by default (10.6/PPC has no 64-bit userland); a 10.5 ppc64
 * slice is an ARCHFLAGS override (interface v4 is what 64-bit clients
 * require, SampleHardwarePlugIn ReadMe.txt:16).
 */

#include <CoreAudio/AudioHardwarePlugIn.h>
#include <CoreFoundation/CoreFoundation.h>

#include <mach/mach.h>
#include <mach/mach_time.h>
#include <mach/thread_act.h>
#include <mach/thread_policy.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <syslog.h>
#include <unistd.h>

#include "../client/asfw_hal_client.h"
#include "../shared/asfw_hal_proto.h"

/* 10.6's AudioHardware.h predates the kAudioObjectPropertyScope* spellings
 * (they arrived with 10.7); the device-scoped names are the same values. */
#ifndef kAudioObjectPropertyScopeOutput
#define kAudioObjectPropertyScopeOutput kAudioDevicePropertyScopeOutput
#endif
#ifndef kAudioObjectPropertyScopeInput
#define kAudioObjectPropertyScopeInput kAudioDevicePropertyScopeInput
#endif

#define ASFW_AHP_MAX_PROCS 16
#define ASFW_AHP_MAX_BUFFER_FRAMES 4096
#define ASFW_AHP_MIN_BUFFER_FRAMES 32
#define ASFW_AHP_DEFAULT_BUFFER_FRAMES 512
#define ASFW_AHP_MAX_CHANNELS 16

/* ------------------------------------------------------------- objects */

typedef struct {
    AudioHardwarePlugInInterface* vtable; /* first: the COM contract */
    CFUUIDRef factoryID;
    UInt32 refCount;
} PlugInObject;

typedef struct {
    AudioDeviceIOProc proc;
    void* clientData;
    AudioDeviceIOProcID procID;
    Boolean inUse;
    Boolean started;
    AudioBufferList* outputList; /* one buffer, interleaved Float32 */
} IOProcEntry;

/* Recursive, like HPBase's device mutex: the HAL calls back into the
 * property handlers on the same thread from inside AudioObjectCreate /
 * AudioObjectsPublishedAndDied / AudioObjectPropertiesChanged, and a client
 * may call the device from inside its IOProc. */
static pthread_mutex_t gLock;

static void InitLock(void) __attribute__((constructor));
static void InitLock(void) {
    pthread_mutexattr_t attr;
    pthread_mutexattr_init(&attr);
    pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&gLock, &attr);
    pthread_mutexattr_destroy(&attr);
}
static PlugInObject* gPlugIn = NULL;
static AudioObjectID gPlugInID = kAudioObjectUnknown;
static AudioObjectID gDeviceID = kAudioObjectUnknown;
static AudioObjectID gOutStreamID = kAudioObjectUnknown;
static AudioObjectID gInStreamID = kAudioObjectUnknown;

static asfw_hal_client_t* gClient = NULL;
static asfw_hal_zts_t gZts;

static Float64 gRate = 48000.0;
static UInt32 gOutChannels = 2;
static UInt32 gInChannels = 2;
static UInt32 gRateCaps = 0;
static UInt32 gOutLatency = 4096;
static UInt32 gInLatency = 300;
static UInt32 gOutSafety = 512;
static UInt32 gInSafety = 512;
static UInt32 gBufferFrames = ASFW_AHP_DEFAULT_BUFFER_FRAMES;
static char gName[64] = "FireWire audio";
static char gVendor[64] = "ASFW";
static char gModel[64] = "legacyhal";
/* One fixed UID. The default device is arbitrated by coreaudiod, which
 * matches the UID an application sets against the devices of its own plug-in
 * instance; a UID that depends on whether the daemon or the device was up
 * when a process loaded the plug-in never matches across processes. */
static const char gUID[] = "ASFW-DICE";
static char gModelUID[128] = "org.asfw.legacyhal:dice";

/* IO engine */
static IOProcEntry gProcs[ASFW_AHP_MAX_PROCS];
static UInt32 gEngineStarts = 0; /* NULL-proc starts count too (HP semantics) */
static volatile int gEngineRunning = 0;
static volatile int gEngineStop = 0;
static volatile int gEngineResync = 0;
static volatile int gEnginePaused = 0;
static pthread_t gIOThread;
static Boolean gIOThreadValid = false;
static AudioBufferList* gInputList = NULL;
static float* gMixBuffer = NULL;
static UInt32 gOverloads = 0;

/* --------------------------------------------------------------- utils */

static void Log(const char* what) { syslog(LOG_NOTICE, "asfwhal_ahp[%d]: %s", (int)getpid(), what); }

static CFStringRef MakeCFString(const char* s) { return CFStringCreateWithCString(NULL, s, kCFStringEncodingUTF8); }

static void RefreshFromDaemon(void) {
    const volatile struct asfw_hal_control* ctl;
    if (!asfw_hal_client_attached(gClient)) {
        return;
    }
    gOutChannels = asfw_hal_client_out_channels(gClient);
    gInChannels = asfw_hal_client_in_channels(gClient);
    if (gOutChannels > ASFW_AHP_MAX_CHANNELS) gOutChannels = ASFW_AHP_MAX_CHANNELS;
    if (gInChannels > ASFW_AHP_MAX_CHANNELS) gInChannels = ASFW_AHP_MAX_CHANNELS;
    gRateCaps = asfw_hal_client_rate_caps(gClient);
    gRate = (Float64)asfw_hal_client_nominal_rate(gClient);
    ctl = asfw_hal_client_control(gClient);
    if (ctl != NULL) {
        gOutLatency = ctl->out_latency;
        gInLatency = ctl->in_latency;
        gOutSafety = ctl->out_safety;
        gInSafety = ctl->in_safety;
    }
    asfw_hal_client_name(gClient, ASFW_HAL_NAME_NICKNAME, gName, sizeof(gName));
    asfw_hal_client_name(gClient, ASFW_HAL_NAME_VENDOR, gVendor, sizeof(gVendor));
    asfw_hal_client_name(gClient, ASFW_HAL_NAME_MODEL, gModel, sizeof(gModel));
    if (gName[0] == '\0') {
        strncpy(gName, gModel[0] != '\0' ? gModel : "FireWire audio", sizeof(gName) - 1);
    }
    snprintf(gModelUID, sizeof(gModelUID), "org.asfw.legacyhal:%s", gModel);
}

static Boolean RateSupported(Float64 rate) {
    uint32_t rates[7];
    uint32_t n = asfw_hal_rates_from_caps(gRateCaps != 0 ? gRateCaps : asfw_hal_client_rate_caps(gClient), rates, 7);
    uint32_t i;
    for (i = 0; i < n; ++i) {
        if ((Float64)rates[i] == rate) return true;
    }
    return false;
}

static void FillVirtualFormat(AudioStreamBasicDescription* f, Float64 rate, UInt32 channels) {
    memset(f, 0, sizeof(*f));
    f->mSampleRate = rate;
    f->mFormatID = kAudioFormatLinearPCM;
    f->mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagsNativeEndian | kAudioFormatFlagIsPacked;
    f->mBytesPerPacket = channels * 4;
    f->mFramesPerPacket = 1;
    f->mBytesPerFrame = channels * 4;
    f->mChannelsPerFrame = channels;
    f->mBitsPerChannel = 32;
}

/* The physical format: 24-bit samples right-justified in 32-bit words (the
 * AM824 payload width; what the daemon's rings carry). */
static void FillPhysicalFormat(AudioStreamBasicDescription* f, Float64 rate, UInt32 channels) {
    memset(f, 0, sizeof(*f));
    f->mSampleRate = rate;
    f->mFormatID = kAudioFormatLinearPCM;
    f->mFormatFlags = kAudioFormatFlagIsSignedInteger | kAudioFormatFlagsNativeEndian;
    f->mBytesPerPacket = channels * 4;
    f->mFramesPerPacket = 1;
    f->mBytesPerFrame = channels * 4;
    f->mChannelsPerFrame = channels;
    f->mBitsPerChannel = 24;
}

static UInt32 StreamChannels(AudioObjectID stream) { return stream == gInStreamID ? gInChannels : gOutChannels; }

static AudioBufferList* AllocBufferList(UInt32 channels) {
    AudioBufferList* list = (AudioBufferList*)calloc(1, sizeof(AudioBufferList));
    if (list == NULL) return NULL;
    list->mNumberBuffers = 1;
    list->mBuffers[0].mNumberChannels = channels;
    list->mBuffers[0].mDataByteSize = ASFW_AHP_MAX_BUFFER_FRAMES * channels * 4;
    list->mBuffers[0].mData = calloc(ASFW_AHP_MAX_BUFFER_FRAMES * channels, 4);
    if (list->mBuffers[0].mData == NULL) {
        free(list);
        return NULL;
    }
    return list;
}

static void FreeBufferList(AudioBufferList* list) {
    if (list != NULL) {
        free(list->mBuffers[0].mData);
        free(list);
    }
}

/* ---------------------------------------------------------- time services */

/* The current map (daemon live or host fallback) + sample time now. */
static void CurrentMap(uint64_t now, struct asfw_hal_anchor_view* map) { asfw_hal_zts_map(&gZts, gClient, now, map); }

static Float64 RateScalar(const struct asfw_hal_anchor_view* map) {
    Float64 nominal = asfw_hal_client_host_per_second(gClient) / gRate;
    return map->htpf > 0.0 ? nominal / map->htpf : 1.0;
}

static void FillTimeStamp(AudioTimeStamp* ts, const struct asfw_hal_anchor_view* map, Float64 sampleTime) {
    memset(ts, 0, sizeof(*ts));
    ts->mSampleTime = sampleTime;
    ts->mHostTime = asfw_hal_host_for_sample(map, (int64_t)floor(sampleTime));
    ts->mRateScalar = RateScalar(map);
    ts->mFlags = kAudioTimeStampSampleTimeValid | kAudioTimeStampHostTimeValid | kAudioTimeStampRateScalarValid;
}

static OSStatus GetCurrentTimeImpl(AudioTimeStamp* outTime) {
    struct asfw_hal_anchor_view map;
    uint64_t now = mach_absolute_time();
    if (!gEngineRunning) return kAudioHardwareNotRunningError;
    CurrentMap(now, &map);
    memset(outTime, 0, sizeof(*outTime));
    outTime->mHostTime = now;
    outTime->mSampleTime = floor(asfw_hal_sample_for_host(&map, now));
    outTime->mRateScalar = RateScalar(&map);
    outTime->mFlags = kAudioTimeStampSampleTimeValid | kAudioTimeStampHostTimeValid | kAudioTimeStampRateScalarValid;
    return 0;
}

static OSStatus TranslateTimeImpl(const AudioTimeStamp* inTime, AudioTimeStamp* outTime) {
    struct asfw_hal_anchor_view map;
    if ((inTime->mFlags & (kAudioTimeStampSampleTimeValid | kAudioTimeStampHostTimeValid)) == 0) return kAudioHardwareIllegalOperationError;
    if (!gEngineRunning) return kAudioHardwareNotRunningError;
    CurrentMap(mach_absolute_time(), &map);
    if (outTime->mFlags & kAudioTimeStampSampleTimeValid) {
        if (inTime->mFlags & kAudioTimeStampSampleTimeValid) {
            outTime->mSampleTime = inTime->mSampleTime;
        } else {
            outTime->mSampleTime = floor(asfw_hal_sample_for_host(&map, inTime->mHostTime));
        }
    }
    if (outTime->mFlags & kAudioTimeStampHostTimeValid) {
        if (inTime->mFlags & kAudioTimeStampHostTimeValid) {
            outTime->mHostTime = inTime->mHostTime;
        } else {
            outTime->mHostTime = asfw_hal_host_for_sample(&map, (int64_t)floor(inTime->mSampleTime));
        }
    }
    if (outTime->mFlags & kAudioTimeStampRateScalarValid) {
        outTime->mRateScalar = RateScalar(&map);
    }
    return 0;
}

/* ------------------------------------------------------------- IO thread */

static void SetTimeConstraints(void) {
    mach_timebase_info_data_t tb;
    thread_time_constraint_policy_data_t policy;
    double abs_per_ns;
    double periodNs = 1e9 * (double)gBufferFrames / gRate;
    memset(&tb, 0, sizeof(tb));
    mach_timebase_info(&tb);
    abs_per_ns = tb.numer != 0 ? (double)tb.denom / (double)tb.numer : 1.0;
    policy.period = (uint32_t)(periodNs * abs_per_ns);
    policy.computation = (uint32_t)(periodNs * 0.25 * abs_per_ns);
    policy.constraint = (uint32_t)(periodNs * 0.75 * abs_per_ns);
    policy.preemptible = 1;
    (void)thread_policy_set(mach_thread_self(), THREAD_TIME_CONSTRAINT_POLICY, (thread_policy_t)&policy, THREAD_TIME_CONSTRAINT_POLICY_COUNT);
}

static void NotifyProperty(AudioObjectID object, AudioObjectPropertySelector selector, AudioObjectPropertyScope scope) {
    AudioObjectPropertyAddress addr;
    addr.mSelector = selector;
    addr.mScope = scope;
    addr.mElement = kAudioObjectPropertyElementMaster;
    if (gPlugIn != NULL && object != kAudioObjectUnknown) {
        (void)AudioObjectPropertiesChanged((AudioHardwarePlugInRef)&gPlugIn->vtable, object, 1, &addr);
    }
}

/* One IO cycle (HP_IOThread::PerformIO + SHP_Device::CallIOProcs form). */
static void PerformIO(const struct asfw_hal_anchor_view* map, Float64 anchorSample, Float64 frameCounter, uint64_t now, UInt32 frames) {
    AudioTimeStamp currentTime, inputTime, outputTime;
    UInt32 i, k, n;
    UInt32 outCh = gOutChannels;
    UInt32 inCh = gInChannels;

    memset(&currentTime, 0, sizeof(currentTime));
    currentTime.mSampleTime = floor(asfw_hal_sample_for_host(map, now));
    currentTime.mHostTime = now;
    currentTime.mRateScalar = RateScalar(map);
    currentTime.mFlags = kAudioTimeStampSampleTimeValid | kAudioTimeStampHostTimeValid | kAudioTimeStampRateScalarValid;
    FillTimeStamp(&inputTime, map, anchorSample + frameCounter - (Float64)gInSafety - (Float64)frames);
    FillTimeStamp(&outputTime, map, anchorSample + frameCounter + (Float64)gOutSafety + (Float64)frames);

    if (gInputList != NULL && inCh != 0) {
        gInputList->mBuffers[0].mNumberChannels = inCh;
        gInputList->mBuffers[0].mDataByteSize = frames * inCh * 4;
        (void)asfw_hal_client_read_input_f32(gClient, (int64_t)inputTime.mSampleTime, frames, (float*)gInputList->mBuffers[0].mData);
    }
    n = frames * outCh;
    memset(gMixBuffer, 0, (size_t)n * sizeof(float));

    pthread_mutex_lock(&gLock);
    for (i = 0; i < ASFW_AHP_MAX_PROCS; ++i) {
        IOProcEntry* e = &gProcs[i];
        float* out;
        if (!e->inUse || !e->started || e->proc == NULL || e->outputList == NULL) continue;
        e->outputList->mBuffers[0].mNumberChannels = outCh;
        e->outputList->mBuffers[0].mDataByteSize = frames * outCh * 4;
        out = (float*)e->outputList->mBuffers[0].mData;
        memset(out, 0, (size_t)n * sizeof(float));
        (void)e->proc(gDeviceID, &currentTime, gInputList, &inputTime, e->outputList, &outputTime, e->clientData);
        for (k = 0; k < n; ++k) {
            gMixBuffer[k] += out[k];
        }
    }
    pthread_mutex_unlock(&gLock);

    if (!gEnginePaused) {
        (void)asfw_hal_client_write_output_f32(gClient, (int64_t)outputTime.mSampleTime, frames, gMixBuffer);
    }
}

static void* IOThreadMain(void* arg) {
    struct asfw_hal_anchor_view map;
    uint64_t now;
    Float64 anchorSample;
    Float64 frameCounter = 0.0;
    UInt32 frames;
    (void)arg;
    SetTimeConstraints();
    now = mach_absolute_time();
    CurrentMap(now, &map);
    anchorSample = floor(asfw_hal_sample_for_host(&map, now));
    gEngineRunning = 1;
    NotifyProperty(gDeviceID, kAudioDevicePropertyDeviceIsRunning, kAudioObjectPropertyScopeGlobal);

    while (!gEngineStop) {
        Float64 nextSample;
        uint64_t wake;
        frames = gBufferFrames;
        nextSample = anchorSample + frameCounter + (Float64)frames;
        if (nextSample - asfw_hal_sample_for_host(&map, now) > 4.0 * (Float64)frames) {
            /* The time line moved back under us (a new map numbering):
             * re-anchor instead of sleeping until it catches up. */
            ++gOverloads;
            anchorSample = floor(asfw_hal_sample_for_host(&map, now));
            frameCounter = 0.0;
            continue;
        }
        wake = asfw_hal_host_for_sample(&map, (int64_t)nextSample);
        (void)mach_wait_until(wake);
        if (gEngineStop) break;
        now = mach_absolute_time();
        CurrentMap(now, &map);
        if (gEngineResync || !gZts.last_live != 0) {
            /* nothing: last_live is only a hint; resync handled below */
        }
        if (gEngineResync) {
            gEngineResync = 0;
            anchorSample = floor(asfw_hal_sample_for_host(&map, now));
            frameCounter = 0.0;
            continue;
        }
        /* Overload: the wake came more than a whole buffer late -- re-anchor
         * at now rather than spin to catch up (HP_IOThread::CalculateNextWakeUpTime). */
        if (asfw_hal_sample_for_host(&map, now) > nextSample + (Float64)frames) {
            ++gOverloads;
            anchorSample = floor(asfw_hal_sample_for_host(&map, now));
            frameCounter = 0.0;
            NotifyProperty(gDeviceID, kAudioDeviceProcessorOverload, kAudioObjectPropertyScopeGlobal);
            continue;
        }
        frameCounter += (Float64)frames;
        PerformIO(&map, anchorSample, frameCounter, now, frames);
    }
    gEngineRunning = 0;
    NotifyProperty(gDeviceID, kAudioDevicePropertyDeviceIsRunning, kAudioObjectPropertyScopeGlobal);
    return NULL;
}

/* gLock held. */
static OSStatus EngineStart(void) {
    int r;
    UInt32 i;
    if (gIOThreadValid) return 0;
    r = asfw_hal_client_start_io(gClient);
    if (r == ASFW_HAL_ERR_BUSY) {
        Log("start refused: another process holds the device");
        return kAudioDevicePermissionsError;
    }
    if (r == ASFW_HAL_OK) {
        RefreshFromDaemon();
    } else {
        Log("daemon unreachable: running on the host clock, silent");
    }
    asfw_hal_zts_reset(&gZts, gClient, 8192, (uint32_t)gRate);
    if (gInputList == NULL) gInputList = AllocBufferList(ASFW_AHP_MAX_CHANNELS);
    if (gMixBuffer == NULL) gMixBuffer = (float*)calloc(ASFW_AHP_MAX_BUFFER_FRAMES * ASFW_AHP_MAX_CHANNELS, sizeof(float));
    for (i = 0; i < ASFW_AHP_MAX_PROCS; ++i) {
        if (gProcs[i].inUse && gProcs[i].outputList == NULL) gProcs[i].outputList = AllocBufferList(ASFW_AHP_MAX_CHANNELS);
    }
    if (gInputList == NULL || gMixBuffer == NULL) return kAudioHardwareUnspecifiedError;
    gEngineStop = 0;
    gEngineResync = 0;
    if (pthread_create(&gIOThread, NULL, IOThreadMain, NULL) != 0) {
        (void)asfw_hal_client_stop_io(gClient);
        return kAudioHardwareUnspecifiedError;
    }
    gIOThreadValid = true;
    Log("IO engine started");
    return 0;
}

/* gLock held on entry; released around the join. */
static void EngineStop(void) {
    if (!gIOThreadValid) return;
    gEngineStop = 1;
    if (pthread_equal(pthread_self(), gIOThread)) {
        /* Stopped from inside an IOProc: the thread ends after this cycle. */
        pthread_detach(gIOThread);
    } else {
        pthread_mutex_unlock(&gLock);
        pthread_join(gIOThread, NULL);
        pthread_mutex_lock(&gLock);
    }
    gIOThreadValid = false;
    (void)asfw_hal_client_stop_io(gClient);
    Log("IO engine stopped");
}

static IOProcEntry* FindProc(AudioDeviceIOProcID id) {
    UInt32 i;
    for (i = 0; i < ASFW_AHP_MAX_PROCS; ++i) {
        if (gProcs[i].inUse && (gProcs[i].procID == id || (void*)gProcs[i].proc == (void*)id)) return &gProcs[i];
    }
    return NULL;
}

static Boolean AnyProcStarted(void) {
    UInt32 i;
    for (i = 0; i < ASFW_AHP_MAX_PROCS; ++i) {
        if (gProcs[i].inUse && gProcs[i].started) return true;
    }
    return false;
}

/* ------------------------------------------------------------ rate change */

/* gLock held. The daemon restarts the device (seconds); the IO thread, if
 * running, keeps its cycle but writes nothing until the new map arrives. */
static OSStatus SetRate(Float64 rate) {
    int r;
    if (!RateSupported(rate)) return kAudioDeviceUnsupportedFormatError;
    if (rate == gRate) return 0;
    gEnginePaused = 1;
    pthread_mutex_unlock(&gLock);
    r = asfw_hal_client_set_rate(gClient, (uint32_t)rate);
    pthread_mutex_lock(&gLock);
    if (r == ASFW_HAL_OK) {
        gRate = rate;
        RefreshFromDaemon();
        gEngineResync = 1;
        Log("rate changed");
    } else {
        Log("rate change refused by the daemon");
    }
    gEnginePaused = 0;
    NotifyProperty(gDeviceID, kAudioDevicePropertyNominalSampleRate, kAudioObjectPropertyScopeGlobal);
    NotifyProperty(gDeviceID, kAudioDevicePropertyStreamFormat, kAudioObjectPropertyScopeOutput);
    NotifyProperty(gDeviceID, kAudioDevicePropertyStreamFormat, kAudioObjectPropertyScopeInput);
    NotifyProperty(gOutStreamID, kAudioStreamPropertyVirtualFormat, kAudioObjectPropertyScopeGlobal);
    NotifyProperty(gOutStreamID, kAudioStreamPropertyPhysicalFormat, kAudioObjectPropertyScopeGlobal);
    NotifyProperty(gInStreamID, kAudioStreamPropertyVirtualFormat, kAudioObjectPropertyScopeGlobal);
    NotifyProperty(gInStreamID, kAudioStreamPropertyPhysicalFormat, kAudioObjectPropertyScopeGlobal);
    return r == ASFW_HAL_OK ? 0 : kAudioDeviceUnsupportedFormatError;
}

/* ------------------------------------------------------------- properties */

static Boolean PlugIn_Has(const AudioObjectPropertyAddress* a) {
    switch (a->mSelector) {
    case kAudioObjectPropertyName:
    case kAudioObjectPropertyManufacturer:
    case kAudioObjectPropertyClass:
    case kAudioObjectPropertyOwner:
    case kAudioObjectPropertyOwnedObjects:
    case kAudioPlugInPropertyBundleID:
        return true;
    default:
        return false;
    }
}

static OSStatus PlugIn_Size(const AudioObjectPropertyAddress* a, UInt32* size) {
    switch (a->mSelector) {
    case kAudioObjectPropertyName:
    case kAudioObjectPropertyManufacturer:
    case kAudioPlugInPropertyBundleID:
        *size = sizeof(CFStringRef); return 0;
    case kAudioObjectPropertyClass:
        *size = sizeof(AudioClassID); return 0;
    case kAudioObjectPropertyOwner:
    case kAudioObjectPropertyOwnedObjects:
        *size = sizeof(AudioObjectID); return 0;
    default:
        return kAudioHardwareUnknownPropertyError;
    }
}

static OSStatus PlugIn_Get(const AudioObjectPropertyAddress* a, UInt32 qsize, const void* qdata, UInt32* ioSize, void* out) {
    (void)qsize; (void)qdata;
    switch (a->mSelector) {
    case kAudioObjectPropertyName:
        if (*ioSize < sizeof(CFStringRef)) return kAudioHardwareBadPropertySizeError;
        *((CFStringRef*)out) = CFSTR("ASFW FireWire Audio (legacy HAL)"); *ioSize = sizeof(CFStringRef); return 0;
    case kAudioObjectPropertyManufacturer:
        if (*ioSize < sizeof(CFStringRef)) return kAudioHardwareBadPropertySizeError;
        *((CFStringRef*)out) = CFSTR("ASFW"); *ioSize = sizeof(CFStringRef); return 0;
    case kAudioPlugInPropertyBundleID:
        if (*ioSize < sizeof(CFStringRef)) return kAudioHardwareBadPropertySizeError;
        *((CFStringRef*)out) = CFSTR("org.asfw.legacyhal.ahp"); *ioSize = sizeof(CFStringRef); return 0;
    case kAudioObjectPropertyClass:
        if (*ioSize < sizeof(AudioClassID)) return kAudioHardwareBadPropertySizeError;
        *((AudioClassID*)out) = kAudioPlugInClassID; *ioSize = sizeof(AudioClassID); return 0;
    case kAudioObjectPropertyOwner:
        if (*ioSize < sizeof(AudioObjectID)) return kAudioHardwareBadPropertySizeError;
        *((AudioObjectID*)out) = kAudioObjectSystemObject; *ioSize = sizeof(AudioObjectID); return 0;
    case kAudioObjectPropertyOwnedObjects:
        if (*ioSize < sizeof(AudioObjectID)) { *ioSize = 0; return 0; }
        *((AudioObjectID*)out) = gDeviceID; *ioSize = sizeof(AudioObjectID); return 0;
    default:
        return kAudioHardwareUnknownPropertyError;
    }
}

static Boolean Device_Has(const AudioObjectPropertyAddress* a) {
    switch (a->mSelector) {
    case kAudioObjectPropertyName:         /* == kAudioDevicePropertyDeviceNameCFString */
    case kAudioObjectPropertyManufacturer: /* == kAudioDevicePropertyDeviceManufacturerCFString */
    case kAudioObjectPropertyClass:
    case kAudioObjectPropertyOwner:
    case kAudioObjectPropertyOwnedObjects:
    case kAudioDevicePropertyDeviceName:
    case kAudioDevicePropertyDeviceManufacturer:
    case kAudioDevicePropertyDeviceUID:
    case kAudioDevicePropertyModelUID:
    case kAudioDevicePropertyTransportType:
    case kAudioDevicePropertyRelatedDevices:
    case kAudioDevicePropertyClockDomain:
    case kAudioDevicePropertyDeviceIsAlive:
    case kAudioDevicePropertyDeviceIsRunning:
    case kAudioDevicePropertyDeviceIsRunningSomewhere:
    case kAudioDevicePropertyDeviceCanBeDefaultDevice:
    case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice:
    case kAudioDevicePropertyLatency:
    case kAudioDevicePropertyStreams:
    case kAudioDevicePropertySafetyOffset:
    case kAudioDevicePropertyNominalSampleRate:
    case kAudioDevicePropertyAvailableNominalSampleRates:
    case kAudioDevicePropertyActualSampleRate:
    case kAudioDevicePropertyIsHidden:
    case kAudioDevicePropertyHogMode:
    case kAudioDevicePropertyBufferFrameSize:
    case kAudioDevicePropertyBufferFrameSizeRange:
    case kAudioDevicePropertyBufferSize:
    case kAudioDevicePropertyBufferSizeRange:
    case kAudioDevicePropertyUsesVariableBufferFrameSizes:
    case kAudioDevicePropertyStreamConfiguration:
    case kAudioDevicePropertyStreamFormat:
    case kAudioDevicePropertyStreamFormats:
    case kAudioDevicePropertyStreamFormatSupported:
    case kAudioDevicePropertyStreamFormatMatch:
    case kAudioDevicePropertyPreferredChannelsForStereo:
    case kAudioDevicePropertyPreferredChannelLayout:
        return true;
    default:
        return false;
    }
}

static UInt32 StreamsForScope(AudioObjectPropertyScope scope, AudioObjectID* out, UInt32 max) {
    UInt32 n = 0;
    if ((scope == kAudioObjectPropertyScopeGlobal || scope == kAudioObjectPropertyScopeOutput) && n < max) out[n++] = gOutStreamID;
    if ((scope == kAudioObjectPropertyScopeGlobal || scope == kAudioObjectPropertyScopeInput) && n < max && gInStreamID != kAudioObjectUnknown) out[n++] = gInStreamID;
    return n;
}

static UInt32 ScopeChannels(AudioObjectPropertyScope scope) { return scope == kAudioObjectPropertyScopeInput ? gInChannels : gOutChannels; }

static OSStatus Device_Size(const AudioObjectPropertyAddress* a, UInt32* size) {
    AudioObjectID ids[2];
    uint32_t rates[7];
    switch (a->mSelector) {
    case kAudioObjectPropertyName:
    case kAudioObjectPropertyManufacturer:
    case kAudioDevicePropertyDeviceUID:
    case kAudioDevicePropertyModelUID:
        *size = sizeof(CFStringRef); return 0;
    case kAudioDevicePropertyDeviceName:
        *size = (UInt32)strlen(gName) + 1; return 0;
    case kAudioDevicePropertyDeviceManufacturer:
        *size = (UInt32)strlen(gVendor) + 1; return 0;
    case kAudioObjectPropertyClass:
        *size = sizeof(AudioClassID); return 0;
    case kAudioObjectPropertyOwner:
    case kAudioDevicePropertyRelatedDevices:
        *size = sizeof(AudioObjectID); return 0;
    case kAudioObjectPropertyOwnedObjects:
    case kAudioDevicePropertyStreams:
        *size = StreamsForScope(a->mScope, ids, 2) * sizeof(AudioObjectID); return 0;
    case kAudioDevicePropertyTransportType:
    case kAudioDevicePropertyClockDomain:
    case kAudioDevicePropertyDeviceIsAlive:
    case kAudioDevicePropertyDeviceIsRunning:
    case kAudioDevicePropertyDeviceIsRunningSomewhere:
    case kAudioDevicePropertyDeviceCanBeDefaultDevice:
    case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice:
    case kAudioDevicePropertyLatency:
    case kAudioDevicePropertySafetyOffset:
    case kAudioDevicePropertyIsHidden:
    case kAudioDevicePropertyBufferFrameSize:
    case kAudioDevicePropertyBufferSize:
    case kAudioDevicePropertyUsesVariableBufferFrameSizes:
        *size = sizeof(UInt32); return 0;
    case kAudioDevicePropertyHogMode:
        *size = sizeof(pid_t); return 0;
    case kAudioDevicePropertyNominalSampleRate:
    case kAudioDevicePropertyActualSampleRate:
        *size = sizeof(Float64); return 0;
    case kAudioDevicePropertyAvailableNominalSampleRates:
        *size = asfw_hal_rates_from_caps(gRateCaps, rates, 7) * sizeof(AudioValueRange); return 0;
    case kAudioDevicePropertyBufferFrameSizeRange:
    case kAudioDevicePropertyBufferSizeRange:
        *size = sizeof(AudioValueRange); return 0;
    case kAudioDevicePropertyStreamConfiguration:
        *size = sizeof(AudioBufferList); return 0;
    case kAudioDevicePropertyStreamFormat:
    case kAudioDevicePropertyStreamFormatSupported:
    case kAudioDevicePropertyStreamFormatMatch:
        *size = sizeof(AudioStreamBasicDescription); return 0;
    case kAudioDevicePropertyStreamFormats:
        *size = asfw_hal_rates_from_caps(gRateCaps, rates, 7) * sizeof(AudioStreamBasicDescription); return 0;
    case kAudioDevicePropertyPreferredChannelsForStereo:
        *size = 2 * sizeof(UInt32); return 0;
    case kAudioDevicePropertyPreferredChannelLayout:
        *size = offsetof(AudioChannelLayout, mChannelDescriptions) + 2 * sizeof(AudioChannelDescription); return 0;
    default:
        return kAudioHardwareUnknownPropertyError;
    }
}

static OSStatus Device_Get(const AudioObjectPropertyAddress* a, UInt32 qsize, const void* qdata, UInt32* ioSize, void* out) {
    const volatile struct asfw_hal_control* ctl;
    (void)qsize; (void)qdata;
    switch (a->mSelector) {
    case kAudioObjectPropertyName:
        if (*ioSize < sizeof(CFStringRef)) return kAudioHardwareBadPropertySizeError;
        *((CFStringRef*)out) = MakeCFString(gName); *ioSize = sizeof(CFStringRef); return 0;
    case kAudioObjectPropertyManufacturer:
        if (*ioSize < sizeof(CFStringRef)) return kAudioHardwareBadPropertySizeError;
        *((CFStringRef*)out) = MakeCFString(gVendor); *ioSize = sizeof(CFStringRef); return 0;
    case kAudioDevicePropertyDeviceName:
        strncpy((char*)out, gName, *ioSize); ((char*)out)[*ioSize - 1] = '\0'; return 0;
    case kAudioDevicePropertyDeviceManufacturer:
        strncpy((char*)out, gVendor, *ioSize); ((char*)out)[*ioSize - 1] = '\0'; return 0;
    case kAudioDevicePropertyDeviceUID:
        if (*ioSize < sizeof(CFStringRef)) return kAudioHardwareBadPropertySizeError;
        *((CFStringRef*)out) = MakeCFString(gUID); *ioSize = sizeof(CFStringRef); return 0;
    case kAudioDevicePropertyModelUID:
        if (*ioSize < sizeof(CFStringRef)) return kAudioHardwareBadPropertySizeError;
        *((CFStringRef*)out) = MakeCFString(gModelUID); *ioSize = sizeof(CFStringRef); return 0;
    case kAudioObjectPropertyClass:
        if (*ioSize < sizeof(AudioClassID)) return kAudioHardwareBadPropertySizeError;
        *((AudioClassID*)out) = kAudioDeviceClassID; *ioSize = sizeof(AudioClassID); return 0;
    case kAudioObjectPropertyOwner:
        if (*ioSize < sizeof(AudioObjectID)) return kAudioHardwareBadPropertySizeError;
        *((AudioObjectID*)out) = gPlugInID; *ioSize = sizeof(AudioObjectID); return 0;
    case kAudioObjectPropertyOwnedObjects:
    case kAudioDevicePropertyStreams: {
        AudioObjectID ids[2];
        UInt32 n = StreamsForScope(a->mScope, ids, 2);
        UInt32 fit = *ioSize / sizeof(AudioObjectID);
        if (fit < n) n = fit;
        memcpy(out, ids, n * sizeof(AudioObjectID));
        *ioSize = n * sizeof(AudioObjectID);
        return 0;
    }
    case kAudioDevicePropertyRelatedDevices:
        if (*ioSize < sizeof(AudioObjectID)) { *ioSize = 0; return 0; }
        *((AudioObjectID*)out) = gDeviceID; *ioSize = sizeof(AudioObjectID); return 0;
    case kAudioDevicePropertyTransportType:
        if (*ioSize < sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
        *((UInt32*)out) = kAudioDeviceTransportTypeFireWire; *ioSize = sizeof(UInt32); return 0;
    case kAudioDevicePropertyClockDomain:
        if (*ioSize < sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
        *((UInt32*)out) = 0; *ioSize = sizeof(UInt32); return 0;
    case kAudioDevicePropertyDeviceIsAlive:
        if (*ioSize < sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
        *((UInt32*)out) = 1; *ioSize = sizeof(UInt32); return 0;
    case kAudioDevicePropertyDeviceIsRunning:
        if (*ioSize < sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
        *((UInt32*)out) = gEngineRunning ? 1 : 0; *ioSize = sizeof(UInt32); return 0;
    case kAudioDevicePropertyDeviceIsRunningSomewhere:
        if (*ioSize < sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
        ctl = asfw_hal_client_control(gClient);
        *((UInt32*)out) = (gEngineRunning || (ctl != NULL && ctl->io_active != 0)) ? 1 : 0; *ioSize = sizeof(UInt32); return 0;
    case kAudioDevicePropertyDeviceCanBeDefaultDevice:
        /* Output only: one process at a time can run IO, and a default input
         * is opened by whatever wants a level meter. */
        if (*ioSize < sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
        *((UInt32*)out) = a->mScope == kAudioObjectPropertyScopeOutput ? 1 : 0; *ioSize = sizeof(UInt32); return 0;
    case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice:
        /* Never the alert-sound device: coreaudiod playing a beep would take
         * the single IO slot from the player. */
        if (*ioSize < sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
        *((UInt32*)out) = 0; *ioSize = sizeof(UInt32); return 0;
    case kAudioDevicePropertyLatency:
        if (*ioSize < sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
        *((UInt32*)out) = a->mScope == kAudioObjectPropertyScopeInput ? gInLatency : gOutLatency; *ioSize = sizeof(UInt32); return 0;
    case kAudioDevicePropertySafetyOffset:
        if (*ioSize < sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
        *((UInt32*)out) = a->mScope == kAudioObjectPropertyScopeInput ? gInSafety : gOutSafety; *ioSize = sizeof(UInt32); return 0;
    case kAudioDevicePropertyIsHidden:
    case kAudioDevicePropertyUsesVariableBufferFrameSizes:
        if (*ioSize < sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
        *((UInt32*)out) = 0; *ioSize = sizeof(UInt32); return 0;
    case kAudioDevicePropertyHogMode:
        if (*ioSize < sizeof(pid_t)) return kAudioHardwareBadPropertySizeError;
        *((pid_t*)out) = -1; *ioSize = sizeof(pid_t); return 0;
    case kAudioDevicePropertyBufferFrameSize:
        if (*ioSize < sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
        *((UInt32*)out) = gBufferFrames; *ioSize = sizeof(UInt32); return 0;
    case kAudioDevicePropertyBufferSize:
        if (*ioSize < sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
        *((UInt32*)out) = gBufferFrames * ScopeChannels(a->mScope) * 4; *ioSize = sizeof(UInt32); return 0;
    case kAudioDevicePropertyBufferFrameSizeRange:
        if (*ioSize < sizeof(AudioValueRange)) return kAudioHardwareBadPropertySizeError;
        ((AudioValueRange*)out)->mMinimum = ASFW_AHP_MIN_BUFFER_FRAMES;
        ((AudioValueRange*)out)->mMaximum = ASFW_AHP_MAX_BUFFER_FRAMES;
        *ioSize = sizeof(AudioValueRange); return 0;
    case kAudioDevicePropertyBufferSizeRange:
        if (*ioSize < sizeof(AudioValueRange)) return kAudioHardwareBadPropertySizeError;
        ((AudioValueRange*)out)->mMinimum = ASFW_AHP_MIN_BUFFER_FRAMES * ScopeChannels(a->mScope) * 4;
        ((AudioValueRange*)out)->mMaximum = ASFW_AHP_MAX_BUFFER_FRAMES * ScopeChannels(a->mScope) * 4;
        *ioSize = sizeof(AudioValueRange); return 0;
    case kAudioDevicePropertyNominalSampleRate:
    case kAudioDevicePropertyActualSampleRate:
        if (*ioSize < sizeof(Float64)) return kAudioHardwareBadPropertySizeError;
        if (a->mSelector == kAudioDevicePropertyActualSampleRate) {
            struct asfw_hal_anchor_view map;
            CurrentMap(mach_absolute_time(), &map);
            *((Float64*)out) = gRate * RateScalar(&map);
        } else {
            *((Float64*)out) = gRate;
        }
        *ioSize = sizeof(Float64); return 0;
    case kAudioDevicePropertyAvailableNominalSampleRates: {
        uint32_t rates[7];
        uint32_t n = asfw_hal_rates_from_caps(gRateCaps, rates, 7);
        UInt32 fit = *ioSize / sizeof(AudioValueRange);
        uint32_t i;
        if (fit < n) n = fit;
        for (i = 0; i < n; ++i) {
            ((AudioValueRange*)out)[i].mMinimum = (Float64)rates[i];
            ((AudioValueRange*)out)[i].mMaximum = (Float64)rates[i];
        }
        *ioSize = n * sizeof(AudioValueRange);
        return 0;
    }
    case kAudioDevicePropertyStreamConfiguration: {
        AudioBufferList* list = (AudioBufferList*)out;
        if (*ioSize < sizeof(AudioBufferList)) return kAudioHardwareBadPropertySizeError;
        list->mNumberBuffers = 1;
        list->mBuffers[0].mNumberChannels = ScopeChannels(a->mScope);
        list->mBuffers[0].mDataByteSize = gBufferFrames * ScopeChannels(a->mScope) * 4;
        list->mBuffers[0].mData = NULL;
        *ioSize = sizeof(AudioBufferList);
        return 0;
    }
    case kAudioDevicePropertyStreamFormat:
        if (*ioSize < sizeof(AudioStreamBasicDescription)) return kAudioHardwareBadPropertySizeError;
        FillVirtualFormat((AudioStreamBasicDescription*)out, gRate, ScopeChannels(a->mScope)); *ioSize = sizeof(AudioStreamBasicDescription); return 0;
    case kAudioDevicePropertyStreamFormats: {
        uint32_t rates[7];
        uint32_t n = asfw_hal_rates_from_caps(gRateCaps, rates, 7);
        UInt32 fit = *ioSize / sizeof(AudioStreamBasicDescription);
        uint32_t i;
        if (fit < n) n = fit;
        for (i = 0; i < n; ++i) FillVirtualFormat(&((AudioStreamBasicDescription*)out)[i], (Float64)rates[i], ScopeChannels(a->mScope));
        *ioSize = n * sizeof(AudioStreamBasicDescription);
        return 0;
    }
    case kAudioDevicePropertyStreamFormatSupported:
    case kAudioDevicePropertyStreamFormatMatch: {
        AudioStreamBasicDescription* f = (AudioStreamBasicDescription*)out;
        if (*ioSize < sizeof(AudioStreamBasicDescription)) return kAudioHardwareBadPropertySizeError;
        if (f->mFormatID != kAudioFormatLinearPCM || !RateSupported(f->mSampleRate)) {
            if (a->mSelector == kAudioDevicePropertyStreamFormatSupported) return kAudioDeviceUnsupportedFormatError;
            FillVirtualFormat(f, gRate, ScopeChannels(a->mScope));
        } else {
            FillVirtualFormat(f, f->mSampleRate, ScopeChannels(a->mScope));
        }
        *ioSize = sizeof(AudioStreamBasicDescription);
        return 0;
    }
    case kAudioDevicePropertyPreferredChannelsForStereo:
        if (*ioSize < 2 * sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
        ((UInt32*)out)[0] = 1; ((UInt32*)out)[1] = 2; *ioSize = 2 * sizeof(UInt32); return 0;
    case kAudioDevicePropertyPreferredChannelLayout: {
        UInt32 need = offsetof(AudioChannelLayout, mChannelDescriptions) + 2 * sizeof(AudioChannelDescription);
        AudioChannelLayout* layout = (AudioChannelLayout*)out;
        if (*ioSize < need) return kAudioHardwareBadPropertySizeError;
        layout->mChannelLayoutTag = kAudioChannelLayoutTag_UseChannelDescriptions;
        layout->mChannelBitmap = 0;
        layout->mNumberChannelDescriptions = 2;
        memset(layout->mChannelDescriptions, 0, 2 * sizeof(AudioChannelDescription));
        layout->mChannelDescriptions[0].mChannelLabel = kAudioChannelLabel_Left;
        layout->mChannelDescriptions[1].mChannelLabel = kAudioChannelLabel_Right;
        *ioSize = need;
        return 0;
    }
    default:
        return kAudioHardwareUnknownPropertyError;
    }
}

/* gLock held. */
static OSStatus Device_Set(const AudioObjectPropertyAddress* a, UInt32 size, const void* data) {
    switch (a->mSelector) {
    case kAudioDevicePropertyNominalSampleRate:
        if (size != sizeof(Float64)) return kAudioHardwareBadPropertySizeError;
        return SetRate(*((const Float64*)data));
    case kAudioDevicePropertyStreamFormat: {
        const AudioStreamBasicDescription* f = (const AudioStreamBasicDescription*)data;
        if (size != sizeof(AudioStreamBasicDescription)) return kAudioHardwareBadPropertySizeError;
        if (f->mFormatID != kAudioFormatLinearPCM || f->mChannelsPerFrame != ScopeChannels(a->mScope)) return kAudioDeviceUnsupportedFormatError;
        return SetRate(f->mSampleRate);
    }
    case kAudioDevicePropertyBufferFrameSize: {
        UInt32 frames;
        if (size != sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
        frames = *((const UInt32*)data);
        if (frames < ASFW_AHP_MIN_BUFFER_FRAMES) frames = ASFW_AHP_MIN_BUFFER_FRAMES;
        if (frames > ASFW_AHP_MAX_BUFFER_FRAMES) frames = ASFW_AHP_MAX_BUFFER_FRAMES;
        gBufferFrames = frames;
        gEngineResync = 1;
        NotifyProperty(gDeviceID, kAudioDevicePropertyBufferFrameSize, kAudioObjectPropertyScopeGlobal);
        NotifyProperty(gDeviceID, kAudioDevicePropertyBufferSize, kAudioObjectPropertyScopeOutput);
        NotifyProperty(gDeviceID, kAudioDevicePropertyBufferSize, kAudioObjectPropertyScopeInput);
        return 0;
    }
    case kAudioDevicePropertyBufferSize: {
        UInt32 bytes, frames;
        if (size != sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
        bytes = *((const UInt32*)data);
        frames = bytes / (ScopeChannels(a->mScope) * 4);
        if (frames < ASFW_AHP_MIN_BUFFER_FRAMES) frames = ASFW_AHP_MIN_BUFFER_FRAMES;
        if (frames > ASFW_AHP_MAX_BUFFER_FRAMES) frames = ASFW_AHP_MAX_BUFFER_FRAMES;
        gBufferFrames = frames;
        gEngineResync = 1;
        NotifyProperty(gDeviceID, kAudioDevicePropertyBufferFrameSize, kAudioObjectPropertyScopeGlobal);
        return 0;
    }
    default:
        return kAudioHardwareUnknownPropertyError;
    }
}

static Boolean Stream_Has(const AudioObjectPropertyAddress* a) {
    switch (a->mSelector) {
    case kAudioObjectPropertyClass:
    case kAudioObjectPropertyOwner: /* == kAudioStreamPropertyOwningDevice */
    case kAudioObjectPropertyName:
    case kAudioStreamPropertyDirection:
    case kAudioStreamPropertyTerminalType:
    case kAudioStreamPropertyStartingChannel:
    case kAudioStreamPropertyLatency:
    case kAudioStreamPropertyVirtualFormat: /* == kAudioDevicePropertyStreamFormat */
    case kAudioStreamPropertyAvailableVirtualFormats:
    case kAudioStreamPropertyPhysicalFormat:
    case kAudioStreamPropertyAvailablePhysicalFormats:
    case kAudioDevicePropertyStreamFormats:
    case kAudioDevicePropertyStreamFormatSupported:
    case kAudioDevicePropertyStreamFormatMatch:
    case kAudioStreamPropertyPhysicalFormats:
    case kAudioStreamPropertyPhysicalFormatSupported:
    case kAudioStreamPropertyPhysicalFormatMatch:
        return true;
    default:
        return false;
    }
}

static OSStatus Stream_Size(AudioObjectID stream, const AudioObjectPropertyAddress* a, UInt32* size) {
    uint32_t rates[7];
    (void)stream;
    switch (a->mSelector) {
    case kAudioObjectPropertyClass:
        *size = sizeof(AudioClassID); return 0;
    case kAudioObjectPropertyOwner:
        *size = sizeof(AudioObjectID); return 0;
    case kAudioObjectPropertyName:
        *size = sizeof(CFStringRef); return 0;
    case kAudioStreamPropertyDirection:
    case kAudioStreamPropertyTerminalType:
    case kAudioStreamPropertyStartingChannel:
    case kAudioStreamPropertyLatency:
        *size = sizeof(UInt32); return 0;
    case kAudioStreamPropertyVirtualFormat:
    case kAudioStreamPropertyPhysicalFormat:
    case kAudioDevicePropertyStreamFormatSupported:
    case kAudioDevicePropertyStreamFormatMatch:
    case kAudioStreamPropertyPhysicalFormatSupported:
    case kAudioStreamPropertyPhysicalFormatMatch:
        *size = sizeof(AudioStreamBasicDescription); return 0;
    case kAudioStreamPropertyAvailableVirtualFormats:
    case kAudioStreamPropertyAvailablePhysicalFormats:
        *size = asfw_hal_rates_from_caps(gRateCaps, rates, 7) * sizeof(AudioStreamRangedDescription); return 0;
    case kAudioDevicePropertyStreamFormats:
    case kAudioStreamPropertyPhysicalFormats:
        *size = asfw_hal_rates_from_caps(gRateCaps, rates, 7) * sizeof(AudioStreamBasicDescription); return 0;
    default:
        return kAudioHardwareUnknownPropertyError;
    }
}

static OSStatus Stream_Get(AudioObjectID stream, const AudioObjectPropertyAddress* a, UInt32* ioSize, void* out) {
    UInt32 ch = StreamChannels(stream);
    Boolean physical;
    switch (a->mSelector) {
    case kAudioObjectPropertyClass:
        if (*ioSize < sizeof(AudioClassID)) return kAudioHardwareBadPropertySizeError;
        *((AudioClassID*)out) = kAudioStreamClassID; *ioSize = sizeof(AudioClassID); return 0;
    case kAudioObjectPropertyOwner:
        if (*ioSize < sizeof(AudioObjectID)) return kAudioHardwareBadPropertySizeError;
        *((AudioObjectID*)out) = gDeviceID; *ioSize = sizeof(AudioObjectID); return 0;
    case kAudioObjectPropertyName:
        if (*ioSize < sizeof(CFStringRef)) return kAudioHardwareBadPropertySizeError;
        *((CFStringRef*)out) = stream == gInStreamID ? CFSTR("Input") : CFSTR("Output"); *ioSize = sizeof(CFStringRef); return 0;
    case kAudioStreamPropertyDirection:
        if (*ioSize < sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
        *((UInt32*)out) = stream == gInStreamID ? 1 : 0; *ioSize = sizeof(UInt32); return 0;
    case kAudioStreamPropertyTerminalType:
        if (*ioSize < sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
        *((UInt32*)out) = kAudioStreamTerminalTypeLine; *ioSize = sizeof(UInt32); return 0;
    case kAudioStreamPropertyStartingChannel:
        if (*ioSize < sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
        *((UInt32*)out) = 1; *ioSize = sizeof(UInt32); return 0;
    case kAudioStreamPropertyLatency:
        if (*ioSize < sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
        *((UInt32*)out) = 0; *ioSize = sizeof(UInt32); return 0;
    case kAudioStreamPropertyVirtualFormat:
        if (*ioSize < sizeof(AudioStreamBasicDescription)) return kAudioHardwareBadPropertySizeError;
        FillVirtualFormat((AudioStreamBasicDescription*)out, gRate, ch); *ioSize = sizeof(AudioStreamBasicDescription); return 0;
    case kAudioStreamPropertyPhysicalFormat:
        if (*ioSize < sizeof(AudioStreamBasicDescription)) return kAudioHardwareBadPropertySizeError;
        FillPhysicalFormat((AudioStreamBasicDescription*)out, gRate, ch); *ioSize = sizeof(AudioStreamBasicDescription); return 0;
    case kAudioStreamPropertyAvailableVirtualFormats:
    case kAudioStreamPropertyAvailablePhysicalFormats: {
        uint32_t rates[7];
        uint32_t n = asfw_hal_rates_from_caps(gRateCaps, rates, 7);
        UInt32 fit = *ioSize / sizeof(AudioStreamRangedDescription);
        AudioStreamRangedDescription* r = (AudioStreamRangedDescription*)out;
        uint32_t i;
        physical = a->mSelector == kAudioStreamPropertyAvailablePhysicalFormats;
        if (fit < n) n = fit;
        for (i = 0; i < n; ++i) {
            if (physical) FillPhysicalFormat(&r[i].mFormat, (Float64)rates[i], ch);
            else FillVirtualFormat(&r[i].mFormat, (Float64)rates[i], ch);
            r[i].mSampleRateRange.mMinimum = (Float64)rates[i];
            r[i].mSampleRateRange.mMaximum = (Float64)rates[i];
        }
        *ioSize = n * sizeof(AudioStreamRangedDescription);
        return 0;
    }
    case kAudioDevicePropertyStreamFormats:
    case kAudioStreamPropertyPhysicalFormats: {
        uint32_t rates[7];
        uint32_t n = asfw_hal_rates_from_caps(gRateCaps, rates, 7);
        UInt32 fit = *ioSize / sizeof(AudioStreamBasicDescription);
        uint32_t i;
        physical = a->mSelector == kAudioStreamPropertyPhysicalFormats;
        if (fit < n) n = fit;
        for (i = 0; i < n; ++i) {
            if (physical) FillPhysicalFormat(&((AudioStreamBasicDescription*)out)[i], (Float64)rates[i], ch);
            else FillVirtualFormat(&((AudioStreamBasicDescription*)out)[i], (Float64)rates[i], ch);
        }
        *ioSize = n * sizeof(AudioStreamBasicDescription);
        return 0;
    }
    case kAudioDevicePropertyStreamFormatSupported:
    case kAudioDevicePropertyStreamFormatMatch:
    case kAudioStreamPropertyPhysicalFormatSupported:
    case kAudioStreamPropertyPhysicalFormatMatch: {
        AudioStreamBasicDescription* f = (AudioStreamBasicDescription*)out;
        Boolean supported;
        if (*ioSize < sizeof(AudioStreamBasicDescription)) return kAudioHardwareBadPropertySizeError;
        physical = a->mSelector == kAudioStreamPropertyPhysicalFormatSupported || a->mSelector == kAudioStreamPropertyPhysicalFormatMatch;
        supported = f->mFormatID == kAudioFormatLinearPCM && RateSupported(f->mSampleRate);
        if (!supported && (a->mSelector == kAudioDevicePropertyStreamFormatSupported || a->mSelector == kAudioStreamPropertyPhysicalFormatSupported)) return kAudioDeviceUnsupportedFormatError;
        if (physical) FillPhysicalFormat(f, supported ? f->mSampleRate : gRate, ch);
        else FillVirtualFormat(f, supported ? f->mSampleRate : gRate, ch);
        *ioSize = sizeof(AudioStreamBasicDescription);
        return 0;
    }
    default:
        return kAudioHardwareUnknownPropertyError;
    }
}

/* gLock held. */
static OSStatus Stream_Set(AudioObjectID stream, const AudioObjectPropertyAddress* a, UInt32 size, const void* data) {
    switch (a->mSelector) {
    case kAudioStreamPropertyVirtualFormat:
    case kAudioStreamPropertyPhysicalFormat: {
        const AudioStreamBasicDescription* f = (const AudioStreamBasicDescription*)data;
        if (size != sizeof(AudioStreamBasicDescription)) return kAudioHardwareBadPropertySizeError;
        if (f->mFormatID != kAudioFormatLinearPCM || f->mChannelsPerFrame != StreamChannels(stream)) return kAudioDeviceUnsupportedFormatError;
        return SetRate(f->mSampleRate);
    }
    default:
        return kAudioHardwareUnknownPropertyError;
    }
}

/* ----------------------------------------------------- object dispatch */

static Boolean Object_Has(AudioObjectID id, const AudioObjectPropertyAddress* a) {
    if (a == NULL) return false;
    if (id == gPlugInID) return PlugIn_Has(a);
    if (id == gDeviceID) return Device_Has(a);
    if (id == gOutStreamID || id == gInStreamID) return Stream_Has(a);
    return false;
}

static OSStatus Object_Settable(AudioObjectID id, const AudioObjectPropertyAddress* a, Boolean* settable) {
    if (!Object_Has(id, a)) return kAudioHardwareUnknownPropertyError;
    *settable = false;
    if (id == gDeviceID) {
        switch (a->mSelector) {
        case kAudioDevicePropertyNominalSampleRate:
        case kAudioDevicePropertyStreamFormat:
        case kAudioDevicePropertyBufferFrameSize:
        case kAudioDevicePropertyBufferSize:
            *settable = true;
            break;
        default:
            break;
        }
    } else if (id == gOutStreamID || id == gInStreamID) {
        switch (a->mSelector) {
        case kAudioStreamPropertyVirtualFormat:
        case kAudioStreamPropertyPhysicalFormat:
            *settable = true;
            break;
        default:
            break;
        }
    }
    return 0;
}

static OSStatus Object_Size(AudioObjectID id, const AudioObjectPropertyAddress* a, UInt32 qsize, const void* qdata, UInt32* size) {
    (void)qsize; (void)qdata;
    if (a == NULL || size == NULL) return kAudioHardwareIllegalOperationError;
    if (id == gPlugInID) return PlugIn_Size(a, size);
    if (id == gDeviceID) return Device_Size(a, size);
    if (id == gOutStreamID || id == gInStreamID) return Stream_Size(id, a, size);
    return kAudioHardwareBadObjectError;
}

static OSStatus Object_Get(AudioObjectID id, const AudioObjectPropertyAddress* a, UInt32 qsize, const void* qdata, UInt32* ioSize, void* out) {
    OSStatus r;
    if (a == NULL || ioSize == NULL || out == NULL) return kAudioHardwareIllegalOperationError;
    pthread_mutex_lock(&gLock);
    if (id == gPlugInID) r = PlugIn_Get(a, qsize, qdata, ioSize, out);
    else if (id == gDeviceID) r = Device_Get(a, qsize, qdata, ioSize, out);
    else if (id == gOutStreamID || id == gInStreamID) r = Stream_Get(id, a, ioSize, out);
    else r = kAudioHardwareBadObjectError;
    pthread_mutex_unlock(&gLock);
    return r;
}

static OSStatus Object_Set(AudioObjectID id, const AudioObjectPropertyAddress* a, UInt32 size, const void* data) {
    OSStatus r;
    if (a == NULL || data == NULL) return kAudioHardwareIllegalOperationError;
    pthread_mutex_lock(&gLock);
    if (id == gDeviceID) r = Device_Set(a, size, data);
    else if (id == gOutStreamID || id == gInStreamID) r = Stream_Set(id, a, size, data);
    else if (id == gPlugInID) r = kAudioHardwareUnknownPropertyError;
    else r = kAudioHardwareBadObjectError;
    pthread_mutex_unlock(&gLock);
    return r;
}

/* ------------------------------------------------------------ COM table */

static HRESULT AHP_QueryInterface(void* inSelf, REFIID inUUID, LPVOID* outInterface);
static ULONG AHP_AddRef(void* inSelf);
static ULONG AHP_Release(void* inSelf);
static OSStatus AHP_Initialize(AudioHardwarePlugInRef inSelf);
static OSStatus AHP_Teardown(AudioHardwarePlugInRef inSelf);
static OSStatus AHP_DeviceAddIOProc(AudioHardwarePlugInRef inSelf, AudioDeviceID inDevice, AudioDeviceIOProc inProc, void* inClientData);
static OSStatus AHP_DeviceRemoveIOProc(AudioHardwarePlugInRef inSelf, AudioDeviceID inDevice, AudioDeviceIOProc inProc);
static OSStatus AHP_DeviceStart(AudioHardwarePlugInRef inSelf, AudioDeviceID inDevice, AudioDeviceIOProcID inProc);
static OSStatus AHP_DeviceStop(AudioHardwarePlugInRef inSelf, AudioDeviceID inDevice, AudioDeviceIOProcID inProc);
static OSStatus AHP_DeviceRead(AudioHardwarePlugInRef inSelf, AudioDeviceID inDevice, const AudioTimeStamp* inStartTime, AudioBufferList* outData);
static OSStatus AHP_DeviceGetCurrentTime(AudioHardwarePlugInRef inSelf, AudioDeviceID inDevice, AudioTimeStamp* outTime);
static OSStatus AHP_DeviceTranslateTime(AudioHardwarePlugInRef inSelf, AudioDeviceID inDevice, const AudioTimeStamp* inTime, AudioTimeStamp* outTime);
static OSStatus AHP_DeviceGetPropertyInfo(AudioHardwarePlugInRef inSelf, AudioDeviceID inDevice, UInt32 inChannel, Boolean isInput, AudioDevicePropertyID inPropertyID, UInt32* outSize, Boolean* outWritable);
static OSStatus AHP_DeviceGetProperty(AudioHardwarePlugInRef inSelf, AudioDeviceID inDevice, UInt32 inChannel, Boolean isInput, AudioDevicePropertyID inPropertyID, UInt32* ioPropertyDataSize, void* outPropertyData);
static OSStatus AHP_DeviceSetProperty(AudioHardwarePlugInRef inSelf, AudioDeviceID inDevice, const AudioTimeStamp* inWhen, UInt32 inChannel, Boolean isInput, AudioDevicePropertyID inPropertyID, UInt32 inPropertyDataSize, const void* inPropertyData);
static OSStatus AHP_StreamGetPropertyInfo(AudioHardwarePlugInRef inSelf, AudioStreamID inStream, UInt32 inChannel, AudioDevicePropertyID inPropertyID, UInt32* outSize, Boolean* outWritable);
static OSStatus AHP_StreamGetProperty(AudioHardwarePlugInRef inSelf, AudioStreamID inStream, UInt32 inChannel, AudioDevicePropertyID inPropertyID, UInt32* ioPropertyDataSize, void* outPropertyData);
static OSStatus AHP_StreamSetProperty(AudioHardwarePlugInRef inSelf, AudioStreamID inStream, const AudioTimeStamp* inWhen, UInt32 inChannel, AudioDevicePropertyID inPropertyID, UInt32 inPropertyDataSize, const void* inPropertyData);
static OSStatus AHP_DeviceStartAtTime(AudioHardwarePlugInRef inSelf, AudioDeviceID inDevice, AudioDeviceIOProcID inProc, AudioTimeStamp* ioRequestedStartTime, UInt32 inFlags);
static OSStatus AHP_DeviceGetNearestStartTime(AudioHardwarePlugInRef inSelf, AudioDeviceID inDevice, AudioTimeStamp* ioRequestedStartTime, UInt32 inFlags);
static OSStatus AHP_InitializeWithObjectID(AudioHardwarePlugInRef inSelf, AudioObjectID inObjectID);
static void AHP_ObjectShow(AudioHardwarePlugInRef inSelf, AudioObjectID inObjectID);
static Boolean AHP_ObjectHasProperty(AudioHardwarePlugInRef inSelf, AudioObjectID inObjectID, const AudioObjectPropertyAddress* inAddress);
static OSStatus AHP_ObjectIsPropertySettable(AudioHardwarePlugInRef inSelf, AudioObjectID inObjectID, const AudioObjectPropertyAddress* inAddress, Boolean* outIsSettable);
static OSStatus AHP_ObjectGetPropertyDataSize(AudioHardwarePlugInRef inSelf, AudioObjectID inObjectID, const AudioObjectPropertyAddress* inAddress, UInt32 inQualifierDataSize, const void* inQualifierData, UInt32* outDataSize);
static OSStatus AHP_ObjectGetPropertyData(AudioHardwarePlugInRef inSelf, AudioObjectID inObjectID, const AudioObjectPropertyAddress* inAddress, UInt32 inQualifierDataSize, const void* inQualifierData, UInt32* ioDataSize, void* outData);
static OSStatus AHP_ObjectSetPropertyData(AudioHardwarePlugInRef inSelf, AudioObjectID inObjectID, const AudioObjectPropertyAddress* inAddress, UInt32 inQualifierDataSize, const void* inQualifierData, UInt32 inDataSize, const void* inData);
static OSStatus AHP_DeviceCreateIOProcID(AudioHardwarePlugInRef inSelf, AudioDeviceID inDevice, AudioDeviceIOProc inProc, void* inClientData, AudioDeviceIOProcID* outIOProcID);
static OSStatus AHP_DeviceDestroyIOProcID(AudioHardwarePlugInRef inSelf, AudioDeviceID inDevice, AudioDeviceIOProcID inIOProcID);

static AudioHardwarePlugInInterface gInterface = {
    NULL,
    AHP_QueryInterface,
    AHP_AddRef,
    AHP_Release,
    AHP_Initialize,
    AHP_Teardown,
    AHP_DeviceAddIOProc,
    AHP_DeviceRemoveIOProc,
    AHP_DeviceStart,
    AHP_DeviceStop,
    AHP_DeviceRead,
    AHP_DeviceGetCurrentTime,
    AHP_DeviceTranslateTime,
    AHP_DeviceGetPropertyInfo,
    AHP_DeviceGetProperty,
    AHP_DeviceSetProperty,
    AHP_StreamGetPropertyInfo,
    AHP_StreamGetProperty,
    AHP_StreamSetProperty,
    AHP_DeviceStartAtTime,
    AHP_DeviceGetNearestStartTime,
    AHP_InitializeWithObjectID,
    AHP_ObjectShow,
    AHP_ObjectHasProperty,
    AHP_ObjectIsPropertySettable,
    AHP_ObjectGetPropertyDataSize,
    AHP_ObjectGetPropertyData,
    AHP_ObjectSetPropertyData,
    AHP_DeviceCreateIOProcID,
    AHP_DeviceDestroyIOProcID
};

/* --------------------------------------------------------------- factory */

void* ASFWHAL_AHP_Create(CFAllocatorRef inAllocator, CFUUIDRef inRequestedTypeUUID);

void* ASFWHAL_AHP_Create(CFAllocatorRef inAllocator, CFUUIDRef inRequestedTypeUUID) {
    PlugInObject* obj;
    (void)inAllocator;
    if (!CFEqual(inRequestedTypeUUID, kAudioHardwarePlugInTypeID)) return NULL;
    pthread_mutex_lock(&gLock);
    if (gPlugIn != NULL) {
        ++gPlugIn->refCount;
        obj = gPlugIn;
        pthread_mutex_unlock(&gLock);
        return &obj->vtable;
    }
    obj = (PlugInObject*)calloc(1, sizeof(PlugInObject));
    if (obj == NULL) {
        pthread_mutex_unlock(&gLock);
        return NULL;
    }
    obj->vtable = &gInterface;
    obj->factoryID = CFUUIDCreateFromString(NULL, CFSTR("3C7D5E21-4B19-4F8A-A0D2-6E9F1B7C2D44"));
    obj->refCount = 1;
    if (obj->factoryID != NULL) CFPlugInAddInstanceForFactory(obj->factoryID);
    gPlugIn = obj;
    pthread_mutex_unlock(&gLock);
    return &obj->vtable;
}

static HRESULT AHP_QueryInterface(void* inSelf, REFIID inUUID, LPVOID* outInterface) {
    CFUUIDRef uuid;
    HRESULT r = S_OK;
    if (inSelf == NULL || outInterface == NULL) return E_POINTER;
    uuid = CFUUIDCreateFromUUIDBytes(NULL, inUUID);
    if (uuid == NULL) return E_FAIL;
    if (CFEqual(uuid, IUnknownUUID) || CFEqual(uuid, kAudioHardwarePlugInInterfaceID) ||
        CFEqual(uuid, kAudioHardwarePlugInInterface2ID) || CFEqual(uuid, kAudioHardwarePlugInInterface3ID) ||
        CFEqual(uuid, kAudioHardwarePlugInInterface4ID)) {
        AHP_AddRef(inSelf);
        *outInterface = inSelf;
    } else {
        *outInterface = NULL;
        r = E_NOINTERFACE;
    }
    CFRelease(uuid);
    return r;
}

static ULONG AHP_AddRef(void* inSelf) {
    PlugInObject* obj = (PlugInObject*)inSelf;
    ULONG n;
    pthread_mutex_lock(&gLock);
    n = ++obj->refCount;
    pthread_mutex_unlock(&gLock);
    return n;
}

static ULONG AHP_Release(void* inSelf) {
    PlugInObject* obj = (PlugInObject*)inSelf;
    ULONG n;
    pthread_mutex_lock(&gLock);
    n = obj->refCount > 0 ? --obj->refCount : 0;
    if (n == 0) {
        if (obj->factoryID != NULL) {
            CFPlugInRemoveInstanceForFactory(obj->factoryID);
            CFRelease(obj->factoryID);
        }
        if (gPlugIn == obj) gPlugIn = NULL;
        free(obj);
    }
    pthread_mutex_unlock(&gLock);
    return n;
}

/* ------------------------------------------------------------- lifecycle */

static OSStatus AHP_InitializeWithObjectID(AudioHardwarePlugInRef inSelf, AudioObjectID inObjectID) {
    OSStatus err;
    AudioObjectID streams[2];
    UInt32 nStreams = 0;
    int r;
    openlog("asfwhal_ahp", LOG_PID, LOG_USER);
    pthread_mutex_lock(&gLock);
    gPlugInID = inObjectID;
    if (gClient == NULL) gClient = asfw_hal_client_create(ASFW_HAL_SERVICE_NAME, ASFW_HAL_CLIENT_AHP);
    if (gClient != NULL) {
        r = asfw_hal_client_attach(gClient);
        if (r == ASFW_HAL_OK) {
            RefreshFromDaemon();
            Log("attached to asfwaudiod");
        } else {
            Log("daemon not reachable -- publishing defaults, retrying at start");
        }
    }
    gRateCaps = asfw_hal_client_rate_caps(gClient);
    asfw_hal_zts_reset(&gZts, gClient, 8192, (uint32_t)gRate);

    err = AudioObjectCreate(inSelf, kAudioObjectSystemObject, kAudioDeviceClassID, &gDeviceID);
    if (err != 0) {
        pthread_mutex_unlock(&gLock);
        Log("AudioObjectCreate(device) failed");
        return err;
    }
    err = AudioObjectCreate(inSelf, gDeviceID, kAudioStreamClassID, &gOutStreamID);
    if (err == 0) streams[nStreams++] = gOutStreamID;
    if (gInChannels != 0) {
        err = AudioObjectCreate(inSelf, gDeviceID, kAudioStreamClassID, &gInStreamID);
        if (err == 0) streams[nStreams++] = gInStreamID;
        else gInStreamID = kAudioObjectUnknown;
    }
    /* Streams first (owner = device), then the device (owner = system):
     * SHP_Device::CreateStreams / SHP_PlugIn::InitializeWithObjectID order. */
    (void)AudioObjectsPublishedAndDied(inSelf, gDeviceID, nStreams, streams, 0, NULL);
    (void)AudioObjectsPublishedAndDied(inSelf, kAudioObjectSystemObject, 1, &gDeviceID, 0, NULL);
    pthread_mutex_unlock(&gLock);
    Log("device published");
    return 0;
}

static OSStatus AHP_Initialize(AudioHardwarePlugInRef inSelf) {
    /* Pre-10.4 entry: no object ID for the plug-in itself. */
    return AHP_InitializeWithObjectID(inSelf, kAudioObjectUnknown);
}

static OSStatus AHP_Teardown(AudioHardwarePlugInRef inSelf) {
    UInt32 i;
    AudioObjectID dead[3];
    UInt32 nDead = 0;
    pthread_mutex_lock(&gLock);
    for (i = 0; i < ASFW_AHP_MAX_PROCS; ++i) gProcs[i].started = false;
    EngineStop();
    if (gOutStreamID != kAudioObjectUnknown) dead[nDead++] = gOutStreamID;
    if (gInStreamID != kAudioObjectUnknown) dead[nDead++] = gInStreamID;
    if (nDead != 0) (void)AudioObjectsPublishedAndDied(inSelf, gDeviceID, 0, NULL, nDead, dead);
    if (gDeviceID != kAudioObjectUnknown) (void)AudioObjectsPublishedAndDied(inSelf, kAudioObjectSystemObject, 0, NULL, 1, &gDeviceID);
    gDeviceID = gOutStreamID = gInStreamID = kAudioObjectUnknown;
    for (i = 0; i < ASFW_AHP_MAX_PROCS; ++i) {
        FreeBufferList(gProcs[i].outputList);
        memset(&gProcs[i], 0, sizeof(gProcs[i]));
    }
    FreeBufferList(gInputList);
    gInputList = NULL;
    free(gMixBuffer);
    gMixBuffer = NULL;
    if (gClient != NULL) {
        asfw_hal_client_destroy(gClient);
        gClient = NULL;
    }
    pthread_mutex_unlock(&gLock);
    Log("torn down");
    return 0;
}

/* ---------------------------------------------------------------- IOProcs */

static OSStatus AddProcLocked(AudioDeviceIOProc inProc, void* inClientData, AudioDeviceIOProcID* outID, Boolean makeUniqueID) {
    UInt32 i;
    for (i = 0; i < ASFW_AHP_MAX_PROCS; ++i) {
        if (!gProcs[i].inUse) {
            gProcs[i].inUse = true;
            gProcs[i].proc = inProc;
            gProcs[i].clientData = inClientData;
            gProcs[i].started = false;
            /* HPBase hands back the HP_IOProc pointer as the ID; here the
             * entry's address, so two registrations of one proc stay apart. */
            gProcs[i].procID = makeUniqueID ? (AudioDeviceIOProcID)(void*)&gProcs[i] : inProc;
            if (gProcs[i].outputList == NULL) gProcs[i].outputList = AllocBufferList(ASFW_AHP_MAX_CHANNELS);
            if (outID != NULL) *outID = gProcs[i].procID;
            return 0;
        }
    }
    return kAudioHardwareIllegalOperationError;
}

static OSStatus AHP_DeviceCreateIOProcID(AudioHardwarePlugInRef inSelf, AudioDeviceID inDevice, AudioDeviceIOProc inProc, void* inClientData, AudioDeviceIOProcID* outIOProcID) {
    OSStatus r;
    (void)inSelf;
    if (inDevice != gDeviceID || inProc == NULL || outIOProcID == NULL) return kAudioHardwareBadDeviceError;
    pthread_mutex_lock(&gLock);
    r = AddProcLocked(inProc, inClientData, outIOProcID, true);
    pthread_mutex_unlock(&gLock);
    return r;
}

static OSStatus AHP_DeviceAddIOProc(AudioHardwarePlugInRef inSelf, AudioDeviceID inDevice, AudioDeviceIOProc inProc, void* inClientData) {
    OSStatus r;
    (void)inSelf;
    if (inDevice != gDeviceID || inProc == NULL) return kAudioHardwareBadDeviceError;
    pthread_mutex_lock(&gLock);
    r = FindProc((AudioDeviceIOProcID)inProc) != NULL ? kAudioHardwareIllegalOperationError : AddProcLocked(inProc, inClientData, NULL, false);
    pthread_mutex_unlock(&gLock);
    return r;
}

static OSStatus RemoveProc(AudioDeviceIOProcID id) {
    IOProcEntry* e;
    pthread_mutex_lock(&gLock);
    e = FindProc(id);
    if (e == NULL) {
        pthread_mutex_unlock(&gLock);
        return kAudioHardwareIllegalOperationError;
    }
    e->started = false;
    e->inUse = false;
    e->proc = NULL;
    e->clientData = NULL;
    e->procID = NULL;
    if (!AnyProcStarted() && gEngineStarts == 0) EngineStop();
    pthread_mutex_unlock(&gLock);
    return 0;
}

static OSStatus AHP_DeviceDestroyIOProcID(AudioHardwarePlugInRef inSelf, AudioDeviceID inDevice, AudioDeviceIOProcID inIOProcID) {
    (void)inSelf;
    if (inDevice != gDeviceID) return kAudioHardwareBadDeviceError;
    return RemoveProc(inIOProcID);
}

static OSStatus AHP_DeviceRemoveIOProc(AudioHardwarePlugInRef inSelf, AudioDeviceID inDevice, AudioDeviceIOProc inProc) {
    (void)inSelf;
    if (inDevice != gDeviceID) return kAudioHardwareBadDeviceError;
    return RemoveProc((AudioDeviceIOProcID)inProc);
}

static OSStatus AHP_DeviceStart(AudioHardwarePlugInRef inSelf, AudioDeviceID inDevice, AudioDeviceIOProcID inProc) {
    OSStatus r = 0;
    IOProcEntry* e = NULL;
    (void)inSelf;
    if (inDevice != gDeviceID) return kAudioHardwareBadDeviceError;
    pthread_mutex_lock(&gLock);
    if (inProc != NULL) {
        e = FindProc(inProc);
        if (e == NULL) {
            pthread_mutex_unlock(&gLock);
            return kAudioHardwareIllegalOperationError;
        }
    }
    r = EngineStart();
    if (r == 0) {
        if (e != NULL) e->started = true;
        else ++gEngineStarts;
    }
    pthread_mutex_unlock(&gLock);
    return r;
}

static OSStatus AHP_DeviceStartAtTime(AudioHardwarePlugInRef inSelf, AudioDeviceID inDevice, AudioDeviceIOProcID inProc, AudioTimeStamp* ioRequestedStartTime, UInt32 inFlags) {
    OSStatus r = AHP_DeviceStart(inSelf, inDevice, inProc);
    (void)inFlags;
    if (r == 0 && ioRequestedStartTime != NULL) {
        AudioTimeStamp now;
        if (GetCurrentTimeImpl(&now) == 0) *ioRequestedStartTime = now;
    }
    return r;
}

static OSStatus AHP_DeviceStop(AudioHardwarePlugInRef inSelf, AudioDeviceID inDevice, AudioDeviceIOProcID inProc) {
    IOProcEntry* e;
    (void)inSelf;
    if (inDevice != gDeviceID) return kAudioHardwareBadDeviceError;
    pthread_mutex_lock(&gLock);
    if (inProc != NULL) {
        e = FindProc(inProc);
        if (e != NULL) e->started = false;
    } else if (gEngineStarts > 0) {
        --gEngineStarts;
    }
    if (!AnyProcStarted() && gEngineStarts == 0) EngineStop();
    pthread_mutex_unlock(&gLock);
    return 0;
}

static OSStatus AHP_DeviceRead(AudioHardwarePlugInRef inSelf, AudioDeviceID inDevice, const AudioTimeStamp* inStartTime, AudioBufferList* outData) {
    (void)inSelf; (void)inStartTime; (void)outData;
    if (inDevice != gDeviceID) return kAudioHardwareBadDeviceError;
    return kAudioHardwareUnsupportedOperationError;
}

static OSStatus AHP_DeviceGetCurrentTime(AudioHardwarePlugInRef inSelf, AudioDeviceID inDevice, AudioTimeStamp* outTime) {
    (void)inSelf;
    if (inDevice != gDeviceID || outTime == NULL) return kAudioHardwareBadDeviceError;
    return GetCurrentTimeImpl(outTime);
}

static OSStatus AHP_DeviceTranslateTime(AudioHardwarePlugInRef inSelf, AudioDeviceID inDevice, const AudioTimeStamp* inTime, AudioTimeStamp* outTime) {
    (void)inSelf;
    if (inDevice != gDeviceID || inTime == NULL || outTime == NULL) return kAudioHardwareBadDeviceError;
    return TranslateTimeImpl(inTime, outTime);
}

static OSStatus AHP_DeviceGetNearestStartTime(AudioHardwarePlugInRef inSelf, AudioDeviceID inDevice, AudioTimeStamp* ioRequestedStartTime, UInt32 inFlags) {
    AudioTimeStamp now;
    (void)inSelf; (void)inFlags;
    if (inDevice != gDeviceID || ioRequestedStartTime == NULL) return kAudioHardwareBadDeviceError;
    if (!gEngineRunning) return kAudioHardwareNotRunningError;
    /* The engine can start a proc at any cycle: the nearest time is the
     * requested one, filled in from the current map. */
    if (GetCurrentTimeImpl(&now) != 0) return kAudioHardwareNotRunningError;
    if ((ioRequestedStartTime->mFlags & kAudioTimeStampSampleTimeValid) == 0 &&
        (ioRequestedStartTime->mFlags & kAudioTimeStampHostTimeValid) == 0) {
        *ioRequestedStartTime = now;
    } else {
        AudioTimeStamp translated;
        memset(&translated, 0, sizeof(translated));
        translated.mFlags = kAudioTimeStampSampleTimeValid | kAudioTimeStampHostTimeValid | kAudioTimeStampRateScalarValid;
        if (TranslateTimeImpl(ioRequestedStartTime, &translated) == 0) *ioRequestedStartTime = translated;
    }
    return 0;
}

/* -------------------------------------------- legacy property entries */

static void MakeAddress(AudioObjectPropertyAddress* a, AudioDevicePropertyID selector, UInt32 channel, Boolean isInput) {
    a->mSelector = selector;
    a->mScope = isInput ? kAudioObjectPropertyScopeInput : kAudioObjectPropertyScopeOutput;
    a->mElement = channel;
}

static OSStatus AHP_DeviceGetPropertyInfo(AudioHardwarePlugInRef inSelf, AudioDeviceID inDevice, UInt32 inChannel, Boolean isInput, AudioDevicePropertyID inPropertyID, UInt32* outSize, Boolean* outWritable) {
    AudioObjectPropertyAddress a;
    OSStatus r = 0;
    (void)inSelf;
    if (inDevice != gDeviceID) return kAudioHardwareBadDeviceError;
    MakeAddress(&a, inPropertyID, inChannel, isInput);
    if (!Object_Has(inDevice, &a)) return kAudioHardwareUnknownPropertyError;
    if (outSize != NULL) r = Object_Size(inDevice, &a, 0, NULL, outSize);
    if (r == 0 && outWritable != NULL) r = Object_Settable(inDevice, &a, outWritable);
    return r;
}

static OSStatus AHP_DeviceGetProperty(AudioHardwarePlugInRef inSelf, AudioDeviceID inDevice, UInt32 inChannel, Boolean isInput, AudioDevicePropertyID inPropertyID, UInt32* ioPropertyDataSize, void* outPropertyData) {
    AudioObjectPropertyAddress a;
    (void)inSelf;
    if (inDevice != gDeviceID) return kAudioHardwareBadDeviceError;
    MakeAddress(&a, inPropertyID, inChannel, isInput);
    return Object_Get(inDevice, &a, 0, NULL, ioPropertyDataSize, outPropertyData);
}

static OSStatus AHP_DeviceSetProperty(AudioHardwarePlugInRef inSelf, AudioDeviceID inDevice, const AudioTimeStamp* inWhen, UInt32 inChannel, Boolean isInput, AudioDevicePropertyID inPropertyID, UInt32 inPropertyDataSize, const void* inPropertyData) {
    AudioObjectPropertyAddress a;
    (void)inSelf; (void)inWhen;
    if (inDevice != gDeviceID) return kAudioHardwareBadDeviceError;
    MakeAddress(&a, inPropertyID, inChannel, isInput);
    return Object_Set(inDevice, &a, inPropertyDataSize, inPropertyData);
}

static OSStatus AHP_StreamGetPropertyInfo(AudioHardwarePlugInRef inSelf, AudioStreamID inStream, UInt32 inChannel, AudioDevicePropertyID inPropertyID, UInt32* outSize, Boolean* outWritable) {
    AudioObjectPropertyAddress a;
    OSStatus r = 0;
    (void)inSelf;
    if (inStream != gOutStreamID && inStream != gInStreamID) return kAudioHardwareBadStreamError;
    a.mSelector = inPropertyID;
    a.mScope = kAudioObjectPropertyScopeGlobal;
    a.mElement = inChannel;
    if (!Object_Has(inStream, &a)) return kAudioHardwareUnknownPropertyError;
    if (outSize != NULL) r = Object_Size(inStream, &a, 0, NULL, outSize);
    if (r == 0 && outWritable != NULL) r = Object_Settable(inStream, &a, outWritable);
    return r;
}

static OSStatus AHP_StreamGetProperty(AudioHardwarePlugInRef inSelf, AudioStreamID inStream, UInt32 inChannel, AudioDevicePropertyID inPropertyID, UInt32* ioPropertyDataSize, void* outPropertyData) {
    AudioObjectPropertyAddress a;
    (void)inSelf;
    if (inStream != gOutStreamID && inStream != gInStreamID) return kAudioHardwareBadStreamError;
    a.mSelector = inPropertyID;
    a.mScope = kAudioObjectPropertyScopeGlobal;
    a.mElement = inChannel;
    return Object_Get(inStream, &a, 0, NULL, ioPropertyDataSize, outPropertyData);
}

static OSStatus AHP_StreamSetProperty(AudioHardwarePlugInRef inSelf, AudioStreamID inStream, const AudioTimeStamp* inWhen, UInt32 inChannel, AudioDevicePropertyID inPropertyID, UInt32 inPropertyDataSize, const void* inPropertyData) {
    AudioObjectPropertyAddress a;
    (void)inSelf; (void)inWhen;
    if (inStream != gOutStreamID && inStream != gInStreamID) return kAudioHardwareBadStreamError;
    a.mSelector = inPropertyID;
    a.mScope = kAudioObjectPropertyScopeGlobal;
    a.mElement = inChannel;
    return Object_Set(inStream, &a, inPropertyDataSize, inPropertyData);
}

/* --------------------------------------------- AudioObject entries */

static void AHP_ObjectShow(AudioHardwarePlugInRef inSelf, AudioObjectID inObjectID) {
    (void)inSelf;
    if (inObjectID == gDeviceID) printf("asfwhal_ahp device %u: %s (%s), %.0f Hz, %u out / %u in\n", (unsigned)inObjectID, gName, gUID, gRate, (unsigned)gOutChannels, (unsigned)gInChannels);
}

static Boolean AHP_ObjectHasProperty(AudioHardwarePlugInRef inSelf, AudioObjectID inObjectID, const AudioObjectPropertyAddress* inAddress) {
    (void)inSelf;
    return Object_Has(inObjectID, inAddress);
}

static OSStatus AHP_ObjectIsPropertySettable(AudioHardwarePlugInRef inSelf, AudioObjectID inObjectID, const AudioObjectPropertyAddress* inAddress, Boolean* outIsSettable) {
    (void)inSelf;
    if (inAddress == NULL || outIsSettable == NULL) return kAudioHardwareIllegalOperationError;
    return Object_Settable(inObjectID, inAddress, outIsSettable);
}

static OSStatus AHP_ObjectGetPropertyDataSize(AudioHardwarePlugInRef inSelf, AudioObjectID inObjectID, const AudioObjectPropertyAddress* inAddress, UInt32 inQualifierDataSize, const void* inQualifierData, UInt32* outDataSize) {
    (void)inSelf;
    return Object_Size(inObjectID, inAddress, inQualifierDataSize, inQualifierData, outDataSize);
}

static OSStatus AHP_ObjectGetPropertyData(AudioHardwarePlugInRef inSelf, AudioObjectID inObjectID, const AudioObjectPropertyAddress* inAddress, UInt32 inQualifierDataSize, const void* inQualifierData, UInt32* ioDataSize, void* outData) {
    (void)inSelf;
    return Object_Get(inObjectID, inAddress, inQualifierDataSize, inQualifierData, ioDataSize, outData);
}

static OSStatus AHP_ObjectSetPropertyData(AudioHardwarePlugInRef inSelf, AudioObjectID inObjectID, const AudioObjectPropertyAddress* inAddress, UInt32 inQualifierDataSize, const void* inQualifierData, UInt32 inDataSize, const void* inData) {
    (void)inSelf; (void)inQualifierDataSize; (void)inQualifierData;
    return Object_Set(inObjectID, inAddress, inDataSize, inData);
}
