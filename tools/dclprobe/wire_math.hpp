// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 ASFireWire Project
//
// wire_math.hpp — Cadence, header encoding and timestamp decoding.
//
// Deliberately free of every platform header (no IOKit, no Mach, no
// CoreFoundation) so this translation unit compiles and can be exercised on any
// host, including the Linux box a port is usually planned on. Everything that
// needs a real Mac lives in dcl_probe.*.

#ifndef ASFW_DCLPROBE_WIRE_MATH_HPP
#define ASFW_DCLPROBE_WIRE_MATH_HPP

// C++98 fallback: the official-10.5.8 system toolchain (Xcode 3.x gcc) has no
// <cstdint>; <stdint.h> provides the same types there.
#if defined(__cplusplus) && __cplusplus >= 201103L
#include <cstdint>
#else
#include <stdint.h>
#endif

namespace dclprobe {

const uint32_t kCyclesPerSecond = 8000;
const uint32_t kCipHeaderBytes = 8;
const uint32_t kBytesPerSample = 4; // AM824 quadlet per channel per frame

// Field masks for the two-quadlet OHCI 1.1 section 9.6 isochronous transmit
// header -- the same layout ASFW builds in
// Audio/DriverKit/ASFWAudioDriverPrivate.hpp:143-155.
const uint32_t kHdrSpdMask     = 0x00070000u; // [18:16]
const uint32_t kHdrTagMask     = 0x0000C000u; // [15:14]
const uint32_t kHdrChannelMask = 0x00003F00u; // [13:8]
const uint32_t kHdrTcodeMask   = 0x000000F0u; // [7:4]
const uint32_t kHdrSyMask      = 0x0000000Fu; // [3:0]

const uint32_t kTagCipStandard = 1;
const uint32_t kTcodeIsochData = 0xA;
const uint32_t kSpdS400 = 2;

struct IsochConfig {
    uint32_t sampleRateHz;        ///< 48000 default.
    uint32_t channels;            ///< Audio channels per frame.
    uint32_t framesPerDataPacket; ///< 0 = derive from rate (SYT_INTERVAL).
    uint32_t ringPackets;         ///< DCLs in the ring; 0 = derive from cadence.
    uint32_t groupPackets;        ///< Service granularity (ASFW uses 6).
    bool ownFullHeader;           ///< Supply channel+speed ourselves vs letting
                                  ///< the system fill the masked-out bits.
    bool bigEndianHeaders;        ///< Write user headers big-endian (PPC probe).
    bool enableCallbacks;         ///< Attach a NuDCL callback per group.
    bool branchEveryDcl;          ///< Explicit branch on every DCL (old
                                  ///< behaviour) vs only closing the ring.
    bool dumpProgram;             ///< Dump the library's view of the program.
    bool callbackEveryDcl;        ///< Callback on every DCL, not just group
                                  ///< boundaries -- maximises liveness evidence.
    bool selfUpdateList;          ///< Give each DCL an update list containing
                                  ///< itself, so the kernel refreshes it.
    bool noUserHeader;            ///< Skip SetDCLUserHeaderPtr and let the
                                  ///< system generate the isoch header.
    bool minimalProgram;          ///< Barest possible program: send DCLs and
                                  ///< callbacks only. Bisects "structural"
                                  ///< against "per-DCL feature".

    // AVS_DIFF.md experiment ladder (diff against Apple's known-good
    // UniversalTransmitter, references/FireWireSDK26). Each is independently
    // toggleable so the live bisect can attribute success to one difference.
    bool startOnSecond;           ///< S1: arm the talker with a cycle-match
                                  ///< start on the next 1-second boundary
                                  ///< instead of starting immediately.
    bool avsShape;                ///< S2: open-tail program topology + overrun
                                  ///< DCL + pre-start notify sweep + runtime
                                  ///< segment re-aim (virtual ring).
    bool dclFlags;                ///< S3: kNuDCLDynamic |
                                  ///< kNuDCLUpdateBeforeCallback on every DCL.
    bool remotePort;              ///< S5: add an AVS-style remote isoch port
                                  ///< as listener (any-channel, all handlers).
    bool noOpen;                  ///< S6: session-less local node -- skip
                                  ///< Open(), as the known-good client does.
    bool pumpBeforeStart;         ///< S7: service the run loop between ring
                                  ///< build and start. AVS's dispatchers live
                                  ///< on a dedicated thread whose run loop
                                  ///< runs CONTINUOUSLY while isoch objects
                                  ///< are created/started; dclprobe's is
                                  ///< otherwise unserviced across that span.
    uint32_t speedCode;           ///< S8: channel preferred speed, 0..3 =
                                  ///< S100..S800. Default 0xFFFFFFFF =
                                  ///< kFWSpeedMaximum, which negotiates to the
                                  ///< TALKER's hardware max -- S800 on FW800
                                  ///< controllers, a corner no Apple NuDCL
                                  ///< client ever transmits at (hammer: S400,
                                  ///< AVS default: S100).

    IsochConfig();
};

/// AMDTP SYT_INTERVAL for a rate: the number of frames a blocking-mode data
/// packet carries. Cross-validated with Linux
/// references/linux-sound-firewire-stack/amdtp-stream.c:138-147
/// (amdtp_syt_intervals[]): 8 at 32/44.1/48 kHz, 16 at 88.2/96, 32 at
/// 176.4/192. Rates above 48 kHz REQUIRE the larger interval -- at 96 kHz a
/// cycle carries 12 frames, so an 8-frame packet cannot keep up and no valid
/// cadence exists.
uint32_t DefaultFramesPerDataPacket(uint32_t sampleRateHz);

/// config.framesPerDataPacket, or the rate-derived default when it is 0.
uint32_t EffectiveFramesPerDataPacket(const IsochConfig& config);

/// Cadence derived from the configured rate. `periodPackets` is the exact
/// repeat length of the data/empty pattern, i.e. the smallest DCL ring that can
/// be pre-baked with fixed headers and still be seamless. This is the number
/// that decides whether a baked ring is practical at a given rate.
struct Cadence {
    bool valid;
    uint32_t periodPackets;
    uint32_t dataPacketsPerPeriod;
    uint32_t framesPerPeriod;
};

/// Returns an invalid cadence when the configuration cannot be expressed as at
/// most one packet per isochronous cycle -- i.e. when frames-per-cycle exceeds
/// frames-per-packet. `config.framesPerDataPacket == 0` means "derive from the
/// rate" via DefaultFramesPerDataPacket().
Cadence ComputeCadence(const IsochConfig& config);

/// True when slot `index` of a cadence-baked ring carries audio rather than an
/// empty (CIP-header-only) packet. Pure function of the index, which is exactly
/// why the ring can be baked.
bool SlotCarriesData(const IsochConfig& config, uint32_t index);

/// Payload bytes for slot `index`, including the 8-byte CIP header.
uint32_t SlotPayloadBytes(const IsochConfig& config, uint32_t index);

/// Decodings of a raw DCL timestamp. The encoding is not documented in the
/// available headers, so the probe reports both and lets the observed ring-lap
/// delta identify which one is real.
struct TimestampDecodings {
    // OHCI descriptor timeStamp: cycleSeconds[2:0] | cycleCount[12:0]
    uint32_t ohciSeconds3;
    uint32_t ohciCycleCount;
    // Full CYCLE_TIMER: seconds[6:0] | cycle[12:0] | offset[11:0]
    uint32_t fullSeconds;
    uint32_t fullCycle;
    uint32_t fullOffset;
};

TimestampDecodings DecodeTimestamp(uint32_t raw);

/// floor(value * mul / div) with no 64-bit overflow in the intermediate
/// (div != 0). The 32-bit PowerPC targets have no 128-bit integer type, and
/// their mach timebase is ~1e9 / ~4e7: a plain multiply wraps after ~444 s.
uint64_t MulDivU64(uint64_t value, uint32_t mul, uint32_t div);

/// Scales a mach timebase interval to nanoseconds: delta * numer / denom,
/// exact for any interval length. Platform-free so it is host-tested.
int64_t ScaleTimebaseDelta(int64_t deltaAbs, uint32_t numer, uint32_t denom);

uint32_t ByteSwap32(uint32_t value);
bool HostIsLittleEndian();

/// Writes a header quadlet in the requested wire order. Host order is the
/// default: on x86 that already matches OHCI's little-endian layout. On PPC the
/// correct convention is precisely what the probe exists to determine, hence a
/// switch rather than a hardcoded swap.
uint32_t EncodeHeaderWord(uint32_t value, bool bigEndian);

/// Mask marking the header bits the client supplies; the FireWire system
/// software fills the rest (IOFireWireLibIsoch.h:923-937).
///
/// Default matches Apple's known-good NuDCL transmitter: SY and TAG only
/// (0x0000C00F / 0x0), leaving tcode, channel, speed AND data_length to the
/// DCL engine (UniversalTransmitter.cpp:810-813 -- "Leave the rest to the DCL
/// engine to control!"). `ownFullHeader` claims everything the probe can
/// express instead, as the explicit deviation experiment.
void BuildHeaderMask(const IsochConfig& config, uint32_t outMask[2]);

/// The two-quadlet user header for a slot, before endian encoding.
void BuildHeaderWords(const IsochConfig& config, uint32_t payloadBytes,
                      uint32_t outWords[2]);

} // namespace dclprobe

#endif // ASFW_DCLPROBE_WIRE_MATH_HPP
