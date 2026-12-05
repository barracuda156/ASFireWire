/* SPDX-License-Identifier: Apache-2.0
 * Copyright (c) 2026 ASFireWire Project
 *
 * halplay.c -- minimal CoreAudio HAL client for exercising the legacy HAL
 * shims: lists the devices the HAL publishes, or plays a sine through one
 * device's IOProc and reports what the HAL delivered (callbacks, buffer
 * sizes, sample-time continuity, measured rate). Plain C against the
 * AudioHardware API of the 10.5+ SDKs, so it builds with the system gcc on
 * 10.6/PPC and with clang on 10.15.
 *
 *   halplay -l
 *   halplay -D [-d name-or-uid-substring]      make it the default output device
 *   halplay [-d name-or-uid-substring] [-s seconds] [-f hz] [-a amp] [-r rate]
 */

#include <CoreAudio/CoreAudio.h>
#include <CoreFoundation/CoreFoundation.h>

#include <math.h>
#include <mach/mach_time.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

/* Literal selectors/scopes: the 10.6 headers lack the AudioObject scope names. */
#define SCOPE_GLOBAL 0x676C6F62u /* 'glob' */
#define SCOPE_OUTPUT 0x6F757470u /* 'outp' */

typedef struct {
    double phase;
    double phaseStep;
    double amp;
    UInt32 channels;
    int isFloat;
    UInt32 bytesPerSample;
    volatile UInt32 callbacks;
    volatile UInt32 discontinuities;
    volatile UInt32 minFrames;
    volatile UInt32 maxFrames;
    volatile UInt32 unsupported;
    Float64 firstSampleTime;
    Float64 lastSampleTime;
    UInt64 firstHostTime;
    UInt64 lastHostTime;
    Float64 nextSampleTime;
    UInt64 frames;
} PlayState;

static OSStatus GetProp(AudioObjectID obj, UInt32 selector, UInt32 scope, UInt32* ioSize,
                        void* out) {
    AudioObjectPropertyAddress addr;
    addr.mSelector = selector;
    addr.mScope = scope;
    addr.mElement = 0;
    return AudioObjectGetPropertyData(obj, &addr, 0, NULL, ioSize, out);
}

static void GetString(AudioObjectID obj, UInt32 selector, char* buf, size_t bufSize) {
    CFStringRef str = NULL;
    UInt32 size = sizeof(str);
    buf[0] = '\0';
    if (GetProp(obj, selector, SCOPE_GLOBAL, &size, &str) == 0 && str != NULL) {
        CFStringGetCString(str, buf, (CFIndex)bufSize, kCFStringEncodingUTF8);
        CFRelease(str);
    }
}

static UInt32 CopyDevices(AudioDeviceID** outList) {
    AudioObjectPropertyAddress addr;
    UInt32 size = 0;
    AudioDeviceID* list;
    addr.mSelector = kAudioHardwarePropertyDevices;
    addr.mScope = SCOPE_GLOBAL;
    addr.mElement = 0;
    *outList = NULL;
    if (AudioObjectGetPropertyDataSize(kAudioObjectSystemObject, &addr, 0, NULL, &size) != 0 ||
        size == 0) {
        return 0;
    }
    list = (AudioDeviceID*)malloc(size);
    if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &addr, 0, NULL, &size, list) != 0) {
        free(list);
        return 0;
    }
    *outList = list;
    return size / (UInt32)sizeof(AudioDeviceID);
}

static AudioDeviceID DefaultOutput(void) {
    AudioDeviceID dev = 0;
    UInt32 size = sizeof(dev);
    (void)GetProp(kAudioObjectSystemObject, kAudioHardwarePropertyDefaultOutputDevice,
                  SCOPE_GLOBAL, &size, &dev);
    return dev;
}

static OSStatus IOProc(AudioDeviceID device, const AudioTimeStamp* now,
                       const AudioBufferList* inputData, const AudioTimeStamp* inputTime,
                       AudioBufferList* outputData, const AudioTimeStamp* outputTime,
                       void* clientData) {
    PlayState* st = (PlayState*)clientData;
    UInt32 b;
    UInt32 frames = 0;
    (void)device;
    (void)now;
    (void)inputData;
    (void)inputTime;
    for (b = 0; b < outputData->mNumberBuffers; ++b) {
        AudioBuffer* buf = &outputData->mBuffers[b];
        UInt32 ch = buf->mNumberChannels;
        UInt32 n;
        UInt32 i;
        UInt32 c;
        double phase = st->phase;
        if (ch == 0 || st->bytesPerSample == 0) {
            continue;
        }
        n = buf->mDataByteSize / (ch * st->bytesPerSample);
        if (b == 0) {
            frames = n;
        }
        if (!st->isFloat || st->bytesPerSample != 4) {
            memset(buf->mData, 0, buf->mDataByteSize);
            st->unsupported = st->unsupported + 1;
            continue;
        }
        for (i = 0; i < n; ++i) {
            Float32 v = (Float32)(sin(phase) * st->amp);
            for (c = 0; c < ch; ++c) {
                ((Float32*)buf->mData)[i * ch + c] = v;
            }
            phase += st->phaseStep;
            if (phase > 2.0 * M_PI) {
                phase -= 2.0 * M_PI;
            }
        }
        if (b == 0) {
            st->phase = phase;
        }
    }
    if (st->callbacks == 0) {
        st->firstSampleTime = outputTime->mSampleTime;
        st->firstHostTime = outputTime->mHostTime;
        st->minFrames = frames;
        st->maxFrames = frames;
    } else if (outputTime->mSampleTime != st->nextSampleTime) {
        st->discontinuities = st->discontinuities + 1;
    }
    if (frames < st->minFrames) {
        st->minFrames = frames;
    }
    if (frames > st->maxFrames) {
        st->maxFrames = frames;
    }
    st->lastSampleTime = outputTime->mSampleTime;
    st->lastHostTime = outputTime->mHostTime;
    st->nextSampleTime = outputTime->mSampleTime + frames;
    st->frames += frames;
    st->callbacks = st->callbacks + 1;
    return 0;
}

int main(int argc, char** argv) {
    const char* match = "ASFW";
    double seconds = 5.0;
    double hz = 440.0;
    double amp = 0.1;
    double wantRate = 0.0;
    int listOnly = 0;
    int setDefault = 0;
    AudioDeviceID defaultOut;
    int i;
    AudioDeviceID* devices = NULL;
    UInt32 count;
    AudioDeviceID device = 0;
    char name[256];
    char uid[256];
    UInt32 size;
    Float64 rate = 0.0;
    AudioStreamBasicDescription fmt;
    AudioDeviceIOProcID procID = NULL;
    PlayState st;
    OSStatus err;
    mach_timebase_info_data_t tb;
    double t;

    for (i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "-l") == 0) {
            listOnly = 1;
        } else if (strcmp(argv[i], "-D") == 0) {
            setDefault = 1;
        } else if (strcmp(argv[i], "-d") == 0 && i + 1 < argc) {
            match = argv[++i];
        } else if (strcmp(argv[i], "-s") == 0 && i + 1 < argc) {
            seconds = atof(argv[++i]);
        } else if (strcmp(argv[i], "-f") == 0 && i + 1 < argc) {
            hz = atof(argv[++i]);
        } else if (strcmp(argv[i], "-a") == 0 && i + 1 < argc) {
            amp = atof(argv[++i]);
        } else if (strcmp(argv[i], "-r") == 0 && i + 1 < argc) {
            wantRate = atof(argv[++i]);
        } else {
            fprintf(stderr,
                    "usage: %s -l | -D [-d substr] | [-d substr] [-s seconds] [-f hz] [-a amp] "
                    "[-r rate]\n",
                    argv[0]);
            return 2;
        }
    }

    count = CopyDevices(&devices);
    defaultOut = DefaultOutput();
    printf("HAL publishes %u device(s); default output is id=%u\n", (unsigned)count,
           (unsigned)defaultOut);
    for (i = 0; i < (int)count; ++i) {
        GetString(devices[i], kAudioObjectPropertyName, name, sizeof(name));
        GetString(devices[i], kAudioDevicePropertyDeviceUID, uid, sizeof(uid));
        size = sizeof(rate);
        rate = 0.0;
        (void)GetProp(devices[i], kAudioDevicePropertyNominalSampleRate, SCOPE_GLOBAL, &size,
                      &rate);
        printf("  [%u] id=%u rate=%.0f name=\"%s\" uid=\"%s\"\n", (unsigned)i,
               (unsigned)devices[i], rate, name, uid);
        if (device == 0 && (strstr(name, match) != NULL || strstr(uid, match) != NULL)) {
            device = devices[i];
        }
    }
    free(devices);
    if (listOnly) {
        return 0;
    }
    if (device == 0) {
        fprintf(stderr, "no device matching \"%s\"\n", match);
        return 1;
    }
    if (setDefault) {
        AudioObjectPropertyAddress addr;
        addr.mSelector = kAudioHardwarePropertyDefaultOutputDevice;
        addr.mScope = SCOPE_GLOBAL;
        addr.mElement = 0;
        err = AudioObjectSetPropertyData(kAudioObjectSystemObject, &addr, 0, NULL,
                                         sizeof(device), &device);
        sleep(1);
        printf("set default output to id=%u: status %d; default output is now id=%u\n",
               (unsigned)device, (int)err, (unsigned)DefaultOutput());
        return err == 0 ? 0 : 1;
    }

    if (wantRate > 0.0) {
        AudioObjectPropertyAddress addr;
        Float64 r = wantRate;
        addr.mSelector = kAudioDevicePropertyNominalSampleRate;
        addr.mScope = SCOPE_GLOBAL;
        addr.mElement = 0;
        err = AudioObjectSetPropertyData(device, &addr, 0, NULL, sizeof(r), &r);
        printf("set nominal rate %.0f: status %d\n", wantRate, (int)err);
        sleep(1);
    }
    size = sizeof(rate);
    err = GetProp(device, kAudioDevicePropertyNominalSampleRate, SCOPE_GLOBAL, &size, &rate);
    if (err != 0 || rate <= 0.0) {
        fprintf(stderr, "nominal rate read failed (%d)\n", (int)err);
        return 1;
    }
    memset(&fmt, 0, sizeof(fmt));
    size = sizeof(fmt);
    err = GetProp(device, kAudioDevicePropertyStreamFormat, SCOPE_OUTPUT, &size, &fmt);
    if (err != 0) {
        fprintf(stderr, "output stream format read failed (%d)\n", (int)err);
        return 1;
    }
    printf("device %u: rate %.0f, output format: %u ch, %u bits, flags 0x%x, %u bytes/frame\n",
           (unsigned)device, rate, (unsigned)fmt.mChannelsPerFrame, (unsigned)fmt.mBitsPerChannel,
           (unsigned)fmt.mFormatFlags, (unsigned)fmt.mBytesPerFrame);

    memset(&st, 0, sizeof(st));
    st.phaseStep = 2.0 * M_PI * hz / rate;
    st.amp = amp;
    st.channels = fmt.mChannelsPerFrame;
    st.isFloat = (fmt.mFormatFlags & kAudioFormatFlagIsFloat) != 0;
    st.bytesPerSample = fmt.mBitsPerChannel / 8;

    err = AudioDeviceCreateIOProcID(device, IOProc, &st, &procID);
    if (err != 0) {
        fprintf(stderr, "AudioDeviceCreateIOProcID failed (%d)\n", (int)err);
        return 1;
    }
    err = AudioDeviceStart(device, procID);
    if (err != 0) {
        fprintf(stderr, "AudioDeviceStart failed (%d)\n", (int)err);
        AudioDeviceDestroyIOProcID(device, procID);
        return 1;
    }
    printf("playing %.0f Hz for %.1f s...\n", hz, seconds);
    for (t = 0.0; t < seconds; t += 1.0) {
        sleep(1);
        printf("  t=%2.0f callbacks=%u frames=%llu discontinuities=%u\n", t + 1.0,
               (unsigned)st.callbacks, (unsigned long long)st.frames,
               (unsigned)st.discontinuities);
        fflush(stdout);
    }
    err = AudioDeviceStop(device, procID);
    AudioDeviceDestroyIOProcID(device, procID);

    mach_timebase_info(&tb);
    printf("stopped (status %d): callbacks=%u frames=%llu buffer %u..%u frames, "
           "discontinuities=%u, unsupported-format buffers=%u\n",
           (int)err, (unsigned)st.callbacks, (unsigned long long)st.frames,
           (unsigned)st.minFrames, (unsigned)st.maxFrames, (unsigned)st.discontinuities,
           (unsigned)st.unsupported);
    if (st.callbacks > 1 && st.lastHostTime > st.firstHostTime) {
        double hostSeconds = (double)(st.lastHostTime - st.firstHostTime) * tb.numer / tb.denom / 1e9;
        printf("measured rate: %.2f Hz over %.2f s of output time stamps\n",
               (st.lastSampleTime - st.firstSampleTime) / hostSeconds, hostSeconds);
    }
    return st.callbacks > 0 ? 0 : 1;
}
